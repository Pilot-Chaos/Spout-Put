#include <QtTest/QtTest>

#include "versus/video/encoder_output_config.h"
#include "versus/video/window_capture.h"

// The encoder-config boundary is the ONE place where packing is applied.
// Everything upstream (videoConfig_, activeHqWidth_/activeHqHeight_) keeps BASE
// dimensions; only the config handed to VideoEncoder::initialize() carries the
// doubled width. These gates pin that contract, plus the dual-track VP9 alpha
// semantics that must survive the move out of versus_app.cpp unchanged.
//
// The Media Foundation input-preference gates below also pin the CALL SITE, not
// only the rule: `versus::video::mfInputPrefersRgb32` is pure and gated directly,
// but `Impl::shouldPreferRgbInput` is where the frame-format signal enters, and a
// rule that is gated is not the same claim as a rule that is read. The bridges at
// the top of this file are the same three-layer test-only shape the parity oracle
// and the ingest gate use.

namespace versus::video {

// Defined in video_encoder.cpp as a forwarding call into
// VideoEncoder::Impl::shouldPreferRgbInput, which is private. Declared here rather
// than in a product header so no shipped translation unit can call it.
bool testOnlyPrefersRgbInputForPreference(const std::string &encoderName,
                                          bool hardware,
                                          bool framesArePackedNv12);

// The same bridge for the warm-up probe's frame shape, forwarding to
// warmupProbeFrame - the helper the probe itself calls, so the gate and the probe
// cannot drift. The shape returns its format as an int because CapturedFrame's
// enum is not visible in video_encoder.h; the assertions cast it back.
VideoEncoder::ProbeFrameShape testOnlyWarmupProbeFrameForIngest(int encoderWidth,
                                                                int encoderHeight,
                                                                bool framesArePackedNv12,
                                                                bool externalInputIsGray);

// The GAME_CAPTURE_MF_INPUT parser, which is private to video_encoder.cpp. The
// values match Impl's own enum, and are declared as one here so the assertions read
// as states rather than as bare integers. It takes the raw value rather than reading
// the environment: on this build the test binary's static CRT and Qt's dynamic one
// do not share an environment block, so a qputenv from the test does not reach the
// product code's getenv. The precedence (override read before the rule) is
// structural in chooseInputType and unchanged.
enum MfPreferenceForTesting { MfAutoForTesting = 0, MfNv12ForTesting = 1, MfRgb32ForTesting = 2 };
int testOnlyMfInputPreferenceForIngest(const char *rawValue);

// The route predicate and the non-H.264 keyframe reader are file-static in
// video_encoder.cpp; these bridges let the gates read the same functions the
// shipping path calls rather than a copy of their rules.
bool testOnlyRequiresExternalFfmpeg(const EncoderConfig &config);
bool testOnlyAccessUnitIsKeyframe(VideoCodec codec, const std::vector<uint8_t> &accessUnit);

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
    void testPackedGeometryMatrixOnBothAxes();
    void testPackedGeometryAccepts1080pSbsForEveryCodec();
    void testPackedGeometryWarningNamesGeometryCodecAndOptions();
    void testPackingSetsTheNv12FramePreference();
    void testInProcessMfPreferenceFollowsTheMeasuredCodecs();
    void testRoutePredicateFollowsTheMeasuredCodecs();
    void testNonH264KeyframeReader();
    void testPackedZeroCopyReasonNamesTheFirstFailingCondition();
    void testMfInputPreferenceFollowsTheFrameFormatNotTheVendor();
    void testMfInputPreferenceKeepsTheVendorRuleForBgraFrames();
    void testMfInputPreferenceCallSiteReadsTheFrameFormat();
    void testMfInputPreferenceLeavesTheOverrideInCharge();
    void testWarmupProbeFrameMatchesTheFramesTheEncoderWillGet();
    void testWarmupProbeFrameIsGrayForTheAlphaTrack();
    void testMfInputPreferenceNeedsAHardwareEncoder();
    void testMfInputPreferenceIgnoresNonVendorEncoders();
    void testEffectiveCameraEncodeFps();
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

void TestEncoderOutputConfig::testPackedGeometryMatrixOnBothAxes()
{
    using versus::video::packedGeometryFitsEncoder;
    // The measured matrix (technology/encoders/NVENC encoding constraints.md). H.264 is capped on
    // BOTH axes at 4096: 3840x1080 and the two 4096 cases were encoded, while 4160x1080, 5120x1440
    // and 4096x4352 all failed - the height case is what the width-only check used to miss.
    QCOMPARE(packedGeometryFitsEncoder(3840, 1080, VideoCodec::H264), true);   // 1080p SBS
    QCOMPARE(packedGeometryFitsEncoder(4096, 1080, VideoCodec::H264), true);
    QCOMPARE(packedGeometryFitsEncoder(4096, 4096, VideoCodec::H264), true);
    QCOMPARE(packedGeometryFitsEncoder(4160, 1080, VideoCodec::H264), false);
    QCOMPARE(packedGeometryFitsEncoder(5120, 1440, VideoCodec::H264), false);
    QCOMPARE(packedGeometryFitsEncoder(4096, 4352, VideoCodec::H264), false);

    // HEVC and AV1 accepted 5120x1440 and 8192x8192 on the same machine.
    QCOMPARE(packedGeometryFitsEncoder(5120, 1440, VideoCodec::H265), true);
    QCOMPARE(packedGeometryFitsEncoder(8192, 8192, VideoCodec::H265), true);
    QCOMPARE(packedGeometryFitsEncoder(5120, 1440, VideoCodec::AV1), true);
    QCOMPARE(packedGeometryFitsEncoder(8192, 8192, VideoCodec::AV1), true);
    QCOMPARE(packedGeometryFitsEncoder(8193, 1440, VideoCodec::AV1), false);

    // The limits themselves are the single source of the numbers.
    QCOMPARE(versus::video::packedGeometryLimits(VideoCodec::H264).maxWidth, 4096);
    QCOMPARE(versus::video::packedGeometryLimits(VideoCodec::H264).maxHeight, 4096);
    QCOMPARE(versus::video::packedGeometryLimits(VideoCodec::H265).maxWidth, 8192);
    QCOMPARE(versus::video::packedGeometryLimits(VideoCodec::AV1).maxHeight, 8192);
}

void TestEncoderOutputConfig::testPackedGeometryAccepts1080pSbsForEveryCodec()
{
    using versus::video::packedGeometryFitsEncoder;
    // A 1920x1080 source packs to 3840x1080, which must stay valid on every codec: the packing
    // feature is not supposed to require HEVC for the ordinary case.
    for (const VideoCodec codec : {VideoCodec::H264, VideoCodec::H265, VideoCodec::AV1}) {
        QVERIFY2(packedGeometryFitsEncoder(3840, 1080, codec), "1080p SBS must be accepted");
    }
}

void TestEncoderOutputConfig::testPackedGeometryWarningNamesGeometryCodecAndOptions()
{
    const std::string h264 =
        versus::video::packedGeometryWarning(5120, 1440, VideoCodec::H264, HardwareEncoder::NVENC);
    // The geometry, on both axes, and the codec/backend that refused it.
    QVERIFY2(h264.find("5120x1440") != std::string::npos, h264.c_str());
    QVERIFY2(h264.find("4096x4096") != std::string::npos, h264.c_str());
    QVERIFY2(h264.find("H.264") != std::string::npos, h264.c_str());
    QVERIFY2(h264.find("NVENC") != std::string::npos, h264.c_str());
    // The three ways out, because the encoder's own refusal names none of them.
    QVERIFY2(h264.find("Lower the resolution") != std::string::npos, h264.c_str());
    QVERIFY2(h264.find("turn alpha packing off") != std::string::npos, h264.c_str());
    QVERIFY2(h264.find("HEVC or AV1") != std::string::npos, h264.c_str());

    // A software H.264 encoder shares the ceiling, so the text must not promise a fallback.
    const std::string software =
        versus::video::packedGeometryWarning(4160, 1080, VideoCodec::H264, HardwareEncoder::None);
    QVERIFY2(software.find("4160x1080") != std::string::npos, software.c_str());
    QVERIFY2(software.find("software") != std::string::npos, software.c_str());
    QVERIFY2(software.find("HEVC or AV1") != std::string::npos, software.c_str());

    // HEVC/AV1 refusals say the codec is already at its maximum instead of offering a bigger codec.
    const std::string hevc =
        versus::video::packedGeometryWarning(9000, 1440, VideoCodec::H265, HardwareEncoder::NVENC);
    QVERIFY2(hevc.find("9000x1440") != std::string::npos, hevc.c_str());
    QVERIFY2(hevc.find("8192x8192") != std::string::npos, hevc.c_str());
    QVERIFY2(hevc.find("already at its maximum") != std::string::npos, hevc.c_str());
}
// `prefersNv12Frames` is the statement that lets the Media Foundation input-type
// choice know the frame format before any frame exists. It is set by the one
// function that knows packing was requested and is about to clear the evidence.
void TestEncoderOutputConfig::testInProcessMfPreferenceFollowsTheMeasuredCodecs() {
    // AV1 and HEVC were measured against the FFmpeg child on the same frames
    // (docs/mf-quality-ab-2026-11-01.md). H.264 already uses MF by construction,
    // and VP9 is software-only in the child, so neither is redirected.
    EncoderConfig config = baseConfig();

    config.codec = VideoCodec::AV1;
    QCOMPARE(versus::video::primaryVideoEncoderConfig(config).preferInProcessMf, true);

    config.codec = VideoCodec::H265;
    QCOMPARE(versus::video::primaryVideoEncoderConfig(config).preferInProcessMf, true);

    config.codec = VideoCodec::H264;
    QCOMPARE(versus::video::primaryVideoEncoderConfig(config).preferInProcessMf, false);

    config.codec = VideoCodec::VP9;
    QCOMPARE(versus::video::primaryVideoEncoderConfig(config).preferInProcessMf, false);

    // The CODEC decides: a caller's explicit field does not survive derivation, so
    // a stale base config cannot send VP9 at a non-existent MFT, and the harness's
    // child arm is selected by overriding the derived config rather than the base.
    EncoderConfig forced = baseConfig();
    forced.codec = VideoCodec::VP9;
    forced.preferInProcessMf = true;
    QCOMPARE(versus::video::primaryVideoEncoderConfig(forced).preferInProcessMf, false);

    // The second streams clear it beside prefersNv12Frames: an AV1 base config has
    // already been through the derivation, and the alpha track is always VP9
    // software while LQ is H.264 - neither may inherit an in-process route.
    EncoderConfig av1Base = baseConfig();
    av1Base.codec = VideoCodec::AV1;
    av1Base.alphaPacking = AlphaPacking::SideBySideHorizontal;
    const EncoderConfig derivedPrimary =
        versus::video::primaryVideoEncoderConfig(av1Base);
    QCOMPARE(derivedPrimary.preferInProcessMf, true);
    QCOMPARE(versus::video::alphaVideoEncoderConfig(derivedPrimary).preferInProcessMf, false);
    QCOMPARE(versus::video::lqVideoEncoderConfig(derivedPrimary, 640, 360, 30, 2000)
                 .preferInProcessMf,
             false);
}

// The route predicate is what initialize() acts on; the derivation gate above only
// proves the flag is set. VP9 and H.264 must keep their measured routes.
void TestEncoderOutputConfig::testRoutePredicateFollowsTheMeasuredCodecs() {
    EncoderConfig config = baseConfig();

    config.codec = VideoCodec::H264;
    config.preferInProcessMf = false;
    QCOMPARE(versus::video::testOnlyRequiresExternalFfmpeg(config), false);
    config.explicitEncoderSelection = true;
    config.preferredHardware = HardwareEncoder::QuickSync;
    QCOMPARE(versus::video::testOnlyRequiresExternalFfmpeg(config), true);
    config.explicitEncoderSelection = false;
    config.preferredHardware = HardwareEncoder::NVENC;
    config.forceFfmpegNvenc = true;
    QCOMPARE(versus::video::testOnlyRequiresExternalFfmpeg(config), true);
    config.forceFfmpegNvenc = false;

    config.codec = VideoCodec::AV1;
    config.preferInProcessMf = true;
    QCOMPARE(versus::video::testOnlyRequiresExternalFfmpeg(config), false);
    config.preferInProcessMf = false;
    QCOMPARE(versus::video::testOnlyRequiresExternalFfmpeg(config), true);
    config.preferInProcessMf = true;
    // Explicit AMD and QuickSync both require the FFmpeg child: FFmpeg exposes AMF
    // on a host that registers no native AMD MFT, and QSV has its own child encoder.
    config.explicitEncoderSelection = true;
    config.preferredHardware = HardwareEncoder::AMF;
    QCOMPARE(versus::video::testOnlyRequiresExternalFfmpeg(config), true);
    config.preferredHardware = HardwareEncoder::QuickSync;
    QCOMPARE(versus::video::testOnlyRequiresExternalFfmpeg(config), true);

    config.explicitEncoderSelection = false;
    config.preferredHardware = HardwareEncoder::NVENC;
    config.codec = VideoCodec::H265;
    QCOMPARE(versus::video::testOnlyRequiresExternalFfmpeg(config), false);

    // No in-process encoder exists for these, so the flag cannot move them.
    config.codec = VideoCodec::VP9;
    QCOMPARE(versus::video::testOnlyRequiresExternalFfmpeg(config), true);
    config.codec = VideoCodec::VP8;
    QCOMPARE(versus::video::testOnlyRequiresExternalFfmpeg(config), true);
}

// The in-process MF path flags keyframes from MFSampleExtension_CleanPoint and
// falls back to the elementary stream. Gates the reader the fallback uses.
void TestEncoderOutputConfig::testNonH264KeyframeReader() {
    using versus::video::testOnlyAccessUnitIsKeyframe;

    // H.264 Annex-B: IDR (5) is a keyframe; non-IDR slice (1) is not.
    QCOMPARE(testOnlyAccessUnitIsKeyframe(VideoCodec::H264, {0, 0, 0, 1, 0x65, 0x88}), true);
    QCOMPARE(testOnlyAccessUnitIsKeyframe(VideoCodec::H264, {0, 0, 0, 1, 0x41, 0x88}), false);

    // HEVC: IRAP NAL type 16 is a keyframe; TRAIL_R type 1 is not.
    QCOMPARE(testOnlyAccessUnitIsKeyframe(VideoCodec::H265, {0, 0, 0, 1, 0x20, 0x01}), true);
    QCOMPARE(testOnlyAccessUnitIsKeyframe(VideoCodec::H265, {0, 0, 0, 1, 0x02, 0x01}), false);

    // AV1: temporal delimiter, then OBU_FRAME whose frame header says KEY_FRAME
    // (frame_type 0) versus INTER_FRAME (frame_type 1).
    const std::vector<std::uint8_t> keyFrame = {0x12, 0x00, 0x32, 0x03, 0x00, 0xAA, 0xBB};
    const std::vector<std::uint8_t> interFrame = {0x12, 0x00, 0x32, 0x03, 0x20, 0xAA, 0xBB};
    QCOMPARE(testOnlyAccessUnitIsKeyframe(VideoCodec::AV1, keyFrame), true);
    QCOMPARE(testOnlyAccessUnitIsKeyframe(VideoCodec::AV1, interFrame), false);

    // A truncated or malformed unit must answer false, never read past the end.
    QCOMPARE(testOnlyAccessUnitIsKeyframe(VideoCodec::AV1, {0x32}), false);
    QCOMPARE(testOnlyAccessUnitIsKeyframe(VideoCodec::AV1, {}), false);
    QCOMPARE(testOnlyAccessUnitIsKeyframe(VideoCodec::H265, {}), false);
}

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

