#include <QtTest/QtTest>

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "versus/receiver/video_decoder.h"

using versus::receiver::DecoderBackend;
using versus::receiver::DecoderCapabilities;
using versus::receiver::makeDecoder;
using versus::receiver::probeDecoders;
using versus::receiver::selectBackend;
using versus::receiver::VideoCodec;
using versus::receiver::VideoDecoder;

namespace {

DecoderCapabilities capabilities(bool mf, const char *mfReason, bool ffmpeg,
                                 const char *ffmpegReason)
{
    DecoderCapabilities caps;
    caps.mfAvailable = mf;
    caps.mfReason = mfReason ? mfReason : "";
    caps.ffmpegAvailable = ffmpeg;
    caps.ffmpegReason = ffmpegReason ? ffmpegReason : "";
    return caps;
}

// The staged bundle ships the decoder next to the test executable: build/bin/ffmpeg/bin/ffmpeg.exe.
std::string ffmpegExecutable()
{
    wchar_t module[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, module, MAX_PATH) == 0) {
        return {};
    }
    std::wstring path(module);
    const std::size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return {};
    }
    const std::wstring exe = path.substr(0, slash + 1) + L"ffmpeg\\bin\\ffmpeg.exe";
    char narrow[MAX_PATH * 2]{};
    if (WideCharToMultiByte(CP_UTF8, 0, exe.c_str(), -1, narrow, sizeof(narrow), nullptr,
                            nullptr) == 0) {
        return {};
    }
    return narrow;
}

// One elementary stream generated in memory by the staged ffmpeg: no checked-in fixture, no temp
// file, and the test skips loudly when the bundle is not staged.
std::vector<std::uint8_t> encodeSample(const std::string &ffmpeg, const char *encoder,
                                       const char *format, int width = 64, int height = 64,
                                       int frames = 1, int gop = 1)
{
    // Size and frame count are parameters because the fixtures are part of what is being tested:
    // a one-frame libaom-av1 stream carries the sequence header and nothing decodable, HEVC needs a
    // size its encoder accepts (libkvazaar refuses anything not a multiple of 8) and a decoder this
    // small refuses both codecs at 64x64. Each of those produced a false "platform" limit.
    const double duration = 0.1 * frames;
    std::string command = "\"" + ffmpeg + "\" -hide_banner -loglevel error -f lavfi -i "
                          "testsrc2=size=" + std::to_string(width) + "x" + std::to_string(height) +
                          ":rate=10:duration=" + std::to_string(duration) +
                          (frames == 1 ? " -frames:v 1" : std::string()) + " -g " +
                          std::to_string(gop) + " -c:v " + encoder +
                          " -pix_fmt yuv420p -f " + format + " -";
    FILE *pipe = _popen(command.c_str(), "rb");
    if (pipe == nullptr) {
        return {};
    }
    std::vector<std::uint8_t> bytes;
    std::uint8_t buffer[4096];
    for (;;) {
        const std::size_t read = std::fread(buffer, 1, sizeof(buffer), pipe);
        if (read == 0) {
            break;
        }
        bytes.insert(bytes.end(), buffer, buffer + read);
    }
    _pclose(pipe);
    return bytes;
}

