#include <QtTest/QtTest>

#include <algorithm>
#include <iterator>
#include <string>
#include <vector>

#include "versus/video/external_ffmpeg_args.h"

// The external-FFmpeg argument vector is the contract between this process and
// ffmpeg.exe. These gates pin the properties of that contract that no compiler
// and no type can hold: the low-latency rate-control flags, adaptive
// quantisation on the NVENC path, the pixel format that decides whether a
// per-frame swscale conversion is inserted, and the VBV depth rule at both ends
// of its bitrate range.

class TestExternalFfmpegArgs : public QObject {
    Q_OBJECT

  private slots:
    void testNvencKeepsLowLatencyRateControlFlags();
    void testNvencEnablesSpatialAq();
    void testSpatialAqStaysOffNonNvencEncoders();
    void testHardwarePixelFormatsMatchTheNv12Input();
    void testSoftwarePixelFormatsStayYuv420p();
    void testAv1HardwareAlphaKeepsNv12();
    void testBufferDepthTracksRequestedBitrateAtBothEnds();
    void testBufferThresholdIsInclusiveAndReadsTheRequestedBitrate();
    void testMaxrateHeadroomIsAThirdOfTheRequestedBitrate();
    void testMaxrateHeadroomPlateausAtTheCap();
    void testMaxrateHeadroomTruncatesAtTheLowEndWithNoFloor();
    void testMaxrateReachesTheArgumentVectorInKbps();
    void testTransportAndRateControlFlagsAreUnchanged();
};

namespace {

using versus::video::VideoCodec;
using versus::video::detail::buildExternalFfmpegArgs;
using versus::video::detail::ExternalFfmpegArgsRequest;
using versus::video::detail::externalFfmpegBufferSizeKbps;
using versus::video::detail::externalFfmpegMaxRateKbps;
using versus::video::detail::kLowBitrateBufsizeThresholdKbps;
using versus::video::detail::kMaxRateHeadroomCapKbps;

// The value token that follows the LAST `name` in argv, or an empty string when
// the option is absent.
//
// The last occurrence is the one that counts: the vector names `-f` and
// `-pix_fmt` once for the rawvideo INPUT and again for the encoder OUTPUT, and
// FFmpeg resolves a repeated scalar option by taking the last value. Reading
// the first occurrence would silently report the input format and make the
// pixel-format gates below vacuous.
QString optionValue(const std::vector<std::string> &args, const char *name) {
    const auto it = std::find(args.rbegin(), args.rend(), name);
    if (it == args.rend()) {
        return QString();
    }
    const auto forward = std::prev(it.base());
    if (std::next(forward) == args.end()) {
        return QString();
    }
    return QString::fromStdString(*std::next(forward));
}

bool hasOption(const std::vector<std::string> &args, const char *name) {
    return std::find(args.begin(), args.end(), name) != args.end();
}

// The numeric value of a "123k"-shaped kbps option, or -1 when absent.
int kbpsOption(const std::vector<std::string> &args, const char *name) {
    const QString value = optionValue(args, name);
    if (value.isEmpty() || !value.endsWith(QLatin1Char('k'))) {
        return -1;
    }
    bool ok = false;
    const int parsed = value.left(value.size() - 1).toInt(&ok);
    return ok ? parsed : -1;
}

VideoCodec codecForEncoder(const std::string &encoderName) {
    if (encoderName.find("vp9") != std::string::npos) {
        return VideoCodec::VP9;
    }
    if (encoderName.find("hevc") != std::string::npos) {
        return VideoCodec::H265;
    }
    if (encoderName.find("av1") != std::string::npos) {
        return VideoCodec::AV1;
    }
    return VideoCodec::H264;
}

// The 1920x1080@60 shape named by the task, with the caller-derived fields a
// real initialize() supplies: already-clamped dimensions, GOP and B-frame
// counts, and the chosen encoder name.
ExternalFfmpegArgsRequest requestFor(const std::string &encoderName,
                                     int bitrateKbps,
                                     int maxBitrateKbps) {
    ExternalFfmpegArgsRequest request;
    request.codec = codecForEncoder(encoderName);
    request.encoderName = encoderName;
    request.width = 1920;
    request.height = 1080;
    request.frameRate = 60;
    request.bitrateKbps = bitrateKbps;
    request.maxBitrateKbps = maxBitrateKbps;
    request.gop = 60;
    request.bFrames = 0;
    request.lowLatency = true;
    request.inputIsNv12 = true;
    request.hardwareEncoder = encoderName.find("_nvenc") != std::string::npos ||
                              encoderName.find("_qsv") != std::string::npos ||
                              encoderName.find("_amf") != std::string::npos;
    return request;
}

}  // namespace

