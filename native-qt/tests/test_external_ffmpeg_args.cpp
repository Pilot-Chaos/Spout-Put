#include <cstdio>
#include <QtTest/QtTest>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <string>
#include <vector>

#include "versus/video/external_ffmpeg_args.h"

// The external-FFmpeg argument vector is the contract between this process and
// ffmpeg.exe. These gates pin the properties of that contract that no compiler
// and no type can hold: the low-latency rate-control flags, adaptive
// quantisation on the NVENC path, the pixel format that decides whether a
// per-frame swscale conversion is inserted, and the rate-control ceiling and
// VBV depth.
//
// The two rate-control values are the pre-5d4a777 ones, restored. A
// proportional ceiling and a narrower buffer were tried over a long-haul,
// high-latency path (Canada to New Zealand) and backed out pending
// investigation; read
// .superpowers/sdd/sbs-alpha-packing-plan-2026-10-08/rate-control-revert-report.md
// before re-tuning either number.

class TestExternalFfmpegArgs : public QObject {
    Q_OBJECT

  private slots:
    void testNvencKeepsLowLatencyRateControlFlags();
    void testNvencDelayIsOmittedWhenBFramesAreRequested();
    void testNvencEnablesSpatialAq();
    void testSpatialAqStaysOffNonNvencEncoders();
    void testHardwarePixelFormatsMatchTheNv12Input();
    void testSoftwarePixelFormatsStayYuv420p();
    void testAv1HardwareAlphaKeepsNv12();
    void testBufsizeIsTwiceMaxrateAtALowAndAHighBitrate();
    void testTheNarrowBufsizeRuleIsGone();
    void testMaxrateUsesThePlus4000TermBelowTheCrossover();
    void testMaxrateUsesTheOnePointFiveTermAboveTheCrossover();
    void testMaxrateReachesTheArgumentVectorInKbps();
    void testMaxrateAgreesWithTheNativeCallerFormula();
    void testRateControlCurveAcrossTheRange();
    void testTransportAndRateControlFlagsAreUnchanged();
    void testIvfPacketLengthCannotWrapAt32Bits();
    void testAmfEncodersEmitCodecSpecificLowLatencyAndHeaderFlags();
};

namespace {

using versus::video::VideoCodec;
using versus::video::detail::buildExternalFfmpegArgs;
using versus::video::detail::ExternalFfmpegArgsRequest;
using versus::video::detail::externalFfmpegBufferSizeKbps;
using versus::video::detail::externalFfmpegMaxRateKbps;
using versus::video::detail::externalIvfPacketBytes;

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

// The native Media Foundation ceiling is configured from
// EncoderConfig::maxBitrate, and the three callers set that field to exactly
// this expression:
//   native-qt/src/ui/main_window.cpp:2585
//     config.maxBitrate = std::max(config.bitrate + 4000, (config.bitrate * 3) / 2);
//   native-qt/src/app/versus_app.cpp:3796
//     nextConfig.maxBitrate = std::max(nextConfig.maxBitrate,
//                                     std::max(clamped + 4000, (clamped * 3) / 2));
//   native-qt/src/main.cpp:750
//     encoderOverride.maxBitrate = std::max(bitrateKbps + 4000, (bitrateKbps * 3) / 2);
// Written out here independently of the library so the two derivations can be
// compared rather than assumed equal.
int nativeCallerMaxBitrateKbps(int bitrateKbps) {
    return std::max(bitrateKbps + 4000, (bitrateKbps * 3) / 2);
}

// The backed-out buffer rule, kept as an expression so the gates below can
// assert its values are NOT produced any more: 1.5x the requested bitrate at or
// below 3000 kbps, 1x above it.
int backedOutBufsizeKbps(int requestedBitrateKbps) {
    return requestedBitrateKbps <= 3000 ? (requestedBitrateKbps * 3) / 2 : requestedBitrateKbps;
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
        // `-delay` defaults to INT_MAX on every NVENC encoder, which lets the
        // driver hold output frames. Measured 2026-10-11 with these arguments
        // at 3840x1080/60: without `-delay 0` the packet for a frame arrives
        // two frame intervals after it was written, for h264_nvenc and
        // av1_nvenc alike; with it, immediately. Every NVENC codec gets it.
        QCOMPARE(optionValue(args, "-delay"), QStringLiteral("0"));
    }
}