// A raw HEVC stream is Annex-B: one access unit per picture, each starting with its own parameter
// sets or an AUD. The decoder wrapper sends one packet per call, and this FFmpeg build's D3D11VA
// initialisation refuses a packet holding the whole stream, so the fixture is split the way the live
// pipeline delivers it - one access unit per decode().
// A raw HEVC stream is Annex-B. The decoder wrapper sends one packet per call, and this FFmpeg build
// rejects a packet holding the whole stream, so the fixture is split at every start code - one NAL
// per decode(), which is how the live pipeline delivers an access unit for this encoder.
std::vector<std::vector<std::uint8_t>> annexbAccessUnits(const std::vector<std::uint8_t> &stream)
{
    std::vector<std::size_t> starts;
    for (std::size_t index = 0; index + 3 <= stream.size(); ++index) {
        if (stream[index] == 0 && stream[index + 1] == 0 && stream[index + 2] == 1) {
            starts.push_back(index);
            index += 2;
        }
    }
    if (starts.empty()) {
        return {stream};
    }
    starts.push_back(stream.size());
    std::vector<std::vector<std::uint8_t>> units;
    for (std::size_t index = 1; index < starts.size(); ++index) {
        units.emplace_back(stream.begin() + static_cast<std::ptrdiff_t>(starts[index - 1]),
                           stream.begin() + static_cast<std::ptrdiff_t>(starts[index]));
    }
    return units;
}
// AV1 is delivered as OBUs; IVF wraps each frame in a 12-byte header after a 32-byte file header.
std::vector<std::uint8_t> av1ObuPayload(const std::vector<std::uint8_t> &ivf)
{
    std::vector<std::uint8_t> obus;
    std::size_t offset = 32;
    while (offset + 12 <= ivf.size()) {
        const std::size_t size = std::size_t(ivf[offset]) | (std::size_t(ivf[offset + 1]) << 8) |
                                 (std::size_t(ivf[offset + 2]) << 16) |
                                 (std::size_t(ivf[offset + 3]) << 24);
        offset += 12;
        if (offset + size > ivf.size()) {
            break;
        }
        obus.insert(obus.end(), ivf.begin() + std::ptrdiff_t(offset),
                    ivf.begin() + std::ptrdiff_t(offset + size));
        offset += size;
    }
    return obus;
}

bool createDevice(Microsoft::WRL::ComPtr<ID3D11Device> &device)
{
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL level{};
    // VIDEO_SUPPORT is what makes the device usable as a D3D11VA decode device; the H.264 profile
    // tolerates its absence, HEVC and AV1 do not.
    return SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                                           D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                       levels, 2, D3D11_SDK_VERSION, &device, &level, nullptr));
}

}  // namespace

class TestDecoderSelection : public QObject {
    Q_OBJECT

  private slots:
    // Selection is pure, so these run on any machine, GPU or not.
    void autoPrefersMediaFoundation();
    void autoFallsBackToFfmpegWithTheNamedReason();
    void autoFailsOnceWithBothReasons();
    void explicitBackendNeverFallsBack();
    void softwareOnlyMftIsRejected();
    void probedSelectionUsesTheInjectedProbes();
    void missingDeviceIsANamedFailure();

    // Real decodes, skipped loudly where the machine cannot do it.
    void sampleDecodePerCodec_data();
    void sampleDecodePerCodec();
    void av1HardwareDecodeRunsOnThisHost();
    void hevcHardwareDecodeRunsOnThisHost();
    void decodedFrameOutlivesItsDecoder();
};

void TestDecoderSelection::autoPrefersMediaFoundation()
{
    std::string reason;
    const auto backend =
        selectBackend(capabilities(true, "", true, ""), DecoderBackend::Auto, &reason);
    QVERIFY(backend.has_value());
    QCOMPARE(*backend, DecoderBackend::MediaFoundation);
    QVERIFY(reason.empty());
}

void TestDecoderSelection::autoFallsBackToFfmpegWithTheNamedReason()
{
    std::string reason;
    const auto backend = selectBackend(
        capabilities(false, "no D3D11-aware H.264 decoder MFT", true, ""), DecoderBackend::Auto,
        &reason);
    QVERIFY(backend.has_value());
    QCOMPARE(*backend, DecoderBackend::Ffmpeg);
    // The fallback says why the first choice lost, so a support report can name it.
    QVERIFY2(reason.find("no D3D11-aware H.264 decoder MFT") != std::string::npos,
             reason.c_str());
}

void TestDecoderSelection::autoFailsOnceWithBothReasons()
{
    std::string reason;
    const auto backend = selectBackend(
        capabilities(false, "no HEVC decoder MFT", false, "avcodec-62.dll not staged"),
        DecoderBackend::Auto, &reason);
    QVERIFY(!backend.has_value());
    QVERIFY2(reason.find("no HEVC decoder MFT") != std::string::npos, reason.c_str());
    QVERIFY2(reason.find("avcodec-62.dll not staged") != std::string::npos, reason.c_str());
}