    // The two above pass an UNPRIMED source, so they only prove those constructors
    // do not SET the flag. Pin the argument as well: both must clear it even when
    // handed a config that has already been through the packing step, or a future
    // caller that passes a primed config leaks "these frames are NV12" into an
    // encoder that is never handed NV12 frames. The alpha track is fed Gray and the
    // LQ stream is a separate H.264 stream at its own geometry.
    const EncoderConfig primed = versus::video::primaryVideoEncoderConfig(packedSource);
    QCOMPARE(primed.prefersNv12Frames, true);
    QCOMPARE(versus::video::alphaVideoEncoderConfig(primed).prefersNv12Frames, false);
    QCOMPARE(versus::video::lqVideoEncoderConfig(primed, 640, 360, 30, 2000).prefersNv12Frames,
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

// The operator's escape hatch, pinned so a later change cannot quietly read the
// rule first. `GAME_CAPTURE_MF_INPUT=rgb` is what reproduced V23's failing
// configuration and `=nv12` is what made the same build work, so the VALUES matter:
// an unparseable or missing value must fall back to Auto (the rule decides), and an
// explicit one must win.
void TestEncoderOutputConfig::testMfInputPreferenceLeavesTheOverrideInCharge() {
    using versus::video::testOnlyMfInputPreferenceForIngest;

    // Unset and empty are Auto, which is the state the rule answers for.
    QCOMPARE(testOnlyMfInputPreferenceForIngest(nullptr),
             static_cast<int>(versus::video::MfAutoForTesting));
    QCOMPARE(testOnlyMfInputPreferenceForIngest(""),
             static_cast<int>(versus::video::MfAutoForTesting));

    // Forcing NV12 is what made the packed H.264 configuration work before the
    // preference was fixed, and it must keep working as an override.
    QCOMPARE(testOnlyMfInputPreferenceForIngest("nv12"),
             static_cast<int>(versus::video::MfNv12ForTesting));
    // Case-insensitive, like the encoder-name matching elsewhere.
    QCOMPARE(testOnlyMfInputPreferenceForIngest("NV12"),
             static_cast<int>(versus::video::MfNv12ForTesting));

    // The case that reproduces the defect, and it MUST stay reachable: an explicit
    // RGB32 request has to reach chooseInputType even though the frames are packed
    // NV12. That is a deliberate escape hatch, not an oversight - V23 could not be
    // reproduced without it, and this is the configuration the operator was in.
    QCOMPARE(testOnlyMfInputPreferenceForIngest("rgb"),
             static_cast<int>(versus::video::MfRgb32ForTesting));
    QCOMPARE(testOnlyMfInputPreferenceForIngest("RGB32"),
             static_cast<int>(versus::video::MfRgb32ForTesting));
    QCOMPARE(testOnlyMfInputPreferenceForIngest("argb"),
             static_cast<int>(versus::video::MfRgb32ForTesting));
    QCOMPARE(testOnlyMfInputPreferenceForIngest("ARGB32"),
             static_cast<int>(versus::video::MfRgb32ForTesting));

    // An unrecognised value is Auto, so a typo does not silently change behaviour
    // in either direction.
    QCOMPARE(testOnlyMfInputPreferenceForIngest("not-a-mode"),
             static_cast<int>(versus::video::MfAutoForTesting));
}

// Minor 1: the warm-up probe's frame format, which is the MANDATORY half of the
// NV12 input-preference fix - without it, correcting the preference alone fails
// the probe (and with it initialisation) instead of the live frames. Nothing else
// covers it: a mutation restoring the unconditional BGRA probe leaves every other
// assertion in this suite green, which was checked by building it.
//
// The probe frame must BE the format the live frames will be, so it is asserted
// together with the preference the same config produces: one config, both halves.
void TestEncoderOutputConfig::testWarmupProbeFrameMatchesTheFramesTheEncoderWillGet() {
    // Packing on: the frames are packed NV12, so the preference must not ask for
    // ARGB32 AND the probe must hand the encoder NV12. Asserting only one of these
    // was the gap.
    constexpr int kPackedWidth = 3840;
    constexpr int kPackedHeight = 1080;
    const versus::video::VideoEncoder::ProbeFrameShape packedProbe =
        versus::video::testOnlyWarmupProbeFrameForIngest(kPackedWidth, kPackedHeight,
                                                         /*framesArePackedNv12=*/true,
                                                         /*externalInputIsGray=*/false);
    QCOMPARE(packedProbe.format,
             static_cast<int>(versus::video::CapturedFrame::Format::NV12));
    QCOMPARE(packedProbe.stride, kPackedWidth);
    // The exact byte count, so a probe sized from the 2W x H BGRA intermediate -
    // or from a stride that is not the packed width - is caught rather than
    // converted silently.
    QCOMPARE(packedProbe.bytes,
             static_cast<std::size_t>(kPackedWidth) * static_cast<std::size_t>(kPackedHeight) * 3u / 2u);

    // Packing off: the frames are BGRA, the vendor rule may prefer ARGB32, and the
    // probe must match THAT. This is the direction that keeps the original
    // optimisation from being lost to this fix.
    const versus::video::VideoEncoder::ProbeFrameShape bgraProbe =
        versus::video::testOnlyWarmupProbeFrameForIngest(1920, 1080,
                                                         /*framesArePackedNv12=*/false,
                                                         /*externalInputIsGray=*/false);
    QCOMPARE(bgraProbe.format,
             static_cast<int>(versus::video::CapturedFrame::Format::BGRA));
    QCOMPARE(bgraProbe.stride, 1920 * 4);
    QCOMPARE(bgraProbe.bytes, static_cast<std::size_t>(1920) * 4u * 1080u);

    // One input differs, so any constant answer fails one of the two above; this
    // states it as the property rather than leaving it to the reader.
    QVERIFY(packedProbe.format != bgraProbe.format);
}

// The Gray arm is what the VP9 alpha-track encoder is fed, and it takes precedence
// over the packing state because that encoder never packs. It is driven explicitly
// because the condition is the FFmpeg backend's own state, not a function of the
// config - reading enableAlpha instead would be a second, divergent definition.
void TestEncoderOutputConfig::testWarmupProbeFrameIsGrayForTheAlphaTrack() {
    const versus::video::VideoEncoder::ProbeFrameShape grayProbe =
        versus::video::testOnlyWarmupProbeFrameForIngest(1920, 1080,
                                                         /*framesArePackedNv12=*/false,
                                                         /*externalInputIsGray=*/true);
    QCOMPARE(grayProbe.format,
             static_cast<int>(versus::video::CapturedFrame::Format::Gray));
    QCOMPARE(grayProbe.stride, 1920);
    // One byte per pixel: the alpha track is a luma-only plane.
    QCOMPARE(grayProbe.bytes, static_cast<std::size_t>(1920) * 1080u);

    // Precedence: the same call with the packing flag set must still be Gray, so a
    // VP9 alpha encoder is never handed NV12 just because another stream packs.
    const versus::video::VideoEncoder::ProbeFrameShape grayDespitePacking =
        versus::video::testOnlyWarmupProbeFrameForIngest(1920, 1080,
                                                         /*framesArePackedNv12=*/true,
                                                         /*externalInputIsGray=*/true);
    QCOMPARE(grayDespitePacking.format,
             static_cast<int>(versus::video::CapturedFrame::Format::Gray));
}

// The zero-copy fallback reason is a pure mapping; the encoder's own state only
// feeds it. Each case is one of accept's checks, and the final two prove the FIRST
// failing condition wins: a host that is both unaware and non-NV12 is diagnosed as
// unaware (the actionable cause), not as an NV12 mismatch.
void TestEncoderOutputConfig::testPackedZeroCopyReasonNamesTheFirstFailingCondition() {
    using V = versus::video::VideoEncoder;
    const auto reason = [](bool externalChild, bool inProcessReady, bool hardware, bool aware,
                           bool adoptedDevice, bool deviceManager, bool attachFailed,
                           bool nv12Input) {
        return V::testOnlyPackedZeroCopyReason(externalChild, inProcessReady, hardware, aware,
                                               adoptedDevice, deviceManager, attachFailed,
                                               nv12Input);
    };
    QCOMPARE(reason(false, true, true, true, true, true, false, true), std::string());
    QVERIFY(reason(true, true, true, true, true, true, false, true).find("FFmpeg child") !=
            std::string::npos);
    QVERIFY(reason(false, false, true, true, true, true, false, true).find("not initialised") !=
            std::string::npos);
    QVERIFY(reason(false, true, false, true, true, true, false, true).find("not a hardware") !=
            std::string::npos);
    QVERIFY(reason(false, true, true, false, true, true, false, true).find("D3D11 awareness") !=
            std::string::npos);
    QVERIFY(reason(false, true, true, true, false, true, false, true).find("no DXGI device") !=
            std::string::npos);
    QVERIFY(reason(false, true, true, true, true, false, false, true).find("device manager") !=
            std::string::npos);
    QVERIFY(reason(false, true, true, true, true, true, true, true).find("device manager") !=
            std::string::npos);
    QVERIFY(reason(false, true, true, true, true, true, false, false).find("not NV12") !=
            std::string::npos);
    QVERIFY(reason(false, true, true, false, false, false, true, false).find("D3D11 awareness") !=
            std::string::npos);
    QVERIFY(reason(true, false, false, false, false, false, true, false).find("FFmpeg child") !=
            std::string::npos);
}

void TestEncoderOutputConfig::testEffectiveCameraEncodeFps() {
    using versus::video::effectiveCameraEncodeFps;

    // Encoding FPS above camera FPS is capped to camera FPS.
    QCOMPARE(effectiveCameraEncodeFps(60, 30), 30);
    QCOMPARE(effectiveCameraEncodeFps(60, 60, 29.97), 30);
    QCOMPARE(effectiveCameraEncodeFps(60, 30, 23.976), 24);

    // Encoding FPS below camera FPS is preserved.
    QCOMPARE(effectiveCameraEncodeFps(30, 60), 30);
    QCOMPARE(effectiveCameraEncodeFps(30, 60, 59.94), 30);
    QCOMPARE(effectiveCameraEncodeFps(60, 60, 60.0), 60);

    // Bogus < 5.0 negotiated FPS is ignored in favor of requested camera FPS.
    QCOMPARE(effectiveCameraEncodeFps(60, 30, 0.0), 30);
    QCOMPARE(effectiveCameraEncodeFps(60, 60, 2.5), 60);

    // Non-positive encode FPS falls back to the camera rate (or 30 when unconfigured).
    QCOMPARE(effectiveCameraEncodeFps(0, 24), 24);
    QCOMPARE(effectiveCameraEncodeFps(0, 0, 0.0), 30);
}

QTEST_MAIN(TestEncoderOutputConfig)

#include "test_encoder_output_config.moc"