void TestExternalFfmpegArgs::testNvencKeepsLowLatencyRateControlFlags() {
    const std::vector<std::string> nvencEncoders = {"h264_nvenc", "hevc_nvenc", "av1_nvenc"};

    for (const std::string &encoderName : nvencEncoders) {
        const std::vector<std::string> args =
            buildExternalFfmpegArgs(requestFor(encoderName, 12000, 18000));

        QCOMPARE(optionValue(args, "-c:v"), QString::fromStdString(encoderName));
        QCOMPARE(optionValue(args, "-tune"), QStringLiteral("ll"));
        QCOMPARE(optionValue(args, "-zerolatency"), QStringLiteral("1"));
        QCOMPARE(optionValue(args, "-rc-lookahead"), QStringLiteral("0"));
        QCOMPARE(optionValue(args, "-bf"), QStringLiteral("0"));
        QCOMPARE(optionValue(args, "-preset"), QStringLiteral("p4"));
        QCOMPARE(optionValue(args, "-rc"), QStringLiteral("cbr"));
    }
}

void TestExternalFfmpegArgs::testNvencEnablesSpatialAq() {
    const std::vector<std::string> nvencEncoders = {"h264_nvenc", "hevc_nvenc", "av1_nvenc"};

    for (const std::string &encoderName : nvencEncoders) {
        const std::vector<std::string> args =
            buildExternalFfmpegArgs(requestFor(encoderName, 12000, 18000));

        // NVENC defaults adaptive quantisation off. It costs no frame delay, so
        // it must not be traded away against the low-latency flags above.
        QVERIFY2(hasOption(args, "-spatial-aq"), qPrintable(QString::fromStdString(encoderName)));
        QCOMPARE(optionValue(args, "-spatial-aq"), QStringLiteral("1"));
    }
}

void TestExternalFfmpegArgs::testSpatialAqStaysOffNonNvencEncoders() {
    // Software encoders, plus the other hardware vendors, must not receive an
    // NVENC-only option.
    const std::vector<std::string> otherEncoders = {
        "libx264", "libx265", "libaom-av1", "libvpx-vp9", "h264_qsv", "h264_amf"};

    for (const std::string &encoderName : otherEncoders) {
        const std::vector<std::string> args =
            buildExternalFfmpegArgs(requestFor(encoderName, 12000, 18000));

        QVERIFY2(!hasOption(args, "-spatial-aq"), qPrintable(QString::fromStdString(encoderName)));
    }
}

void TestExternalFfmpegArgs::testHardwarePixelFormatsMatchTheNv12Input() {
    // The rawvideo input side is nv12 for all of these, so an OUTPUT pixel
    // format of nv12 is what keeps FFmpeg from inserting a per-frame swscale
    // conversion. Each of these encoders advertises nv12 in its supported
    // pixel formats (checked against the bundled build).
    const std::vector<std::string> hardwareEncoders = {
        "h264_nvenc", "hevc_nvenc", "av1_nvenc", "av1_qsv", "av1_amf"};

    for (const std::string &encoderName : hardwareEncoders) {
        // The input side already names nv12, so the assertion is only
        // meaningful against the last -pix_fmt (see optionValue).
        const std::vector<std::string> args =
            buildExternalFfmpegArgs(requestFor(encoderName, 12000, 18000));

        QCOMPARE(optionValue(args, "-pix_fmt"), QStringLiteral("nv12"));
    }
}