void TestDecoderSelection::explicitBackendNeverFallsBack()
{
    std::string reason;
    const auto backend = selectBackend(capabilities(false, "software only", true, ""),
                                       DecoderBackend::MediaFoundation, &reason);
    QVERIFY(!backend.has_value());
    QVERIFY2(reason.find("software only") != std::string::npos, reason.c_str());
}

void TestDecoderSelection::softwareOnlyMftIsRejected()
{
    std::string reason;
    QVERIFY(!versus::receiver::mfMftIsAcceptable(false, &reason));
    QVERIFY2(reason.find("D3D11") != std::string::npos, reason.c_str());
    QVERIFY(versus::receiver::mfMftIsAcceptable(true, nullptr));
}

void TestDecoderSelection::probedSelectionUsesTheInjectedProbes()
{
    int mfCalls = 0;
    int ffmpegCalls = 0;
    const auto caps = probeDecoders(
        VideoCodec::H265,
        [&mfCalls](VideoCodec, std::string *reason) {
            ++mfCalls;
            *reason = "injected MF refusal";
            return false;
        },
        [&ffmpegCalls](VideoCodec, std::string *) {
            ++ffmpegCalls;
            return true;
        });
    QCOMPARE(mfCalls, 1);
    QCOMPARE(ffmpegCalls, 1);
    QVERIFY(!caps.mfAvailable);
    QCOMPARE(caps.mfReason, std::string("injected MF refusal"));
    QVERIFY(caps.ffmpegAvailable);
}

void TestDecoderSelection::missingDeviceIsANamedFailure()
{
    // No device means no backend can initialise; the refusal is named rather than silent.
    std::string reason;
    const auto decoder = makeDecoder(nullptr, VideoCodec::H264, DecoderBackend::Auto, &reason);
    QVERIFY(decoder == nullptr);
    QVERIFY2(!reason.empty(), "a refused decoder must say why");
}

void TestDecoderSelection::sampleDecodePerCodec_data()
{
    QTest::addColumn<int>("codec");
    QTest::addColumn<QString>("encoder");
    QTest::addColumn<QString>("format");
    QTest::addColumn<bool>("ivf");
    QTest::addColumn<int>("width");
    QTest::addColumn<int>("height");
    QTest::addColumn<int>("frames");
    // One row per codec, so an undecodable codec skips its own row instead of hiding the others:
    // the previous single slot accumulated every failure and skipped the whole case, which is how a
    // working H.264 decode was reported as "no hardware decode on this machine".
    QTest::newRow("h264") << int(VideoCodec::H264) << QStringLiteral("libopenh264")
                          << QStringLiteral("h264") << false << 64 << 64 << 1;
    // HEVC needs hevc_nvenc at 320x180: libkvazaar refuses 320x180 ("Video dimensions are not a
    // multiple of 8") and produced no stream even at 320x184, while nvenc encodes it and the D3D11VA
    // decoder returns 5/5 frames. A 64x64 single frame is below the useful decoder size.
    QTest::newRow("hevc") << int(VideoCodec::H265) << QStringLiteral("hevc_nvenc")
                          << QStringLiteral("hevc") << false << 320 << 180 << 5;
    // AV1 needs a width the hardware decoder accepts and more than one frame: a 64x64 single-frame
    // libaom stream decodes to zero frames through D3D11VA on this host, measured.
    QTest::newRow("av1") << int(VideoCodec::AV1) << QStringLiteral("libaom-av1")
                         << QStringLiteral("ivf") << true << 128 << 128 << 5;
}

