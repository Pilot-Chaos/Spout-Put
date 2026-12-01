#include <QtTest/QtTest>

#include <algorithm>
#include <string>
#include <vector>

#include "versus/video/encoder_selection.h"

using namespace versus::video;
using namespace versus::video::detail;

class TestEncoderSelection : public QObject {
    Q_OBJECT

  private slots:
    void testAutoOrderPrefersTheOnlyVendor();
    void testAutoOrderMixedAndUnknownVendors();
    void testExplicitAmfStaysNativeWhenInProcessMfEnabled();
    void testExplicitQsvStillForcesTheChild();
    void testAutoH265AndAv1StayNative();
    void testForceFfmpegWins();
    void testAllowsExternalChildFallback();
    void testAutoH264CanUseTheSoftwareChild();
    void testAmfArgsCodecSpecificTails();
};

namespace {

EncoderConfig makeConfig(VideoCodec codec,
                         HardwareEncoder hardware,
                         bool explicitSelection,
                         bool preferInProcessMf = false) {
    EncoderConfig c;
    c.codec = codec;
    c.preferredHardware = hardware;
    c.explicitEncoderSelection = explicitSelection;
    c.preferInProcessMf = preferInProcessMf;
    return c;
}

bool hasPair(const std::vector<std::string> &args,
             const std::string &name,
             const std::string &value) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == name && args[i + 1] == value) {
            return true;
        }
    }
    return false;
}

bool hasToken(const std::vector<std::string> &args, const std::string &token) {
    return std::find(args.begin(), args.end(), token) != args.end();
}

}  // namespace

void TestEncoderSelection::testAutoOrderPrefersTheOnlyVendor() {
    QVERIFY(autoEncoderCandidateOrder({.amd = true}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::AMF, HardwareEncoder::None}));
    QVERIFY(autoEncoderCandidateOrder({.nvidia = true}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::NVENC, HardwareEncoder::None}));
    QVERIFY(autoEncoderCandidateOrder({.intel = true}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::QuickSync, HardwareEncoder::None}));
}

void TestEncoderSelection::testAutoOrderMixedAndUnknownVendors() {
    QVERIFY(autoEncoderCandidateOrder({.amd = true, .nvidia = true}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::NVENC, HardwareEncoder::AMF,
                                          HardwareEncoder::None}));
    QVERIFY(autoEncoderCandidateOrder({.amd = true, .intel = true}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::QuickSync, HardwareEncoder::AMF,
                                          HardwareEncoder::None}));
    QVERIFY(autoEncoderCandidateOrder({.amd = true, .nvidia = true, .intel = true}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::NVENC, HardwareEncoder::QuickSync,
                                          HardwareEncoder::AMF, HardwareEncoder::None}));
    QVERIFY(autoEncoderCandidateOrder({}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::NVENC, HardwareEncoder::QuickSync,
                                          HardwareEncoder::AMF, HardwareEncoder::None}));
}

void TestEncoderSelection::testExplicitAmfStaysNativeWhenInProcessMfEnabled() {
    QVERIFY(!requiresExternalFfmpeg(makeConfig(VideoCodec::H264, HardwareEncoder::AMF, true, false)));
    QVERIFY(!requiresExternalFfmpeg(makeConfig(VideoCodec::H265, HardwareEncoder::AMF, true, true)));
    QVERIFY(!requiresExternalFfmpeg(makeConfig(VideoCodec::AV1, HardwareEncoder::AMF, true, true)));

    // Bench child arm with preferInProcessMf=false still forces the child.
    QVERIFY(requiresExternalFfmpeg(makeConfig(VideoCodec::H265, HardwareEncoder::AMF, true, false)));
    QVERIFY(requiresExternalFfmpeg(makeConfig(VideoCodec::AV1, HardwareEncoder::AMF, true, false)));

    // VP8/VP9 have no in-process MFT and always require the child.
    QVERIFY(requiresExternalFfmpeg(makeConfig(VideoCodec::VP8, HardwareEncoder::AMF, true, true)));
    QVERIFY(requiresExternalFfmpeg(makeConfig(VideoCodec::VP9, HardwareEncoder::AMF, true, true)));
}

void TestEncoderSelection::testExplicitQsvStillForcesTheChild() {
    QVERIFY(requiresExternalFfmpeg(
        makeConfig(VideoCodec::H264, HardwareEncoder::QuickSync, true, false)));
    QVERIFY(requiresExternalFfmpeg(
        makeConfig(VideoCodec::H265, HardwareEncoder::QuickSync, true, true)));
    QVERIFY(requiresExternalFfmpeg(
        makeConfig(VideoCodec::AV1, HardwareEncoder::QuickSync, true, true)));
}

void TestEncoderSelection::testAutoH265AndAv1StayNative() {
    for (VideoCodec codec : {VideoCodec::H265, VideoCodec::AV1}) {
        QVERIFY(!requiresExternalFfmpeg(makeConfig(codec, HardwareEncoder::NVENC, false, true)));
        QVERIFY(requiresExternalFfmpeg(makeConfig(codec, HardwareEncoder::NVENC, false, false)));
    }
}

void TestEncoderSelection::testForceFfmpegWins() {
    EncoderConfig c = makeConfig(VideoCodec::AV1, HardwareEncoder::AMF, true, true);
    c.forceFfmpegNvenc = true;
    QVERIFY(requiresExternalFfmpeg(c));
}