void TestExternalFfmpegArgs::testSoftwarePixelFormatsStayYuv420p() {
    // libaom-av1 and libvpx-vp9 have no nv12 in their supported pixel formats,
    // so they keep the conversion they need.
    const std::vector<std::string> yuv420pEncoders = {"libaom-av1", "libvpx-vp9"};
    for (const std::string &encoderName : yuv420pEncoders) {
        const std::vector<std::string> args =
            buildExternalFfmpegArgs(requestFor(encoderName, 12000, 18000));
        QCOMPARE(optionValue(args, "-pix_fmt"), QStringLiteral("yuv420p"));
    }

    // Software AV1 alpha keeps its alpha plane rather than the hardware nv12.
    ExternalFfmpegArgsRequest alphaAv1 = requestFor("libaom-av1", 12000, 18000);
    alphaAv1.enableAlpha = true;
    alphaAv1.inputIsNv12 = false;
    QCOMPARE(optionValue(buildExternalFfmpegArgs(alphaAv1), "-pix_fmt"), QStringLiteral("yuva420p"));

    // libvpx-vp9 as the VP9 alpha track: gray input, yuv420p output.
    ExternalFfmpegArgsRequest alphaVp9 = requestFor("libvpx-vp9", 3000, 3000);
    alphaVp9.enableAlpha = true;
    alphaVp9.inputIsNv12 = false;
    alphaVp9.inputIsGray = true;
    alphaVp9.requireEveryFrameKeyframe = true;
    const std::vector<std::string> alphaVp9Args = buildExternalFfmpegArgs(alphaVp9);
    QCOMPARE(optionValue(alphaVp9Args, "-pix_fmt"), QStringLiteral("yuv420p"));
}

void TestExternalFfmpegArgs::testAv1HardwareAlphaKeepsNv12() {
    // AV1 hardware cannot carry alpha, so the workflow falls back to the
    // ordinary nv12 output instead of yuva420p.
    ExternalFfmpegArgsRequest request = requestFor("av1_nvenc", 12000, 18000);
    request.enableAlpha = true;

    QCOMPARE(optionValue(buildExternalFfmpegArgs(request), "-pix_fmt"), QStringLiteral("nv12"));
}

void TestExternalFfmpegArgs::testBufferDepthTracksRequestedBitrateAtBothEnds() {
    const int highBitrate = 12000;
    const int highMaxRate = externalFfmpegMaxRateKbps(highBitrate);
    const std::vector<std::string> high =
        buildExternalFfmpegArgs(requestFor("av1_nvenc", highBitrate, highMaxRate));
    // Roughly one second of video at the target, not the historical two.
    QCOMPARE(kbpsOption(high, "-bufsize"), 1 * highBitrate);
    QCOMPARE(kbpsOption(high, "-bufsize"), externalFfmpegBufferSizeKbps(highBitrate));
    // The ceiling is not the buffer's input, so it keeps its own value.
    QCOMPARE(kbpsOption(high, "-maxrate"), highMaxRate);

    // The app's own ceiling derivation is externalFfmpegMaxRateKbps, so the
    // printed command line and this gate share one maxrate input even though
    // the buffer does not read it.
    const int lowBitrate = 3000;
    const int lowMaxRate = externalFfmpegMaxRateKbps(lowBitrate);
    const std::vector<std::string> low =
        buildExternalFfmpegArgs(requestFor("av1_nvenc", lowBitrate, lowMaxRate));
    // The top of the poor-connection band takes 1.5x the requested bitrate.
    QCOMPARE(kbpsOption(low, "-bufsize"), (lowBitrate * 3) / 2);
    QCOMPARE(kbpsOption(low, "-bufsize"), externalFfmpegBufferSizeKbps(lowBitrate));

    // One kbps above the band, the argv carries one second of video again.
    const std::vector<std::string> justAbove =
        buildExternalFfmpegArgs(requestFor("av1_nvenc", lowBitrate + 1, lowMaxRate));
    QCOMPARE(kbpsOption(justAbove, "-bufsize"), lowBitrate + 1);

    // The same rule reaches the software encoder path, which shares the
    // rate-control head of the argument vector.
    const std::vector<std::string> software =
        buildExternalFfmpegArgs(requestFor("libvpx-vp9", 12000, 12000));
    QCOMPARE(kbpsOption(software, "-bufsize"), externalFfmpegBufferSizeKbps(12000));
}