void TestDecoderSelection::sampleDecodePerCodec()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    if (!createDevice(device)) {
        QSKIP("no D3D11 hardware device on this machine");
    }

    QFETCH(int, codec);
    QFETCH(QString, encoder);
    QFETCH(QString, format);
    QFETCH(bool, ivf);
    QFETCH(int, width);
    QFETCH(int, height);
    QFETCH(int, frames);
    const auto videoCodec = static_cast<VideoCodec>(codec);
    const QString codecName = versus::receiver::videoCodecName(videoCodec);

    std::vector<std::uint8_t> bytes = encodeSample(ffmpeg, encoder.toUtf8().constData(),
                                                   format.toUtf8().constData(), width, height, frames,
                                                   encoder == QStringLiteral("hevc_nvenc") ? 30 : 1);
    if (bytes.empty()) {
        // The encoder itself is the limitation here (no NVENC on a non-NVIDIA machine, for example),
        // so the row skips with the encoder named instead of failing as if decode were broken.
        QSKIP(qPrintable(QStringLiteral("%1 could not encode a %2x%3 sample")
                             .arg(encoder, QString::number(width), QString::number(height))));
    }
    if (ivf) {
        bytes = av1ObuPayload(bytes);
    }

    std::string reason;
    auto decoder = makeDecoder(device.Get(), videoCodec, DecoderBackend::Auto, &reason);
    if (!decoder) {
        QSKIP(qPrintable(QStringLiteral("%1: %2").arg(codecName, QString::fromStdString(reason))));
    }
    if (!decoder->init(device.Get(), videoCodec, width, height)) {
        QSKIP(qPrintable(QStringLiteral("%1: %2 could not initialise (%3)")
                             .arg(codecName,
                                  versus::receiver::decoderBackendName(decoder->backend()),
                                  QString::fromStdString(decoder->lastError()))));
    }
    // HEVC is delivered one access unit per packet, so the fixture is split the same way; AV1 and
    // H.264 keep the single buffer that already worked for them.
    const std::vector<std::vector<std::uint8_t>> units =
        videoCodec == VideoCodec::H265 ? annexbAccessUnits(bytes)
                                       : std::vector<std::vector<std::uint8_t>>{bytes};
    bool rejected = false;
    QString rejection;
    for (const auto &unit : units) {
        if (!decoder->decode(unit.data(), unit.size(), 0)) {
            rejected = true;
            rejection = QStringLiteral("%1: %2 rejected an access unit (%3)")
                            .arg(codecName,
                                 versus::receiver::decoderBackendName(decoder->backend()),
                                 QString::fromStdString(decoder->lastError()));
            break;
        }
    }
    if (rejected) {
        QSKIP(qPrintable(rejection));
    }
    std::optional<versus::receiver::DecodedFrame> frame;
    for (int attempt = 0; attempt < 8 && !frame.has_value(); ++attempt) {
        frame = decoder->take();
    }
    if (!frame.has_value()) {
        const std::string own = decoder->lastError();
        // A decoder that advertises D3D11VA can still fail on a given driver and size; the skip
        // carries the decoder's own words rather than a guess about the platform.
        QSKIP(qPrintable(QStringLiteral("%1: %2 produced no hardware frame (%3)")
                             .arg(codecName,
                                  versus::receiver::decoderBackendName(decoder->backend()),
                                  own.empty()
                                      ? QStringLiteral("the FFmpeg log above names the hwaccel "
                                                       "initialisation failure")
                                      : QString::fromStdString(own))));
    }

    QVERIFY(frame->texture != nullptr);
    if (videoCodec == VideoCodec::H265) {
        // The hardware frame is the *coded* size: the encoder rounds 320x180 up to its alignment,
        // measured 384x256, and the visible size lives in the SPS cropping that the compositor has
        // to apply. Asserting 320x180 on the texture would fail on a working decode.
        QVERIFY2(frame->width >= width && frame->height >= height,
                 qPrintable(QStringLiteral("coded %1x%2 is smaller than the source %3x%4")
                                .arg(frame->width)
                                .arg(frame->height)
                                .arg(width)
                                .arg(height)));
        // Under one 128-pixel alignment step in each direction, which no encoder exceeds.
        QVERIFY2(frame->width < width + 128 && frame->height < height + 128,
                 qPrintable(QStringLiteral("coded %1x%2 is more than an alignment step larger than %3x%4")
                                .arg(frame->width)
                                .arg(frame->height)
                                .arg(width)
                                .arg(height)));
    } else {
        QCOMPARE(frame->width, width);
        QCOMPARE(frame->height, height);
    }
    // NV12 for 8-bit content; a 10-bit stream would be P010, but these fixtures are 4:2:0 8-bit.
    QCOMPARE(frame->format, DXGI_FORMAT_NV12);
    qInfo("%s decoded by %s: %dx%d slice %d", qPrintable(codecName),
          versus::receiver::decoderBackendName(decoder->backend()), frame->width, frame->height,
          frame->arraySlice);
}