void TestExternalFfmpegArgs::testNvencDelayIsOmittedWhenBFramesAreRequested() {
    // The flag is a low-latency trade: with B-frames requested the encoder
    // reorders by design, so `-delay 0` would contradict the request.
    ExternalFfmpegArgsRequest request = requestFor("h264_nvenc", 12000, 18000);
    request.bFrames = 3;
    const std::vector<std::string> args = buildExternalFfmpegArgs(request);
    QVERIFY2(!hasOption(args, "-delay"), "B-frame reordering must not be paired with -delay 0");
}

void TestExternalFfmpegArgs::testNvencEnablesSpatialAq() {
    const std::vector<std::string> nvencEncoders = {"h264_nvenc", "hevc_nvenc", "av1_nvenc"};

    for (const std::string &encoderName : nvencEncoders) {
        const std::vector<std::string> args =
            buildExternalFfmpegArgs(requestFor(encoderName, 12000, 18000));

        // NVENC defaults adaptive quantisation off. It costs no frame delay, so
        // it must not be traded away against the low-latency flags above. This
        // is one of the two changes the rate-control revert must NOT touch, so
        // these assertions are deliberately unchanged by it.
        QVERIFY2(hasOption(args, "-spatial-aq"), qPrintable(QString::fromStdString(encoderName)));
        QCOMPARE(optionValue(args, "-spatial-aq"), QStringLiteral("1"));
    }
}