void TestExternalFfmpegArgs::testBufferThresholdIsInclusiveAndReadsTheRequestedBitrate() {
    // The requirement fixes the boundary in kbps: at or below 3000 kbps is the
    // poor-connection band. The literal below is the point of this gate -
    // asserting only against the named constant would have passed just as
    // happily with the constant an order of magnitude too low.
    QCOMPARE(kLowBitrateBufsizeThresholdKbps, 3000);
    // The threshold itself takes the deeper buffer; one kbps above it does not.
    QCOMPARE(externalFfmpegBufferSizeKbps(3000), 4500);
    QCOMPARE(externalFfmpegBufferSizeKbps(3001), 3001);
    // Written against the named constant as well, so tuning it moves this gate
    // with it.
    QCOMPARE(externalFfmpegBufferSizeKbps(kLowBitrateBufsizeThresholdKbps), 4500);
    QCOMPARE(externalFfmpegBufferSizeKbps(kLowBitrateBufsizeThresholdKbps + 1), 3001);

    // The buffer follows the requested bitrate and nothing else: the ceiling is
    // not an input to it, so it can neither deepen nor flatten the buffer.
    QCOMPARE(externalFfmpegBufferSizeKbps(12000), 12000);
    QCOMPARE(externalFfmpegBufferSizeKbps(2000), 3000);
}

void TestExternalFfmpegArgs::testMaxrateHeadroomIsAThirdOfTheRequestedBitrate() {
    // The three points the requirement names. The headroom is a third of the
    // requested bitrate, so at 3k/6k/12k the ceiling is exactly 4/3 of the
    // target. These calls go through the library, not a header constexpr, so a
    // stale library cannot make them agree with a stale header.
    QCOMPARE(externalFfmpegMaxRateKbps(3000), 4000);
    QCOMPARE(externalFfmpegMaxRateKbps(6000), 8000);
    QCOMPARE(externalFfmpegMaxRateKbps(12000), 16000);

    // The ceiling deliberately is not the old one. The deleted
    // `(bitrate * 3) / 2` term gave 4500/9000/18000 here, and it is strictly
    // larger than `bitrate + bitrate / 3` at every positive bitrate, so
    // re-adding it wins outright instead of combining with the new rule.
    QVERIFY(externalFfmpegMaxRateKbps(3000) != 4500);
    QVERIFY(externalFfmpegMaxRateKbps(6000) != 9000);
    QVERIFY(externalFfmpegMaxRateKbps(12000) != 18000);
}

void TestExternalFfmpegArgs::testMaxrateHeadroomPlateausAtTheCap() {
    // Above the proportional band the headroom plateaus at the named cap
    // instead of tracking the target. The plateau starts at 12000 kbps, where
    // bitrate / 3 first reaches the cap.
    QCOMPARE(kMaxRateHeadroomCapKbps, 4000);
    QCOMPARE(externalFfmpegMaxRateKbps(12000), 16000);
    QCOMPARE(externalFfmpegMaxRateKbps(12000 + 1), 16001);
    QCOMPARE(externalFfmpegMaxRateKbps(20000), 24000);
    // The top of the custom range keeps a constant, not proportional, burst.
    QCOMPARE(externalFfmpegMaxRateKbps(50000), 54000);
}