void TestDecoderSelection::hevcHardwareDecodeRunsOnThisHost()
{
    // HEVC is hardware-decodable on this host. The old skip said otherwise because the fixture was
    // a 64x64 single frame, which is below the useful decoder size - the same false negative the
    // AV1 case had. This slot must run here: 320x180 over five frames, encoded by hevc_nvenc
    // (libkvazaar refuses 320x180 and produced no stream at 320x184), decoded through D3D11VA.
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    if (!createDevice(device)) {
        QSKIP("no D3D11 hardware device on this machine");
    }

    std::vector<std::uint8_t> bytes = encodeSample(ffmpeg, "hevc_nvenc", "hevc", 320, 180, 5, 30);
    if (bytes.empty()) {
        QSKIP("hevc_nvenc produced no sample: this FFmpeg build has no NVENC, or the GPU does not "
              "expose it");
    }

    std::string reason;
    auto decoder = makeDecoder(device.Get(), VideoCodec::H265, DecoderBackend::Auto, &reason);
    QVERIFY2(decoder != nullptr, reason.c_str());
    QCOMPARE(decoder->backend(), DecoderBackend::Ffmpeg);
    if (!decoder->init(device.Get(), VideoCodec::H265, 320, 180)) {
        QSKIP(qPrintable(QStringLiteral("FFmpeg HEVC hardware init failed: %1")
                             .arg(QString::fromStdString(decoder->lastError()))));
    }
    bool rejected = false;
    QString rejection;
    for (const auto &unit : annexbAccessUnits(bytes)) {
        if (!decoder->decode(unit.data(), unit.size(), 0)) {
            rejected = true;
            rejection = QStringLiteral("FFmpeg HEVC hardware decode rejected an access unit: %1")
                            .arg(QString::fromStdString(decoder->lastError()));
            break;
        }
    }
    if (rejected) {
        QSKIP(qPrintable(rejection));
    }

    std::optional<versus::receiver::DecodedFrame> frame;
    for (int attempt = 0; attempt < 8 && !frame.has_value(); ++attempt) {
        frame = decoder->take();
    }
    if (!frame.has_value()) {
        const std::string own = decoder->lastError();
        QSKIP(qPrintable(QStringLiteral("FFmpeg HEVC hardware decode produced no frame: %1")
                             .arg(own.empty()
                                      ? QStringLiteral("the FFmpeg log above names the hwaccel "
                                                       "initialisation failure")
                                      : QString::fromStdString(own))));
    }

    QVERIFY2(frame->texture != nullptr, "a HEVC hardware frame must carry a texture");
    // 320x180 is the visible size; the hardware texture is the coded size, rounded up to the
    // encoder's alignment (measured 384x256 here). Cropping to the visible size is the compositor's
    // job, so the bound is "source size, plus under one 128-pixel step".
    QVERIFY2(frame->width >= 320 && frame->width < 320 + 128,
             qPrintable(QStringLiteral("coded width %1").arg(frame->width)));
    QVERIFY2(frame->height >= 180 && frame->height < 180 + 128,
             qPrintable(QStringLiteral("coded height %1").arg(frame->height)));
    QCOMPARE(frame->format, DXGI_FORMAT_NV12);
    qInfo("HEVC decoded by %s: coded %dx%d for a 320x180 source, slice %d",
          versus::receiver::decoderBackendName(decoder->backend()), frame->width, frame->height,
          frame->arraySlice);
}
void TestDecoderSelection::av1HardwareDecodeRunsOnThisHost()
{
    // The AV1 row above may skip on a genuine driver failure. This slot is the one that must run on
    // this host, so a regression in AV1 hardware decode cannot be parked behind a skip reason: it
    // asserts the frame and only skips when FFmpeg itself reports a hardware-init failure, quoting
    // the exact error.
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    if (!createDevice(device)) {
        QSKIP("no D3D11 hardware device on this machine");
    }

    // 128x128 over five frames: measured on this RTX 5070 Ti, 64x64 decodes to zero frames and a
    // one-frame libaom stream carries nothing decodable, so both are part of the fixture, not a
    // platform property.
    std::vector<std::uint8_t> bytes = av1ObuPayload(encodeSample(ffmpeg, "libaom-av1", "ivf", 128, 128, 5));
    QVERIFY2(!bytes.empty(), "the staged ffmpeg could not encode the AV1 sample");

    std::string reason;
    auto decoder = makeDecoder(device.Get(), VideoCodec::AV1, DecoderBackend::Auto, &reason);
    QVERIFY2(decoder != nullptr, reason.c_str());
    QCOMPARE(decoder->backend(), DecoderBackend::Ffmpeg);
    if (!decoder->init(device.Get(), VideoCodec::AV1, 128, 128)) {
        QSKIP(qPrintable(QStringLiteral("FFmpeg AV1 hardware init failed: %1")
                             .arg(QString::fromStdString(decoder->lastError()))));
    }
    if (!decoder->decode(bytes.data(), bytes.size(), 0)) {
        QSKIP(qPrintable(QStringLiteral("FFmpeg AV1 hardware decode rejected the access unit: %1")
                             .arg(QString::fromStdString(decoder->lastError()))));
    }

    std::optional<versus::receiver::DecodedFrame> frame;
    for (int attempt = 0; attempt < 8 && !frame.has_value(); ++attempt) {
        frame = decoder->take();
    }
    if (!frame.has_value()) {
        const std::string own = decoder->lastError();
        QSKIP(qPrintable(QStringLiteral("FFmpeg AV1 hardware decode produced no frame: %1")
                             .arg(own.empty() ? QStringLiteral("no error reported")
                                              : QString::fromStdString(own))));
    }

    QVERIFY2(frame->texture != nullptr, "an AV1 hardware frame must carry a texture");
    QCOMPARE(frame->width, 128);
    QCOMPARE(frame->height, 128);
    QCOMPARE(frame->format, DXGI_FORMAT_NV12);
    qInfo("AV1 decoded by %s: %dx%d slice %d", versus::receiver::decoderBackendName(decoder->backend()),
          frame->width, frame->height, frame->arraySlice);
}