void TestExternalFfmpegArgs::testSpatialAqStaysOffNonNvencEncoders() {
    // Software encoders, plus the other hardware vendors, must not receive an
    // NVENC-only option.
    const std::vector<std::string> otherEncoders = {
        "libopenh264", "libkvazaar", "libaom-av1", "libvpx-vp9", "h264_qsv", "h264_amf"};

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
    // pixel formats (checked against the bundled build). This is the second of
    // the two changes the rate-control revert must NOT touch, so these
    // assertions are deliberately unchanged by it.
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
    // Every software encoder the app names has no nv12 in its supported pixel
    // formats, so each keeps the conversion it needs. The bundled FFmpeg
    // advertises `libopenh264` and `libkvazaar` and does NOT carry libx264 or
    // libx265 (`native-qt/third_party/ffmpeg/README.md:32`), which is why the
    // software slots name those two.
    const std::vector<std::string> yuv420pEncoders = {
        "libaom-av1", "libvpx-vp9", "libopenh264", "libkvazaar"};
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

void TestExternalFfmpegArgs::testBufsizeIsTwiceMaxrateAtALowAndAHighBitrate() {
    // Restored: bufsize = 2 * maxrate. The helper now takes the CEILING, not
    // the requested bitrate, which is what the pre-5d4a777 code did when it
    // derived the buffer from the caller-supplied maxBitrate
    // (`bufferSize = std::max(maxBitrate, bitrate) * 2`). These calls go through
    // the library, so a stale versus-lib cannot make them agree with a stale
    // header.
    struct Point {
        int bitrate;
        int maxrate;
        int bufsize;
    };
    const Point points[] = {
        {3000, 7000, 14000},   // max(3000 + 4000, 4500) = 7000;    2 * 7000 = 14000
        {12000, 18000, 36000}, // max(12000 + 4000, 18000) = 18000; 2 * 18000 = 36000
    };

    for (const Point &point : points) {
        const int maxrate = externalFfmpegMaxRateKbps(point.bitrate);
        QCOMPARE(maxrate, point.maxrate);
        QCOMPARE(externalFfmpegBufferSizeKbps(maxrate), point.bufsize);
        QCOMPARE(externalFfmpegBufferSizeKbps(maxrate), 2 * maxrate);

        const std::vector<std::string> args =
            buildExternalFfmpegArgs(requestFor("av1_nvenc", point.bitrate, maxrate));
        QCOMPARE(kbpsOption(args, "-maxrate"), point.maxrate);
        QCOMPARE(kbpsOption(args, "-bufsize"), point.bufsize);
        QCOMPARE(optionValue(args, "-bufsize"),
                 QString::fromStdString(std::to_string(point.bufsize) + "k"));
    }

    // The same rule reaches the software encoder path, which shares the
    // rate-control head of the argument vector. VP9 keeps maxrate == bitrate,
    // so its buffer is 2x the requested bitrate, as it was before 5d4a777.
    const std::vector<std::string> software =
        buildExternalFfmpegArgs(requestFor("libvpx-vp9", 12000, 12000));
    QCOMPARE(kbpsOption(software, "-bufsize"), externalFfmpegBufferSizeKbps(12000));
    QCOMPARE(kbpsOption(software, "-bufsize"), 24000);
}

void TestExternalFfmpegArgs::testTheNarrowBufsizeRuleIsGone() {
    // The backed-out rule gave 1.5x the requested bitrate at or below
    // 3000 kbps and 1x above it: 4500k at 3000 kbps and 12000k at 12000 kbps.
    // Neither is produced now, at either end, which is the point of the revert.
    struct Point {
        int bitrate;
        int maxrate;
        int bufsize;
    };
    const Point points[] = {
        {3000, 7000, 14000},
        {12000, 18000, 36000},
    };

    for (const Point &point : points) {
        const int maxrate = externalFfmpegMaxRateKbps(point.bitrate);
        const std::vector<std::string> args =
            buildExternalFfmpegArgs(requestFor("av1_nvenc", point.bitrate, maxrate));

        QCOMPARE(kbpsOption(args, "-bufsize"), point.bufsize);
        QVERIFY2(kbpsOption(args, "-bufsize") != backedOutBufsizeKbps(point.bitrate),
                 qPrintable(QStringLiteral("bitrate=%1 bufsize=%2")
                                .arg(point.bitrate)
                                .arg(kbpsOption(args, "-bufsize"))));
        // The requested bitrate is not the buffer's input any more: 3000 kbps
        // as a ceiling would be 6000k, and the backed-out 4500k is unreachable
        // through the helper as well as through the argv.
        QVERIFY(externalFfmpegBufferSizeKbps(point.bitrate) != backedOutBufsizeKbps(point.bitrate));
    }
}

void TestExternalFfmpegArgs::testMaxrateUsesThePlus4000TermBelowTheCrossover() {
    // Restored: maxrate = max(bitrate + 4000, (bitrate * 3) / 2). The two terms
    // meet at exactly 8000 kbps, where both yield 12000. Below that the `+4000`
    // term governs, so the ceiling is bitrate + 4000.
    QCOMPARE(externalFfmpegMaxRateKbps(250), 4250);
    QCOMPARE(externalFfmpegMaxRateKbps(3000), 7000);
    QCOMPARE(externalFfmpegMaxRateKbps(6000), 10000);
    QCOMPARE(externalFfmpegMaxRateKbps(7999), 11999);

    // The crossover itself is an exact tie, and the truncating 1.5x term is a
    // single kbps short one kbps below it.
    QCOMPARE(8000 + 4000, (8000 * 3) / 2);
    QCOMPARE(externalFfmpegMaxRateKbps(8000), 12000);
    QCOMPARE((7999 * 3) / 2, 11998);

    // The backed-out proportional rule (bitrate + min(bitrate / 3, 4000)) gave
    // 333 at 250 kbps and 8000 at 6000 kbps, which is not what is produced.
    QCOMPARE(250 + 250 / 3, 333);
    QVERIFY(externalFfmpegMaxRateKbps(250) != 250 + 250 / 3);
    QVERIFY(externalFfmpegMaxRateKbps(6000) != 6000 + 6000 / 3);
}

void TestExternalFfmpegArgs::testMaxrateUsesTheOnePointFiveTermAboveTheCrossover() {
    // Above 8000 kbps the `(bitrate * 3) / 2` term governs. 12000 kbps yields
    // 18000k, never the 16000k the backed-out proportional rule produced.
    QCOMPARE(externalFfmpegMaxRateKbps(8002), 12003);
    QCOMPARE(externalFfmpegMaxRateKbps(12000), 18000);
    QCOMPARE(externalFfmpegMaxRateKbps(20000), 30000);
    QCOMPARE(externalFfmpegMaxRateKbps(50000), 75000);

    QVERIFY(externalFfmpegMaxRateKbps(12000) != 16000);
    QVERIFY(externalFfmpegMaxRateKbps(20000) != 24000);
    QVERIFY(externalFfmpegMaxRateKbps(50000) != 54000);
    // The +4000 term is not the one governing up here.
    QVERIFY(externalFfmpegMaxRateKbps(8002) > 8002 + 4000);
}

void TestExternalFfmpegArgs::testMaxrateReachesTheArgumentVectorInKbps() {
    // 12000 kbps must print 18000k, the restored value, never the backed-out
    // rule's 16000k: this is the argument-level half of the revert.
    const std::vector<std::string> twelveK =
        buildExternalFfmpegArgs(requestFor("h264_nvenc", 12000, externalFfmpegMaxRateKbps(12000)));
    QCOMPARE(kbpsOption(twelveK, "-maxrate"), 18000);
    QCOMPARE(optionValue(twelveK, "-maxrate"), QStringLiteral("18000k"));
    QVERIFY(kbpsOption(twelveK, "-maxrate") != 16000);

    // The argument vector carries the ceiling, and twice it, at every point of
    // the range. The request is built the way initializeExternalFfmpegNvenc
    // builds it: the ceiling derived from the requested bitrate.
    struct Point {
        int bitrate;
        int ceiling;
    };
    const Point points[] = {{250, 4250}, {3000, 7000}, {6000, 10000}, {12000, 18000}, {20000, 30000}};
    for (const Point &point : points) {
        const int ceiling = externalFfmpegMaxRateKbps(point.bitrate);
        QCOMPARE(ceiling, point.ceiling);

        const std::vector<std::string> args =
            buildExternalFfmpegArgs(requestFor("h264_nvenc", point.bitrate, ceiling));
        QCOMPARE(kbpsOption(args, "-maxrate"), point.ceiling);
        QCOMPARE(optionValue(args, "-maxrate"),
                 QString::fromStdString(std::to_string(point.ceiling) + "k"));
        // The buffer is twice that same ceiling again.
        QCOMPARE(kbpsOption(args, "-bufsize"), 2 * point.ceiling);
        QCOMPARE(kbpsOption(args, "-bufsize"), externalFfmpegBufferSizeKbps(point.ceiling));
    }
}

void TestExternalFfmpegArgs::testMaxrateAgreesWithTheNativeCallerFormula() {
    // The external-FFmpeg ceiling and the native Media Foundation ceiling (which
    // reads EncoderConfig::maxBitrate, set by the three callers) have to agree
    // exactly, or the two transports describe two different streams. 250 is the
    // encoder's own floor on the requested bitrate and the bottom of the
    // comparable range; below it the callers derive from an unclamped value
    // while this path clamps first, so the range below 250 is deliberately not
    // asserted here.
    const int bitrates[] = {250, 300, 3000, 3001, 6000, 7999, 8000, 8002, 12000, 20000, 50000};

    for (const int bitrate : bitrates) {
        const int nativeCeiling = nativeCallerMaxBitrateKbps(bitrate);
        QCOMPARE(externalFfmpegMaxRateKbps(bitrate), nativeCeiling);

        // The agreement is not only between two functions: the agreed number is
        // what actually reaches ffmpeg.exe.
        const std::vector<std::string> args =
            buildExternalFfmpegArgs(requestFor("h264_nvenc", bitrate, nativeCeiling));
        const int argvMaxrate = kbpsOption(args, "-maxrate");
        QCOMPARE(argvMaxrate, nativeCeiling);
        std::printf("AGREE bitrate=%5d ffmpeg_helper=%5d native_caller=%5d argv_maxrate=%5d\n",
                    bitrate, externalFfmpegMaxRateKbps(bitrate), nativeCeiling, argvMaxrate);
    }
    std::fflush(stdout);
}

void TestExternalFfmpegArgs::testRateControlCurveAcrossTheRange() {
    // The five points the revert report prints, both asserted and printed from
    // the built library, so the table in the report cannot drift from the code
    // and can be reproduced with `ctest -R ExternalFfmpegArgsTest -V`.
    struct Point {
        int bitrate;
        int maxrate;
        int bufsize;
    };
    const Point points[] = {
        {250, 4250, 8500},
        {3000, 7000, 14000},
        {6000, 10000, 20000},
        {12000, 18000, 36000},
        {20000, 30000, 60000},
    };

    for (const Point &point : points) {
        const int ceiling = externalFfmpegMaxRateKbps(point.bitrate);
        QCOMPARE(ceiling, point.maxrate);
        QCOMPARE(externalFfmpegBufferSizeKbps(ceiling), point.bufsize);

        const std::vector<std::string> args =
            buildExternalFfmpegArgs(requestFor("h264_nvenc", point.bitrate, ceiling));
        const int argvMaxrate = kbpsOption(args, "-maxrate");
        const int argvBufsize = kbpsOption(args, "-bufsize");
        QCOMPARE(argvMaxrate, point.maxrate);
        QCOMPARE(argvBufsize, point.bufsize);
        std::printf("CURVE bitrate=%5d maxrate=%5d bufsize=%5d\n", point.bitrate, argvMaxrate, argvBufsize);
    }
    std::fflush(stdout);
}

void TestExternalFfmpegArgs::testTransportAndRateControlFlagsAreUnchanged() {
    const std::vector<std::string> args =
        buildExternalFfmpegArgs(requestFor("h264_nvenc", 300, externalFfmpegMaxRateKbps(300)));

    // The restored ceiling at 300 kbps is max(300 + 4000, 450) = 4300, twice
    // which is 8600. The backed-out pair had 400 for maxrate and 450 for the
    // narrow buffer rule.
    QCOMPARE(kbpsOption(args, "-maxrate"), 4300);
    QCOMPARE(optionValue(args, "-maxrate"), QStringLiteral("4300k"));
    QCOMPARE(kbpsOption(args, "-b:v"), 300);
    QCOMPARE(kbpsOption(args, "-bufsize"), 8600);
    QVERIFY(kbpsOption(args, "-maxrate") != 400);
    QVERIFY(kbpsOption(args, "-bufsize") != 450);
    // h264_nvenc keeps its forced-IDR, AUD and H.264 output flags.
    QCOMPARE(optionValue(args, "-forced-idr"), QStringLiteral("1"));
    QCOMPARE(optionValue(args, "-aud"), QStringLiteral("1"));
    QCOMPARE(optionValue(args, "-f"), QStringLiteral("h264"));
    QVERIFY(hasOption(args, "h264_metadata=aud=insert,dump_extra=freq=keyframe"));
}

// An IVF frame packet is a 12-byte frame header plus the payload. A corrupt or
// truncated external ffmpeg stream can declare any 32-bit length, so the total
// must be computed in size_t: `12 + frameSize` in unsigned int wraps mod 2^32
// for frameSize >= 0xFFFFFFF4 and turns the reader's bounds check into "fits".
void TestExternalFfmpegArgs::testIvfPacketLengthCannotWrapAt32Bits() {
    QCOMPARE(externalIvfPacketBytes(0u), std::size_t(12));
    QCOMPARE(externalIvfPacketBytes(1000u), std::size_t(1012));

    // The wrap cases: the total must stay above the 32-bit range, so it can
    // never fall inside a real buffer and pass the reader's size check.
    for (const std::uint32_t wrapped :
         {0xFFFFFFF4u, 0xFFFFFFF5u, 0xFFFFFFFEu, 0xFFFFFFFFu}) {
        const std::size_t total = externalIvfPacketBytes(wrapped);
        QVERIFY2(total > std::size_t(0xFFFFFFFFu),
                 "a wrapped length must exceed the 32-bit range, not collapse into it");
        QVERIFY2(total > std::size_t(12),
                 "a wrapped length must never pass the reader's buffer-size check");
    }
}

void TestExternalFfmpegArgs::testAmfEncodersEmitCodecSpecificLowLatencyAndHeaderFlags() {
    for (const std::string &encoderName : {"h264_amf", "hevc_amf", "av1_amf"}) {
        const std::vector<std::string> args =
            buildExternalFfmpegArgs(requestFor(encoderName, 12000, 18000));
        QCOMPARE(optionValue(args, "-usage"), QStringLiteral("lowlatency"));
        QCOMPARE(optionValue(args, "-quality"), QStringLiteral("balanced"));
        QCOMPARE(optionValue(args, "-rc"), QStringLiteral("cbr"));
        QCOMPARE(optionValue(args, "-enforce_hrd"), QStringLiteral("1"));
        QCOMPARE(optionValue(args, "-async_depth"), QStringLiteral("1"));
    }

    const std::vector<std::string> av1Args =
        buildExternalFfmpegArgs(requestFor("av1_amf", 12000, 18000));
    QCOMPARE(optionValue(av1Args, "-bf"), QStringLiteral("0"));
    QCOMPARE(optionValue(av1Args, "-forced_idr"), QStringLiteral("1"));
    QCOMPARE(optionValue(av1Args, "-header_insertion_mode"), QStringLiteral("frame"));
    QVERIFY(!hasOption(av1Args, "-aud"));
    QVERIFY(!hasOption(av1Args, "-header_spacing"));
    QCOMPARE(optionValue(av1Args, "-f"), QStringLiteral("ivf"));

    const std::vector<std::string> hevcArgs =
        buildExternalFfmpegArgs(requestFor("hevc_amf", 12000, 18000));
    QCOMPARE(optionValue(hevcArgs, "-forced_idr"), QStringLiteral("1"));
    QCOMPARE(optionValue(hevcArgs, "-aud"), QStringLiteral("1"));
    QCOMPARE(optionValue(hevcArgs, "-header_insertion_mode"), QStringLiteral("idr"));
    QVERIFY(!hasOption(hevcArgs, "-bf"));

    const std::vector<std::string> h264Args =
        buildExternalFfmpegArgs(requestFor("h264_amf", 12000, 18000));
    QCOMPARE(optionValue(h264Args, "-bf"), QStringLiteral("0"));
    QCOMPARE(optionValue(h264Args, "-forced_idr"), QStringLiteral("1"));
    QCOMPARE(optionValue(h264Args, "-aud"), QStringLiteral("1"));
    QCOMPARE(optionValue(h264Args, "-header_spacing"), QStringLiteral("1"));
    QVERIFY(!hasOption(h264Args, "-header_insertion_mode"));
}

QTEST_MAIN(TestExternalFfmpegArgs)

#include "test_external_ffmpeg_args.moc"