void TestEncoderSelection::testAllowsExternalChildFallback() {
    // Explicit AMF and QuickSync must stay native or fail cleanly; no child fallback.
    for (VideoCodec codec : {VideoCodec::H264, VideoCodec::H265, VideoCodec::AV1}) {
        QVERIFY(!allowsExternalChildFallback(
            makeConfig(codec, HardwareEncoder::AMF, true, codec != VideoCodec::H264)));
        QVERIFY(!allowsExternalChildFallback(
            makeConfig(codec, HardwareEncoder::QuickSync, true, codec != VideoCodec::H264)));
    }

    // forceFfmpegNvenc never falls back through this gate.
    EncoderConfig forced = makeConfig(VideoCodec::AV1, HardwareEncoder::NVENC, false, true);
    forced.forceFfmpegNvenc = true;
    QVERIFY(!allowsExternalChildFallback(forced));

    // Explicit Software for H.265/AV1 must still reach libkvazaar / libaom-av1 via the child,
    // while Explicit Software H.264 uses MF software only here.
    QVERIFY(allowsExternalChildFallback(
        makeConfig(VideoCodec::H265, HardwareEncoder::None, true, true)));
    QVERIFY(allowsExternalChildFallback(
        makeConfig(VideoCodec::AV1, HardwareEncoder::None, true, true)));
    QVERIFY(!allowsExternalChildFallback(
        makeConfig(VideoCodec::H264, HardwareEncoder::None, true, false)));

    // Explicit NVENC for H.265/AV1 can fall back to nvenc child; H.264 uses shouldRetryH264NvencWithFfmpeg.
    QVERIFY(allowsExternalChildFallback(
        makeConfig(VideoCodec::H265, HardwareEncoder::NVENC, true, true)));
    QVERIFY(allowsExternalChildFallback(
        makeConfig(VideoCodec::AV1, HardwareEncoder::NVENC, true, true)));
    QVERIFY(!allowsExternalChildFallback(
        makeConfig(VideoCodec::H264, HardwareEncoder::NVENC, true, false)));

    // Auto allows child fallback for all three codecs.
    for (VideoCodec codec : {VideoCodec::H264, VideoCodec::H265, VideoCodec::AV1}) {
        QVERIFY(allowsExternalChildFallback(
            makeConfig(codec, HardwareEncoder::NVENC, false, codec != VideoCodec::H264)));
    }
}

void TestEncoderSelection::testAutoH264CanUseTheSoftwareChild() {
    QVERIFY(allowsH264SoftwareChildFallback(
        makeConfig(VideoCodec::H264, HardwareEncoder::NVENC, false, false)));
    QVERIFY(!allowsH264SoftwareChildFallback(
        makeConfig(VideoCodec::H264, HardwareEncoder::AMF, true, false)));
    QVERIFY(!allowsH264SoftwareChildFallback(
        makeConfig(VideoCodec::H264, HardwareEncoder::None, true, false)));
    QVERIFY(!allowsH264SoftwareChildFallback(
        makeConfig(VideoCodec::H264, HardwareEncoder::NVENC, true, false)));

    EncoderConfig forced = makeConfig(VideoCodec::H264, HardwareEncoder::NVENC, false, false);
    forced.forceFfmpegNvenc = true;
    QVERIFY(!allowsH264SoftwareChildFallback(forced));

    QVERIFY(!allowsH264SoftwareChildFallback(
        makeConfig(VideoCodec::AV1, HardwareEncoder::NVENC, false, true)));
    QVERIFY(!allowsH264SoftwareChildFallback(
        makeConfig(VideoCodec::H265, HardwareEncoder::NVENC, false, true)));
}

void TestEncoderSelection::testAmfArgsCodecSpecificTails() {
    for (VideoCodec codec : {VideoCodec::H264, VideoCodec::H265, VideoCodec::AV1}) {
        const auto args = amfEncoderArgs(codec);
        QVERIFY(hasPair(args, "-usage", "lowlatency"));
        QVERIFY(hasPair(args, "-quality", "balanced"));
        QVERIFY(hasPair(args, "-rc", "cbr"));
        QVERIFY(hasPair(args, "-enforce_hrd", "1"));
        QVERIFY(hasPair(args, "-async_depth", "1"));
    }

    const auto av1 = amfEncoderArgs(VideoCodec::AV1);
    QVERIFY(hasPair(av1, "-bf", "0"));
    QVERIFY(hasPair(av1, "-forced_idr", "1"));
    QVERIFY(hasPair(av1, "-header_insertion_mode", "frame"));
    QVERIFY(!hasToken(av1, "-header_spacing"));
    QVERIFY(!hasToken(av1, "-aud"));
    QVERIFY(!hasToken(av1, "idr"));

    const auto h264 = amfEncoderArgs(VideoCodec::H264);
    QVERIFY(hasPair(h264, "-bf", "0"));
    QVERIFY(hasPair(h264, "-forced_idr", "1"));
    QVERIFY(hasPair(h264, "-aud", "1"));
    QVERIFY(hasPair(h264, "-header_spacing", "1"));
    QVERIFY(!hasToken(h264, "-header_insertion_mode"));

    const auto hevc = amfEncoderArgs(VideoCodec::H265);
    QVERIFY(hasPair(hevc, "-forced_idr", "1"));
    QVERIFY(hasPair(hevc, "-aud", "1"));
    QVERIFY(hasPair(hevc, "-header_insertion_mode", "idr"));
    QVERIFY(!hasToken(hevc, "-bf"));
    QVERIFY(!hasToken(hevc, "-header_spacing"));
}

QTEST_MAIN(TestEncoderSelection)

#include "test_encoder_selection.moc"