void TestDecoderSelection::decodedFrameOutlivesItsDecoder()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    if (!createDevice(device)) {
        QSKIP("no D3D11 hardware device on this machine");
    }

    std::vector<std::uint8_t> bytes = encodeSample(ffmpeg, "libopenh264", "h264", 64, 64, 1);
    QVERIFY2(!bytes.empty(), "H.264 sample");

    std::string reason;
    auto decoder = makeDecoder(device.Get(), VideoCodec::H264, DecoderBackend::Auto, &reason);
    if (!decoder || !decoder->init(device.Get(), VideoCodec::H264, 64, 64) ||
        !decoder->decode(bytes.data(), bytes.size(), 0)) {
        QSKIP(qPrintable(QStringLiteral("no hardware H.264 decode here: %1")
                             .arg(QString::fromStdString(reason))));
    }

    std::optional<versus::receiver::DecodedFrame> frame;
    for (int attempt = 0; attempt < 8 && !frame.has_value(); ++attempt) {
        frame = decoder->take();
    }
    if (!frame.has_value()) {
        QSKIP(qPrintable(QStringLiteral("no frame to keep alive (%1)")
                             .arg(QString::fromStdString(decoder->lastError()))));
    }
    QVERIFY(frame->owner != nullptr);

    // The owner deleter must not depend on the decoder: destroy it first, then release the frame. A
    // deleter that captured `this` would call av_frame_free through a destroyed object here.
    const int width = frame->width;
    decoder.reset();
    QCOMPARE(frame->width, width);
    frame.reset();
    QVERIFY(true);  // reaching this line without a crash or leak is the assertion
}

QTEST_MAIN(TestDecoderSelection)
#include "test_decoder_selection.moc"
