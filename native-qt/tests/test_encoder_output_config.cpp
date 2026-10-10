#include <QtTest/QtTest>

#include "versus/video/encoder_output_config.h"

// The encoder-config boundary is the ONE place where packing is applied.
// Everything upstream (videoConfig_, activeHqWidth_/activeHqHeight_) keeps BASE
// dimensions; only the config handed to VideoEncoder::initialize() carries the
// doubled width. These gates pin that contract, plus the dual-track VP9 alpha
// semantics that must survive the move out of versus_app.cpp unchanged.
//
// The Media Foundation input-preference gates below also pin the CALL SITE, not
// only the rule: `versus::video::mfInputPrefersRgb32` is pure and gated directly,
// but `Impl::shouldPreferRgbInput` is where the frame-format signal enters, and a
// rule that is gated is not the same claim as a rule that is read. The bridge at
// the bottom of this file is the same three-layer test-only shape the parity
// oracle and the ingest gate use.

namespace versus::video {

// Defined in video_encoder.cpp as a forwarding call into
// VideoEncoder::Impl::shouldPreferRgbInput, which is private. Declared here rather
// than in a product header so no shipped translation unit can call it.
bool testOnlyPrefersRgbInputForPreference(const std::string &encoderName,
                                          bool hardware,
                                          bool framesArePackedNv12);

}  // namespace versus::video

class TestEncoderOutputConfig : public QObject {
    Q_OBJECT

  private slots:
    void testPrimaryConfigDoublesWidthWhenPacked();
    void testPrimaryConfigClearsPackingSoItIsAppliedOnce();
    void testPrimaryConfigUnchangedForNonePacking();
    void testAlphaConfigIsAlwaysVp9SoftwareKeyframeOnly();
    void testLqConfigNeverPacksAndIsH264();
    void testPackedFrameWidthUsesEffectiveWidthNotConfigWidth();
    void testPackedFrameHeightIsNeverPacked();
    void testPackedFrameAxesAreAsymmetricUnderPacking();
    void testH264NvencPackedWidthCeiling();
    void testPackingSetsTheNv12FramePreference();
    void testMfInputPreferenceFollowsTheFrameFormatNotTheVendor();
    void testMfInputPreferenceKeepsTheVendorRuleForBgraFrames();
    void testMfInputPreferenceCallSiteReadsTheFrameFormat();
    void testMfInputPreferenceNeedsAHardwareEncoder();
    void testMfInputPreferenceIgnoresNonVendorEncoders();
};

namespace {

using versus::video::AlphaPacking;
using versus::video::EncoderConfig;
using versus::video::HardwareEncoder;
using versus::video::VideoCodec;

// The base case named by the task: 1920x1080 VP9 with alpha requested.
EncoderConfig baseConfig() {
    EncoderConfig config;
    config.codec = VideoCodec::VP9;
    config.enableAlpha = true;
    config.bitrate = 12000;
    config.width = 1920;
    config.height = 1080;
    config.frameRate = 60;
    return config;
}

}  // namespace

void TestEncoderOutputConfig::testPrimaryConfigDoublesWidthWhenPacked() {
    EncoderConfig config = baseConfig();
    config.alphaPacking = AlphaPacking::SideBySideHorizontal;

    const EncoderConfig packed = versus::video::primaryVideoEncoderConfig(config);

    QCOMPARE(packed.width, 3840);
    QCOMPARE(packed.height, 1080);
    QCOMPARE(packed.enableAlpha, false);
}

void TestEncoderOutputConfig::testPrimaryConfigClearsPackingSoItIsAppliedOnce() {
    EncoderConfig config = baseConfig();
    config.alphaPacking = AlphaPacking::SideBySideHorizontal;

    const EncoderConfig once = versus::video::primaryVideoEncoderConfig(config);
    QCOMPARE(once.alphaPacking, AlphaPacking::None);

    // Re-deriving from the returned config must not double the width again.
    const EncoderConfig twice = versus::video::primaryVideoEncoderConfig(once);
    QCOMPARE(twice.width, 3840);
    QCOMPARE(twice.alphaPacking, AlphaPacking::None);
}

