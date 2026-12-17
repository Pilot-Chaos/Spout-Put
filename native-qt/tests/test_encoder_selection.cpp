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
    void testAutoH264HardwareChildOrderMatchesDetectedVendors();
    void testExplicitAmfTakesTheFfmpegChild();
    void testExplicitQsvStillForcesTheChild();
    void testAutoH265AndAv1StayNative();
    void testForceFfmpegWins();
    void testAllowsExternalChildFallback();
    void testAutoH264CanUseTheSoftwareChild();
    void testAmfArgsCodecSpecificTails();
    void testAutoHardwareMftPriorityRanksVendorBeforeDx12AndGeneric();
    void testMftActivationShutdownAvoidsDoubleShutdown();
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

void TestEncoderSelection::testAutoH264HardwareChildOrderMatchesDetectedVendors() {
    QVERIFY(autoH264HardwareChildOrder({.nvidia = true}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::NVENC}));
    QVERIFY(autoH264HardwareChildOrder({.intel = true}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::QuickSync}));
    QVERIFY(autoH264HardwareChildOrder({.amd = true}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::AMF}));

    QVERIFY(autoH264HardwareChildOrder({.nvidia = true, .intel = true}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::NVENC, HardwareEncoder::QuickSync}));
    QVERIFY(autoH264HardwareChildOrder({.amd = true, .nvidia = true}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::NVENC, HardwareEncoder::AMF}));
    QVERIFY(autoH264HardwareChildOrder({.amd = true, .intel = true}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::QuickSync, HardwareEncoder::AMF}));
    QVERIFY(autoH264HardwareChildOrder({.amd = true, .nvidia = true, .intel = true}) ==
            (std::vector<HardwareEncoder>{HardwareEncoder::NVENC, HardwareEncoder::QuickSync,
                                          HardwareEncoder::AMF}));

    QVERIFY(autoH264HardwareChildOrder({}).empty());
}