void TestExternalFfmpegArgs::testMaxrateHeadroomTruncatesAtTheLowEndWithNoFloor() {
    // Truncating integer arithmetic: 250 / 3 is 83, so the ceiling is 333 and
    // not a rounded 334. 250 is the encoder's own floor on the requested
    // bitrate, so this is the bottom of the range as the app actually reaches
    // it.
    QCOMPARE(externalFfmpegMaxRateKbps(250), 333);
    QCOMPARE(externalFfmpegMaxRateKbps(3001), 4001);
    QCOMPARE(externalFfmpegMaxRateKbps(2999), 3998);
    // No floor on the headroom: the bottom of the range keeps tightening, and
    // below 3 kbps there is no burst left to add.
    QCOMPARE(externalFfmpegMaxRateKbps(3), 4);
    QCOMPARE(externalFfmpegMaxRateKbps(1), 1);
}

void TestExternalFfmpegArgs::testMaxrateReachesTheArgumentVectorInKbps() {
    // 12000 kbps must print 16000k in the vector, never the old 18000k: this
    // is the argument-level half of the old-rule distinction.
    const std::vector<std::string> twelveK =
        buildExternalFfmpegArgs(requestFor("h264_nvenc", 12000, externalFfmpegMaxRateKbps(12000)));
    QCOMPARE(kbpsOption(twelveK, "-maxrate"), 16000);
    QCOMPARE(optionValue(twelveK, "-maxrate"), QStringLiteral("16000k"));
    QVERIFY(kbpsOption(twelveK, "-maxrate") != 18000);

    // The argument vector carries the ceiling at every point of the range. The
    // request is built the way initializeExternalFfmpegNvenc builds it: the
    // ceiling derived from the requested bitrate.
    struct Point {
        int bitrate;
        int ceiling;
    };
    const Point points[] = {{250, 333}, {3000, 4000}, {6000, 8000}, {12000, 16000}, {20000, 24000}};
    for (const Point &point : points) {
        const int ceiling = externalFfmpegMaxRateKbps(point.bitrate);
        QCOMPARE(ceiling, point.ceiling);

        const std::vector<std::string> args =
            buildExternalFfmpegArgs(requestFor("h264_nvenc", point.bitrate, ceiling));
        QCOMPARE(kbpsOption(args, "-maxrate"), point.ceiling);
        QCOMPARE(optionValue(args, "-maxrate"),
                 QString::fromStdString(std::to_string(point.ceiling) + "k"));
        // The ceiling is still not an input to the buffer, so the buffer rule
        // this work must not disturb is unchanged at every point.
        QCOMPARE(kbpsOption(args, "-bufsize"), externalFfmpegBufferSizeKbps(point.bitrate));
    }
}

void TestExternalFfmpegArgs::testTransportAndRateControlFlagsAreUnchanged() {
    const std::vector<std::string> args =
        buildExternalFfmpegArgs(requestFor("h264_nvenc", 300, externalFfmpegMaxRateKbps(300)));

    // The ceiling follows the new proportional rule, and at 300 kbps that is
    // 300 + 100 - a long way below the old max(300 + 4000, 450) = 4300.
    QCOMPARE(kbpsOption(args, "-maxrate"), 400);
    QCOMPARE(optionValue(args, "-maxrate"), QStringLiteral("400k"));
    QCOMPARE(kbpsOption(args, "-b:v"), 300);
    // h264_nvenc keeps its forced-IDR, AUD and H.264 output flags.
    QCOMPARE(optionValue(args, "-forced-idr"), QStringLiteral("1"));
    QCOMPARE(optionValue(args, "-aud"), QStringLiteral("1"));
    QCOMPARE(optionValue(args, "-f"), QStringLiteral("h264"));
    QVERIFY(hasOption(args, "h264_metadata=aud=insert,dump_extra=freq=keyframe"));
}

QTEST_MAIN(TestExternalFfmpegArgs)

#include "test_external_ffmpeg_args.moc"