void TestEncoderOutputConfig::testPrimaryConfigUnchangedForNonePacking() {
    EncoderConfig config = baseConfig();
    config.alphaPacking = AlphaPacking::None;

    const EncoderConfig primary = versus::video::primaryVideoEncoderConfig(config);

    QCOMPARE(primary.width, 1920);
    QCOMPARE(primary.height, 1080);
    QCOMPARE(primary.enableAlpha, false);
    QCOMPARE(primary.alphaPacking, AlphaPacking::None);
    // Dual-track alpha needs every VP9 packet independently decodable.
    QCOMPARE(primary.requireEveryFrameKeyframe, true);

    // The same derivation for H.264 does not demand every-frame keyframes.
    EncoderConfig h264 = config;
    h264.codec = VideoCodec::H264;
    const EncoderConfig h264Primary = versus::video::primaryVideoEncoderConfig(h264);
    QCOMPARE(h264Primary.requireEveryFrameKeyframe, false);
    QCOMPARE(h264Primary.enableAlpha, false);
}

void TestEncoderOutputConfig::testAlphaConfigIsAlwaysVp9SoftwareKeyframeOnly() {
    const EncoderConfig config = baseConfig();

    const EncoderConfig alpha = versus::video::alphaVideoEncoderConfig(config);

    QCOMPARE(alpha.codec, VideoCodec::VP9);
    QCOMPARE(alpha.enableAlpha, true);
    QCOMPARE(alpha.requireEveryFrameKeyframe, true);
    QCOMPARE(alpha.preferredHardware, HardwareEncoder::None);
    // A quarter of 12000, then the existing floors applied in order.
    QCOMPARE(alpha.bitrate, 3000);
    QCOMPARE(alpha.minBitrate, 1500);
    QCOMPARE(alpha.maxBitrate, 4500);
    // 1920x1080 VP9 is not the H.264 oversized/square-ish downscale case.
    QCOMPARE(alpha.width, 1920);
    QCOMPARE(alpha.height, 1080);
}

void TestEncoderOutputConfig::testLqConfigNeverPacksAndIsH264() {
    EncoderConfig base = baseConfig();
    base.alphaPacking = AlphaPacking::SideBySideHorizontal;
    base.ffmpegPath = "C:/ffmpeg.exe";
    base.ffmpegOptions = "-tune zerolatency";
    base.forceFfmpegNvenc = true;

    const EncoderConfig lq =
        versus::video::lqVideoEncoderConfig(base, 640, 360, 30, 2000);

    QCOMPARE(lq.alphaPacking, AlphaPacking::None);
    QCOMPARE(lq.codec, VideoCodec::H264);
    QCOMPARE(lq.preferredHardware, HardwareEncoder::None);
    QCOMPARE(lq.width, 640);
    QCOMPARE(lq.height, 360);
    QCOMPARE(lq.frameRate, 30);
    QCOMPARE(lq.bitrate, 2000);
    QCOMPARE(lq.minBitrate, 1000);
    QCOMPARE(lq.maxBitrate, 3000);
    QCOMPARE(lq.gopSize, 30);
    QCOMPARE(lq.bFrames, 0);
    QCOMPARE(lq.lowLatency, true);
    // LQ is always H.264; it must never be asked to carry alpha.
    QCOMPARE(lq.enableAlpha, false);
    QCOMPARE(lq.forceFfmpegNvenc, false);
    QCOMPARE(lq.ffmpegPath.empty(), true);
    QCOMPARE(lq.ffmpegOptions.empty(), true);
}

void TestEncoderOutputConfig::testPackedFrameWidthUsesEffectiveWidthNotConfigWidth() {
    EncoderConfig config = baseConfig();

    config.alphaPacking = AlphaPacking::None;
    QCOMPARE(versus::video::packedFrameWidth(config, 1920), 1920);

    config.alphaPacking = AlphaPacking::SideBySideHorizontal;
    QCOMPARE(versus::video::packedFrameWidth(config, 1920), 3840);

    // The effective width is the one about to be encoded, so a runtime
    // resolution change is honoured even though config.width still says 1920.
    // Reading config.width here would answer 3840.
    QCOMPARE(versus::video::packedFrameWidth(config, 1280), 2560);
}