void TestEncoderSelection::testExplicitAmfTakesTheFfmpegChild() {
    // Explicit AMD must stay in the AMD category, and FFmpeg exposes AMF on a host that registers
    // no native AMD MFT, so the explicit route is the FFmpeg AMF child for every codec and every
    // preferInProcessMf value. Auto still puts AV1/HEVC on the in-process route first.
    QVERIFY(requiresExternalFfmpeg(makeConfig(VideoCodec::H264, HardwareEncoder::AMF, true, false)));
    QVERIFY(requiresExternalFfmpeg(makeConfig(VideoCodec::H264, HardwareEncoder::AMF, true, true)));
    QVERIFY(requiresExternalFfmpeg(makeConfig(VideoCodec::H265, HardwareEncoder::AMF, true, true)));
    QVERIFY(requiresExternalFfmpeg(makeConfig(VideoCodec::AV1, HardwareEncoder::AMF, true, true)));

    // The child arm with preferInProcessMf=false takes the same route.
    QVERIFY(requiresExternalFfmpeg(makeConfig(VideoCodec::H265, HardwareEncoder::AMF, true, false)));
    QVERIFY(requiresExternalFfmpeg(makeConfig(VideoCodec::AV1, HardwareEncoder::AMF, true, false)));

    // VP8/VP9 have no in-process MFT and always require the child.
    QVERIFY(requiresExternalFfmpeg(makeConfig(VideoCodec::VP8, HardwareEncoder::AMF, true, true)));
    QVERIFY(requiresExternalFfmpeg(makeConfig(VideoCodec::VP9, HardwareEncoder::AMF, true, true)));

    // The child fallback gate stays closed for explicit AMF: it must not drop into the software
    // child if the vendor child fails.
    QVERIFY(!allowsExternalChildFallback(
        makeConfig(VideoCodec::H264, HardwareEncoder::AMF, true, false)));
    QVERIFY(!allowsExternalChildFallback(
        makeConfig(VideoCodec::H265, HardwareEncoder::AMF, true, true)));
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
    // Explicit AMF is routed to the child by requiresExternalFfmpeg, and QuickSync stays native or
    // fails cleanly; neither may cross to a software child through this gate.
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

void TestEncoderSelection::testAutoHardwareMftPriorityRanksVendorBeforeDx12AndGeneric() {
    QCOMPARE(autoHardwareMftPriority("AMDh264Encoder"), 0);
    QCOMPARE(autoHardwareMftPriority("AMDh265Encoder"), 0);
    QCOMPARE(autoHardwareMftPriority("AMDav1Encoder"), 0);
    QCOMPARE(autoHardwareMftPriority("NVIDIA H.264 Encoder MFT"), 0);
    QCOMPARE(autoHardwareMftPriority("Intel Quick Sync Video H.264 Encoder MFT"), 0);

    QCOMPARE(autoHardwareMftPriority("Microsoft AVC DX12 Encoder"), 1);
    QCOMPARE(autoHardwareMftPriority("Microsoft HEVC DX12 Encoder"), 1);

    QCOMPARE(autoHardwareMftPriority("H264 Encoder MFT"), 2);
    QCOMPARE(autoHardwareMftPriority("HEVCVideoExtensionEncoder"), 2);
    QCOMPARE(autoHardwareMftPriority(""), 2);

    std::vector<std::string> amdHost = {
        "H264 Encoder MFT",
        "AMDh264Encoder",
        "AMDh264Encoder",
        "Microsoft AVC DX12 Encoder",
    };
    std::stable_sort(amdHost.begin(), amdHost.end(), [](const std::string &a, const std::string &b) {
        return autoHardwareMftPriority(a) < autoHardwareMftPriority(b);
    });
    QCOMPARE(amdHost,
             (std::vector<std::string>{"AMDh264Encoder", "AMDh264Encoder",
                                       "Microsoft AVC DX12 Encoder", "H264 Encoder MFT"}));
}

void TestEncoderSelection::testMftActivationShutdownAvoidsDoubleShutdown() {
    // Case A: ShutdownObject completes IMFShutdown internally (AMD/NVIDIA standard CMFTActivate).
    {
        int shutdownObjCount = 0;
        int shutdownDirectCount = 0;
        int waitCount = 0;
        const bool ok = shutdownMftActivation({
            .shutdownObject = [&]() { ++shutdownObjCount; return true; },
            .hasAsyncShutdown = true,
            .queryShutdownStatus = []() { return AsyncShutdownQuery::Completed; },
            .shutdownDirect = [&]() { ++shutdownDirectCount; return true; },
            .waitForShutdownCompletion = [&]() { ++waitCount; },
        });
        QVERIFY(ok);
        QCOMPARE(shutdownObjCount, 1);
        QCOMPARE(shutdownDirectCount, 0);
        QCOMPARE(waitCount, 0);
    }

    // Case B: ShutdownObject initiated async shutdown; wait for completion without calling Shutdown again.
    {
        int shutdownDirectCount = 0;
        int waitCount = 0;
        const bool ok = shutdownMftActivation({
            .shutdownObject = []() { return true; },
            .hasAsyncShutdown = true,
            .queryShutdownStatus = []() { return AsyncShutdownQuery::Initiated; },
            .shutdownDirect = [&]() { ++shutdownDirectCount; return true; },
            .waitForShutdownCompletion = [&]() { ++waitCount; },
        });
        QVERIFY(ok);
        QCOMPARE(shutdownDirectCount, 0);
        QCOMPARE(waitCount, 1);
    }

    // Case C: Custom activation that released reference without calling IMFShutdown::Shutdown.
    {
        int shutdownDirectCount = 0;
        int waitCount = 0;
        const bool ok = shutdownMftActivation({
            .shutdownObject = []() { return true; },
            .hasAsyncShutdown = true,
            .queryShutdownStatus = []() { return AsyncShutdownQuery::NotInitiated; },
            .shutdownDirect = [&]() { ++shutdownDirectCount; return true; },
            .waitForShutdownCompletion = [&]() { ++waitCount; },
        });
        QVERIFY(ok);
        QCOMPARE(shutdownDirectCount, 1);
        QCOMPARE(waitCount, 1);
    }

    // Case D: ShutdownObject fails -> fail closed and skip direct shutdown/wait.
    {
        int queryCount = 0;
        int shutdownDirectCount = 0;
        const bool ok = shutdownMftActivation({
            .shutdownObject = []() { return false; },
            .hasAsyncShutdown = true,
            .queryShutdownStatus = [&]() { ++queryCount; return AsyncShutdownQuery::Completed; },
            .shutdownDirect = [&]() { ++shutdownDirectCount; return true; },
            .waitForShutdownCompletion = []() {},
        });
        QVERIFY(!ok);
        QCOMPARE(queryCount, 0);
        QCOMPARE(shutdownDirectCount, 0);
    }
}

QTEST_MAIN(TestEncoderSelection)

#include "test_encoder_selection.moc"
