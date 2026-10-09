#include <QtTest/QtTest>

#include "versus/video/encoder_output_config.h"

// The encoder-config boundary is the ONE place where packing is applied.
// Everything upstream (videoConfig_, activeHqWidth_/activeHqHeight_) keeps BASE
// dimensions; only the config handed to VideoEncoder::initialize() carries the
// doubled width. These gates pin that contract, plus the dual-track VP9 alpha
// semantics that must survive the move out of versus_app.cpp unchanged.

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

QTEST_MAIN(TestEncoderOutputConfig)

#include "test_encoder_output_config.moc"