void TestEncoderOutputConfig::testPackedFrameHeightIsNeverPacked() {
    EncoderConfig config = baseConfig();

    // Packing is horizontal: it widens the frame and leaves the height alone.
    // The height must follow the EFFECTIVE height, so it is not config.height.
    config.alphaPacking = AlphaPacking::None;
    QCOMPARE(versus::video::packedFrameHeight(config, 1080), 1080);

    config.alphaPacking = AlphaPacking::SideBySideHorizontal;
    QCOMPARE(versus::video::packedFrameHeight(config, 1080), 1080);
    QCOMPARE(versus::video::packedFrameHeight(config, 720), 720);
}

void TestEncoderOutputConfig::testPackedFrameAxesAreAsymmetricUnderPacking() {
    EncoderConfig config = baseConfig();
    config.alphaPacking = AlphaPacking::SideBySideHorizontal;

    // A 1920x1080 source goes on the wire as 3840x1080, not 3840x2160. Both
    // axes are asserted together because the width-only cases above are what
    // let a doubled height through.
    QCOMPARE(versus::video::packedFrameWidth(config, 1920), 3840);
    QCOMPARE(versus::video::packedFrameHeight(config, 1080), 1080);
}

void TestEncoderOutputConfig::testH264NvencPackedWidthCeiling() {
    // 3840 is a 1920-wide source packed, which h264_nvenc accepted.
    QCOMPARE(versus::video::packedWidthFitsEncoder(3840, VideoCodec::H264, HardwareEncoder::NVENC),
             true);
    // 5120x1440 is what the measured Warudo source packs to; h264_nvenc rejects
    // it with "No capable devices found" while hevc_nvenc and av1_nvenc accept
    // the same size.
    QCOMPARE(versus::video::packedWidthFitsEncoder(5120, VideoCodec::H264, HardwareEncoder::NVENC),
             false);
    QCOMPARE(versus::video::packedWidthFitsEncoder(5120, VideoCodec::H265, HardwareEncoder::NVENC),
             true);
    QCOMPARE(versus::video::packedWidthFitsEncoder(5120, VideoCodec::AV1, HardwareEncoder::NVENC),
             true);
}

// `prefersNv12Frames` is the statement that lets the Media Foundation input-type
// choice know the frame format before any frame exists. It is set by the one
// function that knows packing was requested and is about to clear the evidence.
void TestEncoderOutputConfig::testPackingSetsTheNv12FramePreference() {
    EncoderConfig packedSource = baseConfig();
    packedSource.alphaPacking = AlphaPacking::SideBySideHorizontal;
    QCOMPARE(versus::video::primaryVideoEncoderConfig(packedSource).prefersNv12Frames, true);

    EncoderConfig unpackedSource = baseConfig();
    unpackedSource.alphaPacking = AlphaPacking::None;
    QCOMPARE(versus::video::primaryVideoEncoderConfig(unpackedSource).prefersNv12Frames, false);

    // Derived from the packing REQUEST, not from the resulting width: a double
    // application sees alphaPacking already cleared and must not claim NV12 again.
    const EncoderConfig twice =
        versus::video::primaryVideoEncoderConfig(versus::video::primaryVideoEncoderConfig(packedSource));
    QCOMPARE(twice.prefersNv12Frames, false);

    // The alpha track is never packed - it IS the transparency channel - so it
    // must not claim NV12 frames either.
    QCOMPARE(versus::video::alphaVideoEncoderConfig(packedSource).prefersNv12Frames, false);
    // Nor the LQ stream, which never packs.
    QCOMPARE(versus::video::lqVideoEncoderConfig(packedSource, 640, 360, 30, 2000).prefersNv12Frames,
             false);
}

// The defect this rule exists to prevent: the vendor heuristic used to answer
// ARGB32 for any NVIDIA- or Intel-named encoder, which is correct only while the
// frames are BGRA. Against packed NV12 frames it negotiates a subtype the ingest
// path refuses on EVERY frame (measured: 13 318 refusals, 0 bitrate on H.264,
// the codec that always resolves to the Media Foundation path).
void TestEncoderOutputConfig::testMfInputPreferenceFollowsTheFrameFormatNotTheVendor() {
    // The names the old heuristic matched, and the ones this machine's H.264 MFT
    // resolves to.
    const char *const vendorNames[] = {
        "NVIDIA H.264 Encoder MFT",
        "H264 Encoder MFT (NVENC)",
        "GeForce H.264 Encoder",
        "Intel Quick Sync Video H.264 Encoder MFT",
        "qsv_h264",
    };
    for (const char *name : vendorNames) {
        QVERIFY2(!versus::video::mfInputPrefersRgb32(/*hardwareEncoderActive=*/true, name,
                                                     /*framesArePackedNv12=*/true),
                 name);
    }
    // The consequence, stated as the branch that used to refuse every frame: with
    // packing on, the preference must NOT be RGB32, because prepareInputBuffer
    // rejects a non-BGRA frame whose negotiated packing is RGB32.
    QVERIFY(!versus::video::mfInputPrefersRgb32(true, "NVIDIA H.264 Encoder MFT", true));
}

// The other direction, so the rule is not simply "never prefer RGB32": while the
// frames really are BGRA the original optimisation still applies, and removing it
// would put the CPU conversion back on the hot path for the packing-off default.
void TestEncoderOutputConfig::testMfInputPreferenceKeepsTheVendorRuleForBgraFrames() {
    QVERIFY(versus::video::mfInputPrefersRgb32(/*hardwareEncoderActive=*/true,
                                               "NVIDIA H.264 Encoder MFT",
                                               /*framesArePackedNv12=*/false));
    QVERIFY(versus::video::mfInputPrefersRgb32(true, "Intel Quick Sync Video H.264 Encoder MFT",
                                               false));
    QVERIFY(versus::video::mfInputPrefersRgb32(true, "qsv_h264", false));
}

// And the CALL SITE, through the bridge. This is the assertion that a
// frame-format signal passed as a constant cannot satisfy: it drives the same
// encoder name twice and expects the answer to differ only because the frames do.
// The pure rule above cannot catch a call site that ignores the signal - that
// mutation leaves it green, which was checked by building it.
void TestEncoderOutputConfig::testMfInputPreferenceCallSiteReadsTheFrameFormat() {
    const char *const name = "NVIDIA H.264 Encoder MFT";
    QVERIFY(!versus::video::testOnlyPrefersRgbInputForPreference(name, /*hardware=*/true,
                                                                /*framesArePackedNv12=*/true));
    QVERIFY(versus::video::testOnlyPrefersRgbInputForPreference(name, true,
                                                               /*framesArePackedNv12=*/false));
    // One input differs, so the two answers differing is the whole assertion.
    QVERIFY(versus::video::testOnlyPrefersRgbInputForPreference(name, true, true) !=
            versus::video::testOnlyPrefersRgbInputForPreference(name, true, false));

    // The same pair for the Intel name, because the rule has two vendor branches
    // and a call site could carry the signal into only one of them.
    const char *const intel = "Intel Quick Sync Video H.264 Encoder MFT";
    QVERIFY(!versus::video::testOnlyPrefersRgbInputForPreference(intel, true, true));
    QVERIFY(versus::video::testOnlyPrefersRgbInputForPreference(intel, true, false));

    // And the default the app actually ships: packing off, so BGRA frames, so the
    // original optimisation still applies to an NVIDIA MFT.
    QVERIFY(versus::video::testOnlyPrefersRgbInputForPreference(name, true, false));
}

void TestEncoderOutputConfig::testMfInputPreferenceNeedsAHardwareEncoder() {
    // A software encoder has no vendor MFT to feed, so the vendor rule does not
    // apply whatever the frames are.
    QVERIFY(!versus::video::mfInputPrefersRgb32(/*hardwareEncoderActive=*/false,
                                                "NVIDIA H.264 Encoder MFT", false));
    QVERIFY(!versus::video::mfInputPrefersRgb32(false, "Intel Quick Sync Video", false));
}

void TestEncoderOutputConfig::testMfInputPreferenceIgnoresNonVendorEncoders() {
    // "H264 Encoder MFT" is the generic name the software fallback uses; it is
    // neither Intel nor NVIDIA, so neither branch of the vendor rule applies.
    QVERIFY(!versus::video::mfInputPrefersRgb32(true, "H264 Encoder MFT", false));
    QVERIFY(!versus::video::mfInputPrefersRgb32(true, "H264 Encoder MFT", true));
    // An empty name is not a vendor either, and must not be read as one.
    QVERIFY(!versus::video::mfInputPrefersRgb32(true, "", false));
}

QTEST_MAIN(TestEncoderOutputConfig)

#include "test_encoder_output_config.moc"
