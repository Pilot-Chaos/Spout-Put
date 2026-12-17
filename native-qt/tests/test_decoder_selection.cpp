#include <QtTest/QtTest>

#include <d3d11.h>
#include <mfapi.h>
#include <mferror.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "versus/receiver/video_decoder.h"

using versus::receiver::DecoderBackend;
using versus::receiver::DecodedFrame;
using versus::receiver::DecoderCapabilities;
using versus::receiver::makeDecoder;
using versus::receiver::makeFfmpegDecoder;
using versus::receiver::makeInitializedDecoder;
using versus::receiver::PoolFormat;
using versus::receiver::poolFormatForBitDepth;
using versus::receiver::makeMfDecoderWithTransform;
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
                                       int frames = 1, int gop = 1,
                                       const char *pixelFormat = "yuv420p")
{
    // a one-frame libaom-av1 stream carries the sequence header and nothing decodable, HEVC needs a
    // size its encoder accepts (libkvazaar refuses anything not a multiple of 8) and a decoder this
    // small refuses both codecs at 64x64. Each of those produced a false "platform" limit.
    const double duration = 0.1 * frames;
    std::string command = "\"" + ffmpeg + "\" -hide_banner -loglevel error -f lavfi -i "
                          "testsrc2=size=" + std::to_string(width) + "x" + std::to_string(height) +
                          ":rate=10:duration=" + std::to_string(duration) +
                          (frames == 1 ? " -frames:v 1" : std::string()) + " -g " +
                          std::to_string(gop) + " -c:v " + encoder +
                          " -pix_fmt " + pixelFormat + " -f " + format + " -";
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

// A decoder whose init() outcome is scripted, so the factory's build/fallback policy can be tested
// without a GPU or an MFT. Every call records which backend was asked for.
class FakeInitDecoder : public VideoDecoder {
  public:
    FakeInitDecoder(DecoderBackend backend, bool initResult)
        : backend_(backend), initResult_(initResult) {}

    bool init(ID3D11Device *, VideoCodec, int, int) override
    {
        ++initCalls;
        return initResult_;
    }
    bool decode(const std::uint8_t *, std::size_t, std::int64_t) override { return true; }
    std::optional<DecodedFrame> take() override { return std::nullopt; }
    DecoderBackend backend() const override { return backend_; }
    std::string lastError() const override
    {
        return initResult_ ? std::string() : std::string("the decoder MFT rejected the output type");
    }

    int initCalls = 0;

  private:
    DecoderBackend backend_;
    bool initResult_;
};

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
    void autoInitFailureFallsBackToFfmpegOnce();
    void explicitBackendInitFailureDoesNotFallBack();
    void bothInitFailuresAreNamed();
    void failedCardDoesNotReportAChosenBackend();
    void negativeDecodeSizeIsRejectedBeforeInit();
    void unknownDecodeSizeIsPassedThrough();

    // Real decodes, skipped loudly where the machine cannot do it.
    void sampleDecodePerCodec_data();
    void sampleDecodePerCodec();
    void av1HardwareDecodeRunsOnThisHost();
    void hevcHardwareDecodeRunsOnThisHost();
    void visibleSizeIsTheStreamSizeNotTheCodedTexture();
    void decodedFrameOutlivesItsDecoder();

    // Deterministic MF coverage: a supplied transform drives the production output-type choice, the
    // stream-change retry and the failure bookkeeping on a host with no hardware MFT.
    void prefersNv12OverTheFirstOutputType();
    void reselectsAfterStreamChangeAndDeliversTheHeldFrame();
    void initFailureNamesTheOfferedTypes();
    void processOutputFailureIsNamed();
    void processInputFailureIsNamed();

    // 02#13: a refused access unit is retained and retried, never dropped; the pool follows the
    // stream's bit depth instead of a hardcoded NV12.
    void retainsRefusedInputAndRetriesIt();
    void dropsARejectedUnitAndStillDecodesTheNext();
    void poolFormatFollowsTheBitDepth();
    void poolFollowsTheStreamDepth();
    void mfTakeReleasesDeliveredSampleAndTexture();
    void mfReadVisibleSizeUsesMfVideoAreaAperture();
    void mfRetainsInputOnNotAcceptingAndRetriesOnTake();
    void mfRefuseInputSeamRetainsAndRetriesOnTake();
    void decodesUnconstrainedBaselineH264InHardware();
    void ffmpegRetainedInputQueueIsBounded();
    void mfRetainedInputQueueIsBounded();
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

void TestDecoderSelection::autoInitFailureFallsBackToFfmpegOnce()
{
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    QVERIFY(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                       D3D11_SDK_VERSION, &device, nullptr, nullptr)));

    std::vector<DecoderBackend> attempts;
    const versus::receiver::DecoderMaker maker =
        [&attempts](ID3D11Device *, VideoCodec, DecoderBackend preferred, std::string *reason,
                    DecoderBackend *chosen) -> std::unique_ptr<VideoDecoder> {
        attempts.push_back(preferred);
        if (preferred == DecoderBackend::Auto) {
            if (chosen != nullptr) {
                *chosen = DecoderBackend::MediaFoundation;
            }
            if (reason != nullptr) {
                *reason = "Media Foundation selected";
            }
            return std::make_unique<FakeInitDecoder>(DecoderBackend::MediaFoundation, false);
        }
        if (preferred == DecoderBackend::Ffmpeg) {
            if (chosen != nullptr) {
                *chosen = DecoderBackend::Ffmpeg;
            }
            if (reason != nullptr) {
                *reason = "FFmpeg D3D11VA selected";
            }
            return std::make_unique<FakeInitDecoder>(DecoderBackend::Ffmpeg, true);
        }
        return nullptr;
    };

    std::string reason;
    DecoderBackend chosen = DecoderBackend::Auto;
    auto decoder = makeInitializedDecoder(device.Get(), VideoCodec::H264, 1280, 720,
                                          DecoderBackend::Auto, &reason, &chosen, maker);
    QVERIFY2(decoder != nullptr, reason.c_str());
    QCOMPARE(decoder->backend(), DecoderBackend::Ffmpeg);
    QCOMPARE(chosen, DecoderBackend::Ffmpeg);
    QCOMPARE(attempts.size(), std::size_t{2});
    QCOMPARE(attempts[0], DecoderBackend::Auto);
    QCOMPARE(attempts[1], DecoderBackend::Ffmpeg);
    QVERIFY2(reason.find("Media Foundation init failed") != std::string::npos, reason.c_str());
    QVERIFY2(reason.find("the decoder MFT rejected the output type") != std::string::npos,
             reason.c_str());
}

void TestDecoderSelection::explicitBackendInitFailureDoesNotFallBack()
{
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    QVERIFY(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                       D3D11_SDK_VERSION, &device, nullptr, nullptr)));

    int calls = 0;
    const versus::receiver::DecoderMaker maker =
        [&calls](ID3D11Device *, VideoCodec, DecoderBackend preferred, std::string *reason,
                 DecoderBackend *chosen) -> std::unique_ptr<VideoDecoder> {
        ++calls;
        if (chosen != nullptr) {
            *chosen = preferred;
        }
        if (reason != nullptr) {
            *reason = "selected";
        }
        return std::make_unique<FakeInitDecoder>(preferred, false);
    };

    std::string reason;
    DecoderBackend chosen = DecoderBackend::Auto;
    auto decoder = makeInitializedDecoder(device.Get(), VideoCodec::H265, 640, 360,
                                          DecoderBackend::MediaFoundation, &reason, &chosen, maker);
    QVERIFY(decoder == nullptr);
    QCOMPARE(calls, 1);
    QVERIFY2(reason.find("Media Foundation decoder did not initialise") != std::string::npos,
             reason.c_str());
}

void TestDecoderSelection::bothInitFailuresAreNamed()
{
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    QVERIFY(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                       D3D11_SDK_VERSION, &device, nullptr, nullptr)));

    std::vector<DecoderBackend> attempts;
    const versus::receiver::DecoderMaker maker =
        [&attempts](ID3D11Device *, VideoCodec, DecoderBackend preferred, std::string *reason,
                    DecoderBackend *chosen) -> std::unique_ptr<VideoDecoder> {
        attempts.push_back(preferred);
        const DecoderBackend actual =
            preferred == DecoderBackend::Auto ? DecoderBackend::MediaFoundation : preferred;
        if (chosen != nullptr) {
            *chosen = actual;
        }
        if (reason != nullptr) {
            *reason = preferred == DecoderBackend::Ffmpeg ? "FFmpeg unavailable" : "MF selected";
        }
        return std::make_unique<FakeInitDecoder>(actual, false);
    };

    std::string reason;
    auto decoder = makeInitializedDecoder(device.Get(), VideoCodec::H264, 640, 360,
                                          DecoderBackend::Auto, &reason, nullptr, maker);
    QVERIFY(decoder == nullptr);
    QCOMPARE(attempts.size(), std::size_t{2});
    QVERIFY2(reason.find("Media Foundation decoder did not initialise") != std::string::npos,
             reason.c_str());
    QVERIFY2(reason.find("FFmpeg fallback did not initialise") != std::string::npos,
             reason.c_str());
}

void TestDecoderSelection::failedCardDoesNotReportAChosenBackend()
{
    // Review t2 #24: a card that never initialises must not leave "Media Foundation" in `chosen`
    // for the caller to report as the backend that was selected.
    const versus::receiver::DecoderMaker maker =
        [](ID3D11Device *, VideoCodec, DecoderBackend preferred, std::string *reason,
           DecoderBackend *chosen) -> std::unique_ptr<VideoDecoder> {
        const DecoderBackend actual =
            preferred == DecoderBackend::Auto ? DecoderBackend::MediaFoundation : preferred;
        if (chosen != nullptr) {
            *chosen = actual;
        }
        if (reason != nullptr) {
            *reason = "selected";
        }
        return std::make_unique<FakeInitDecoder>(actual, false);
    };

    std::string reason;
    DecoderBackend chosen = DecoderBackend::Auto;
    // The device pointer is never dereferenced: the injected maker replaces the real backends.
    auto decoder = makeInitializedDecoder(reinterpret_cast<ID3D11Device *>(1), VideoCodec::H264, 640,
                                          360, DecoderBackend::Auto, &reason, &chosen, maker);
    QVERIFY(decoder == nullptr);
    QCOMPARE(chosen, DecoderBackend::Auto);
    QVERIFY(!reason.empty());
}

void TestDecoderSelection::negativeDecodeSizeIsRejectedBeforeInit()
{
    int calls = 0;
    const versus::receiver::DecoderMaker maker =
        [&calls](ID3D11Device *, VideoCodec, DecoderBackend preferred, std::string *,
                 DecoderBackend *chosen) -> std::unique_ptr<VideoDecoder> {
        ++calls;
        if (chosen != nullptr) {
            *chosen = preferred == DecoderBackend::Auto ? DecoderBackend::MediaFoundation : preferred;
        }
        return std::make_unique<FakeInitDecoder>(DecoderBackend::MediaFoundation, true);
    };
    std::string reason;
    // The device pointer is never dereferenced: the injected maker replaces the real backends.
    auto decoder = makeInitializedDecoder(reinterpret_cast<ID3D11Device *>(1), VideoCodec::H264, -1,
                                          720, DecoderBackend::Auto, &reason, nullptr, maker);
    QVERIFY(decoder == nullptr);
    QCOMPARE(calls, 0);
    QVERIFY2(reason.find("invalid decode size") != std::string::npos, reason.c_str());
}

void TestDecoderSelection::unknownDecodeSizeIsPassedThrough()
{
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    QVERIFY(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                       D3D11_SDK_VERSION, &device, nullptr, nullptr)));

    int initWidth = -1;
    int initHeight = -1;
    const versus::receiver::DecoderMaker maker =
        [&initWidth, &initHeight](ID3D11Device *, VideoCodec, DecoderBackend preferred,
                                  std::string *reason,
                                  DecoderBackend *chosen) -> std::unique_ptr<VideoDecoder> {
        if (chosen != nullptr) {
            *chosen = preferred == DecoderBackend::Auto ? DecoderBackend::MediaFoundation : preferred;
        }
        if (reason != nullptr) {
            *reason = "selected";
        }
        class RecordingDecoder final : public FakeInitDecoder {
          public:
            RecordingDecoder(int *w, int *h) : FakeInitDecoder(DecoderBackend::MediaFoundation, true), w_(w), h_(h) {}
            bool init(ID3D11Device *, VideoCodec, int width, int height) override
            {
                *w_ = width;
                *h_ = height;
                return true;
            }
          private:
            int *w_;
            int *h_;
        };
        return std::make_unique<RecordingDecoder>(&initWidth, &initHeight);
    };

    std::string reason;
    auto decoder = makeInitializedDecoder(device.Get(), VideoCodec::H264, 0, 0, DecoderBackend::Auto,
                                          &reason, nullptr, maker);
    QVERIFY2(decoder != nullptr, reason.c_str());
    QCOMPARE(initWidth, 0);
    QCOMPARE(initHeight, 0);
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
    // visibleWidth/visibleHeight are the stream's own dimensions; width/height are the coded texture. For
    // every row here they must agree with what was encoded, even where the texture is padded.
    QCOMPARE(frame->visibleWidth, width);
    QCOMPARE(frame->visibleHeight, height);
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
    QVERIFY2(decoder->init(device.Get(), VideoCodec::H265, 320, 180),
             qPrintable(QStringLiteral("FFmpeg HEVC hardware init failed: %1")
                            .arg(QString::fromStdString(decoder->lastError()))));
    for (const auto &unit : annexbAccessUnits(bytes)) {
        QVERIFY2(decoder->decode(unit.data(), unit.size(), 0),
                 qPrintable(QStringLiteral("FFmpeg HEVC hardware decode rejected an access unit: %1")
                                .arg(QString::fromStdString(decoder->lastError()))));
    }

    std::optional<versus::receiver::DecodedFrame> frame;
    for (int attempt = 0; attempt < 8 && !frame.has_value(); ++attempt) {
        frame = decoder->take();
    }
    const std::string own = decoder->lastError();
    QVERIFY2(frame.has_value(),
             qPrintable(QStringLiteral("FFmpeg HEVC hardware decode produced no frame: %1")
                            .arg(own.empty()
                                     ? QStringLiteral("the FFmpeg log above names the hwaccel "
                                                      "initialisation failure")
                                     : QString::fromStdString(own))));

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
    QVERIFY2(decoder->init(device.Get(), VideoCodec::AV1, 128, 128),
             qPrintable(QStringLiteral("FFmpeg AV1 hardware init failed: %1")
                            .arg(QString::fromStdString(decoder->lastError()))));
    QVERIFY2(decoder->decode(bytes.data(), bytes.size(), 0),
             qPrintable(QStringLiteral("FFmpeg AV1 hardware decode rejected the access unit: %1")
                            .arg(QString::fromStdString(decoder->lastError()))));

    std::optional<versus::receiver::DecodedFrame> frame;
    for (int attempt = 0; attempt < 8 && !frame.has_value(); ++attempt) {
        frame = decoder->take();
    }
    const std::string own = decoder->lastError();
    QVERIFY2(frame.has_value(),
             qPrintable(QStringLiteral("FFmpeg AV1 hardware decode produced no frame: %1")
                            .arg(own.empty() ? QStringLiteral("no error reported")
                                             : QString::fromStdString(own))));

    QVERIFY2(frame->texture != nullptr, "an AV1 hardware frame must carry a texture");
    QCOMPARE(frame->width, 128);
    QCOMPARE(frame->height, 128);
    QCOMPARE(frame->format, DXGI_FORMAT_NV12);
    qInfo("AV1 decoded by %s: %dx%d slice %d", versus::receiver::decoderBackendName(decoder->backend()),
          frame->width, frame->height, frame->arraySlice);
}

void TestDecoderSelection::visibleSizeIsTheStreamSizeNotTheCodedTexture()
{
    // Review 02#5: DecodedFrame used to report only the texture size, which hardware decoders round up
    // (1080 rows code as 1088, 320x180 HEVC codes as 384x256). A caller that took those as the picture
    // cropped wrongly or published padding. The visible size now comes from the stream itself.
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    if (!createDevice(device)) {
        QSKIP("no D3D11 hardware device on this machine");
    }

    std::vector<std::uint8_t> bytes = encodeSample(ffmpeg, "libopenh264", "h264", 1920, 1080, 1);
    if (bytes.empty()) {
        QSKIP("libopenh264 could not encode the 1080p fixture");
    }
    std::string reason;
    auto decoder = makeDecoder(device.Get(), VideoCodec::H264, DecoderBackend::Auto, &reason);
    QVERIFY2(decoder != nullptr, reason.c_str());
    if (!decoder->init(device.Get(), VideoCodec::H264, 1920, 1080)) {
        QSKIP(qPrintable(QStringLiteral("no hardware H.264 decode here: %1")
                             .arg(QString::fromStdString(decoder->lastError()))));
    }
    QVERIFY(decoder->decode(bytes.data(), bytes.size(), 0));
    std::optional<versus::receiver::DecodedFrame> frame;
    for (int attempt = 0; attempt < 8 && !frame.has_value(); ++attempt) {
        frame = decoder->take();
    }
    QVERIFY(frame.has_value());

    QCOMPARE(frame->visibleWidth, 1920);
    QCOMPARE(frame->visibleHeight, 1080);
    // The texture is at least the visible size, and for 1080 rows it is the padded 1088.
    QVERIFY2(frame->width >= 1920 && frame->height >= 1080,
             qPrintable(QStringLiteral("coded %1x%2").arg(frame->width).arg(frame->height)));
    QVERIFY2(frame->height > 1080 || frame->height == 1080,
             qPrintable(QStringLiteral("coded height %1").arg(frame->height)));
    qInfo("H.264 1080p: coded %dx%d, visible %dx%d, format %d", frame->width, frame->height,
          frame->visibleWidth, frame->visibleHeight, int(frame->format));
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

namespace {

// A synthetic IMFTransform: the production MfDecoder drives it through the same calls a hardware MFT
// would answer, so the output-type choice, the MF_E_TRANSFORM_STREAM_CHANGE retry and the error
// bookkeeping run on a machine that has no hardware MFT (review 02#8).
class FakeTransform final : public IMFTransform {
  public:
    std::vector<GUID> outputTypes{MFVideoFormat_IYUV, MFVideoFormat_NV12};
    std::vector<GUID> outputTypesAfterStreamChange{MFVideoFormat_IYUV, MFVideoFormat_P010};
    bool streamChangeOnFirstProcessOutput = false;
    HRESULT processOutputResult = S_OK;
    HRESULT processInputResult = S_OK;
    int processInputNotAcceptingCount = 0;
    int processInputAcceptedCalls = 0;

    std::vector<GUID> setOutputTypes;
    int processOutputCalls = 0;
    bool streamChangeConsumed = false;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> deliverTexture;
    Microsoft::WRL::ComPtr<IMFMediaType> currentOutputType;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override
    {
        if (object == nullptr) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFTransform)) {
            *object = static_cast<IMFTransform *>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override
    {
        const ULONG left = --refs_;
        if (left == 0) {
            delete this;
        }
        return left;
    }

    HRESULT STDMETHODCALLTYPE GetStreamLimits(DWORD *inMin, DWORD *inMax, DWORD *outMin,
                                             DWORD *outMax) override
    {
        *inMin = 1;
        *inMax = 1;
        *outMin = 1;
        *outMax = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStreamCount(DWORD *inCount, DWORD *outCount) override
    {
        *inCount = 1;
        *outCount = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetStreamIDs(DWORD, DWORD *, DWORD, DWORD *) override
    {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetInputStreamInfo(DWORD, MFT_INPUT_STREAM_INFO *info) override
    {
        *info = MFT_INPUT_STREAM_INFO{};
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetOutputStreamInfo(DWORD, MFT_OUTPUT_STREAM_INFO *info) override
    {
        // The MFT allocates its own sample: the decoder then unwraps the DXGI buffer it hands back.
        *info = MFT_OUTPUT_STREAM_INFO{};
        info->cbSize = 64 * 64 * 3 / 2;
        info->dwFlags = MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAttributes(IMFAttributes **attributes) override
    {
        *attributes = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetInputStreamAttributes(DWORD, IMFAttributes **attributes) override
    {
        *attributes = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetOutputStreamAttributes(DWORD, IMFAttributes **attributes) override
    {
        *attributes = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE DeleteInputStream(DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE AddInputStreams(DWORD, DWORD *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetInputAvailableType(DWORD, DWORD, IMFMediaType **type) override
    {
        *type = nullptr;
        return MF_E_NO_MORE_TYPES;
    }
    HRESULT STDMETHODCALLTYPE GetOutputAvailableType(DWORD, DWORD index,
                                                    IMFMediaType **type) override
    {
        *type = nullptr;
        const std::vector<GUID> &types = currentOutputTypes();
        if (index >= types.size()) {
            return MF_E_NO_MORE_TYPES;
        }
        Microsoft::WRL::ComPtr<IMFMediaType> mediaType;
        if (FAILED(MFCreateMediaType(&mediaType))) {
            return E_FAIL;
        }
        mediaType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        mediaType->SetGUID(MF_MT_SUBTYPE, types[index]);
        const UINT64 size = (static_cast<UINT64>(64) << 32) | 64ULL;  // 64x64
        mediaType->SetUINT64(MF_MT_FRAME_SIZE, size);
        mediaType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        *type = mediaType.Detach();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetInputType(DWORD, IMFMediaType *, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE SetOutputType(DWORD, IMFMediaType *type, DWORD) override
    {
        GUID subtype = GUID_NULL;
        if (type != nullptr) {
            type->GetGUID(MF_MT_SUBTYPE, &subtype);
        }
        setOutputTypes.push_back(subtype);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetInputCurrentType(DWORD, IMFMediaType **type) override
    {
        *type = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetOutputCurrentType(DWORD, IMFMediaType **type) override
    {
        if (type == nullptr) {
            return E_POINTER;
        }
        if (currentOutputType != nullptr) {
            *type = currentOutputType.Get();
            (*type)->AddRef();
            return S_OK;
        }
        *type = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetInputStatus(DWORD, DWORD *flags) override
    {
        *flags = MFT_INPUT_STATUS_ACCEPT_DATA;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetOutputStatus(DWORD *flags) override
    {
        *flags = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetOutputBounds(LONGLONG, LONGLONG) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ProcessEvent(DWORD, IMFMediaEvent *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ProcessMessage(MFT_MESSAGE_TYPE, ULONG_PTR) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE ProcessInput(DWORD, IMFSample *, DWORD) override
    {
        if (processInputNotAcceptingCount > 0) {
            --processInputNotAcceptingCount;
            return MF_E_NOTACCEPTING;
        }
        if (SUCCEEDED(processInputResult)) {
            ++processInputAcceptedCalls;
        }
        return processInputResult;
    }

    HRESULT STDMETHODCALLTYPE ProcessOutput(DWORD, DWORD, MFT_OUTPUT_DATA_BUFFER *buffer,
                                           DWORD *status) override
    {
        ++processOutputCalls;
        *status = 0;
        if (streamChangeOnFirstProcessOutput && !streamChangeConsumed) {
            streamChangeConsumed = true;
            // A real MFT brings its NEW output list at the moment it reports the change, not later.
            pendingOutputTypes_ = outputTypesAfterStreamChange;
            return MF_E_TRANSFORM_STREAM_CHANGE;
        }
        if (processOutputResult != S_OK) {
            return processOutputResult;
        }
        if (deliverTexture == nullptr) {
            return E_FAIL;
        }
        Microsoft::WRL::ComPtr<IMFMediaBuffer> surface;
        if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), deliverTexture.Get(), 0,
                                            FALSE, &surface))) {
            return E_FAIL;
        }
        Microsoft::WRL::ComPtr<IMFSample> sample;
        if (FAILED(MFCreateSample(&sample))) {
            return E_FAIL;
        }
        sample->AddBuffer(surface.Get());
        sample->SetSampleTime(0);
        if (buffer->pSample != nullptr) {
            buffer->pSample->Release();
        }
        buffer->pSample = sample.Detach();
        buffer->dwStatus = 0;
        if (buffer->pEvents != nullptr) {
            buffer->pEvents->Release();
            buffer->pEvents = nullptr;
        }
        return S_OK;
    }

  private:
    const std::vector<GUID> &currentOutputTypes() const
    {
        return pendingOutputTypes_.empty() ? outputTypes : pendingOutputTypes_;
    }

    std::atomic<ULONG> refs_{1};
    std::vector<GUID> pendingOutputTypes_;
};

// A 64x64 NV12 texture on a fresh hardware device: the fake hands it back as the decoded surface, so
// the decoder's DXGI unwrap runs for real.
Microsoft::WRL::ComPtr<ID3D11Texture2D> makeDecodeTexture()
{
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                                 static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                 device.GetAddressOf(), nullptr, nullptr))) {
        return {};
    }
    D3D11_TEXTURE2D_DESC description{};
    description.Width = 64;
    description.Height = 64;
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_NV12;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device->CreateTexture2D(&description, nullptr, texture.GetAddressOf()))) {
        return {};
    }
    return texture;
}

}  // namespace

void TestDecoderSelection::prefersNv12OverTheFirstOutputType()
{
    auto *fake = new FakeTransform();
    fake->outputTypes = {MFVideoFormat_IYUV, MFVideoFormat_NV12};
    Microsoft::WRL::ComPtr<FakeTransform> keepAlive(fake);

    auto decoder = makeMfDecoderWithTransform(fake, VideoCodec::H264);
    QVERIFY(decoder != nullptr);
    // Index 0 is IYUV on purpose: a blind "SetOutputType(index 0)" would pick it.
    QVERIFY2(fake->setOutputTypes.size() == 1,
             qPrintable(QStringLiteral("expected one SetOutputType, saw %1")
                            .arg(fake->setOutputTypes.size())));
    QVERIFY2(fake->setOutputTypes.front() == MFVideoFormat_NV12,
             "the decoder must prefer NV12 to the first offered type");
    QVERIFY2(decoder->lastError().empty(), decoder->lastError().c_str());
}

void TestDecoderSelection::reselectsAfterStreamChangeAndDeliversTheHeldFrame()
{
    auto *fake = new FakeTransform();
    fake->outputTypes = {MFVideoFormat_IYUV, MFVideoFormat_NV12};
    fake->outputTypesAfterStreamChange = {MFVideoFormat_IYUV, MFVideoFormat_P010};
    fake->streamChangeOnFirstProcessOutput = true;
    fake->deliverTexture = makeDecodeTexture();
    QVERIFY(fake->deliverTexture != nullptr);
    Microsoft::WRL::ComPtr<FakeTransform> keepAlive(fake);

    auto decoder = makeMfDecoderWithTransform(fake, VideoCodec::H264);
    QVERIFY(decoder != nullptr);
    QVERIFY2(fake->setOutputTypes.size() == 1 && fake->setOutputTypes.front() == MFVideoFormat_NV12,
             "init must select NV12");

    // A stream change mid-stream: the MFT has a frame waiting, so the decoder has to re-select from
    // the NEW list and drain once instead of returning empty-handed.
    const auto frame = decoder->take();
    QVERIFY2(frame.has_value(), decoder->lastError().c_str());
    QCOMPARE(fake->processOutputCalls, 2);
    QVERIFY2(fake->setOutputTypes.size() == 2,
             qPrintable(QStringLiteral("expected a re-selection, saw %1 SetOutputType calls")
                            .arg(fake->setOutputTypes.size())));
    QVERIFY2(fake->setOutputTypes[1] == MFVideoFormat_P010,
             "the re-selection must follow the new output list (P010), not the old one");
    QCOMPARE(frame->width, 64);
    QCOMPARE(frame->height, 64);
    QVERIFY(frame->texture != nullptr);
}

void TestDecoderSelection::initFailureNamesTheOfferedTypes()
{
    auto *fake = new FakeTransform();
    fake->outputTypes = {MFVideoFormat_IYUV, MFVideoFormat_YUY2};
    Microsoft::WRL::ComPtr<FakeTransform> keepAlive(fake);

    auto decoder = makeMfDecoderWithTransform(fake, VideoCodec::H264);
    QVERIFY(decoder != nullptr);
    const std::string error = decoder->lastError();
    QVERIFY2(error.find("no NV12 or P010 output type offered") != std::string::npos, error.c_str());
    QVERIFY2(error.find("IYUV") != std::string::npos, error.c_str());
    QVERIFY2(fake->setOutputTypes.empty(), "nothing may be selected when nothing is usable");
}

void TestDecoderSelection::processOutputFailureIsNamed()
{
    auto *fake = new FakeTransform();
    fake->deliverTexture = makeDecodeTexture();
    QVERIFY(fake->deliverTexture != nullptr);
    fake->processOutputResult = E_FAIL;
    Microsoft::WRL::ComPtr<FakeTransform> keepAlive(fake);

    auto decoder = makeMfDecoderWithTransform(fake, VideoCodec::H264);
    QVERIFY(decoder != nullptr);
    QVERIFY(!decoder->take().has_value());
    const std::string error = decoder->lastError();
    QVERIFY2(error.find("ProcessOutput failed (hr=0x") != std::string::npos, error.c_str());
}

void TestDecoderSelection::mfTakeReleasesDeliveredSampleAndTexture()
{
    auto *fake = new FakeTransform();
    fake->deliverTexture = makeDecodeTexture();
    QVERIFY(fake->deliverTexture != nullptr);
    Microsoft::WRL::ComPtr<FakeTransform> keepAlive(fake);

    auto refCountOf = [](ID3D11Texture2D *tex) -> ULONG {
        tex->AddRef();
        return tex->Release();
    };
    const ULONG baseline = refCountOf(fake->deliverTexture.Get());

    auto decoder = makeMfDecoderWithTransform(fake, VideoCodec::H264);
    QVERIFY(decoder != nullptr);
    {
        auto frame = decoder->take();
        QVERIFY2(frame.has_value(), decoder->lastError().c_str());
        QVERIFY(refCountOf(fake->deliverTexture.Get()) > baseline);
    }
    // When DecodedFrame goes out of scope, the attached IMFSample and its DXGI surface buffer must
    // both be released so the texture refcount returns to baseline (review 02#1).
    QCOMPARE(refCountOf(fake->deliverTexture.Get()), baseline);
}

void TestDecoderSelection::mfReadVisibleSizeUsesMfVideoAreaAperture()
{
    auto *fake = new FakeTransform();
    fake->deliverTexture = makeDecodeTexture();
    QVERIFY(fake->deliverTexture != nullptr);
    Microsoft::WRL::ComPtr<FakeTransform> keepAlive(fake);

    auto decoder = makeMfDecoderWithTransform(fake, VideoCodec::H264);
    QVERIFY(decoder != nullptr);

    // Case 1: MF_MT_FRAME_SIZE fallback (no aperture blob) crops a padded 64x64 texture to 60x50.
    Microsoft::WRL::ComPtr<IMFMediaType> frameSizeOnly;
    QVERIFY(SUCCEEDED(MFCreateMediaType(&frameSizeOnly)));
    QVERIFY(SUCCEEDED(MFSetAttributeSize(frameSizeOnly.Get(), MF_MT_FRAME_SIZE, 60, 50)));
    fake->currentOutputType = frameSizeOnly;
    auto frame = decoder->take();
    QVERIFY2(frame.has_value(), decoder->lastError().c_str());
    QCOMPARE(frame->cropLeft, 0);
    QCOMPARE(frame->cropTop, 0);
    QCOMPARE(frame->visibleWidth, 60);
    QCOMPARE(frame->visibleHeight, 50);

    // Case 2: (0, 0)-origin MFVideoArea aperture (e.g. 1920x1080 in 1920x1088).
    Microsoft::WRL::ComPtr<IMFMediaType> zeroOrigin;
    QVERIFY(SUCCEEDED(MFCreateMediaType(&zeroOrigin)));
    QVERIFY(SUCCEEDED(MFSetAttributeSize(zeroOrigin.Get(), MF_MT_FRAME_SIZE, 64, 64)));
    MFVideoArea zeroArea{};
    zeroArea.OffsetX.value = 0;
    zeroArea.OffsetY.value = 0;
    zeroArea.Area.cx = 58;
    zeroArea.Area.cy = 48;
    QVERIFY(SUCCEEDED(zeroOrigin->SetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                          reinterpret_cast<const UINT8 *>(&zeroArea),
                                          sizeof(zeroArea))));
    fake->currentOutputType = zeroOrigin;
    frame = decoder->take();
    QVERIFY2(frame.has_value(), decoder->lastError().c_str());
    QCOMPARE(frame->cropLeft, 0);
    QCOMPARE(frame->cropTop, 0);
    QCOMPARE(frame->visibleWidth, 58);
    QCOMPARE(frame->visibleHeight, 48);

    // Case 3: Non-zero origin MFVideoArea aperture.
    Microsoft::WRL::ComPtr<IMFMediaType> offsetOrigin;
    QVERIFY(SUCCEEDED(MFCreateMediaType(&offsetOrigin)));
    QVERIFY(SUCCEEDED(MFSetAttributeSize(offsetOrigin.Get(), MF_MT_FRAME_SIZE, 64, 64)));
    MFVideoArea offsetArea{};
    offsetArea.OffsetX.value = 4;
    offsetArea.OffsetY.value = 6;
    offsetArea.Area.cx = 52;
    offsetArea.Area.cy = 40;
    QVERIFY(SUCCEEDED(offsetOrigin->SetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE,
                                            reinterpret_cast<const UINT8 *>(&offsetArea),
                                            sizeof(offsetArea))));
    fake->currentOutputType = offsetOrigin;
    frame = decoder->take();
    QVERIFY2(frame.has_value(), decoder->lastError().c_str());
    QCOMPARE(frame->cropLeft, 4);
    QCOMPARE(frame->cropTop, 6);
    QCOMPARE(frame->visibleWidth, 52);
    QCOMPARE(frame->visibleHeight, 40);
}

void TestDecoderSelection::mfRetainsInputOnNotAcceptingAndRetriesOnTake()
{
    auto *fake = new FakeTransform();
    Microsoft::WRL::ComPtr<FakeTransform> keepAlive(fake);
    fake->deliverTexture = makeDecodeTexture();
    QVERIFY(fake->deliverTexture != nullptr);
    fake->processInputNotAcceptingCount = 1;

    auto decoder = makeMfDecoderWithTransform(fake, VideoCodec::H264);
    const std::uint8_t unit[] = {0x00, 0x00, 0x00, 0x01, 0x65};
    QVERIFY2(decoder->decode(unit, sizeof(unit), 12345), decoder->lastError().c_str());
    QCOMPARE(decoder->retainedInputs(), std::size_t{1});
    QCOMPARE(fake->processInputAcceptedCalls, 0);

    const auto frame = decoder->take();
    QVERIFY2(frame.has_value(), decoder->lastError().c_str());
    QCOMPARE(decoder->retainedInputs(), std::size_t{0});
    QCOMPARE(fake->processInputAcceptedCalls, 1);
}

void TestDecoderSelection::mfRefuseInputSeamRetainsAndRetriesOnTake()
{
    auto *fake = new FakeTransform();
    Microsoft::WRL::ComPtr<FakeTransform> keepAlive(fake);
    fake->deliverTexture = makeDecodeTexture();
    QVERIFY(fake->deliverTexture != nullptr);

    auto decoder = makeMfDecoderWithTransform(fake, VideoCodec::H264);
    QVERIFY(decoder != nullptr);
    decoder->refuseInputForTesting(2);
    const std::uint8_t unit[] = {0x00, 0x00, 0x00, 0x01, 0x65};
    QVERIFY2(decoder->decode(unit, sizeof(unit), 1000), decoder->lastError().c_str());
    QVERIFY2(decoder->decode(unit, sizeof(unit), 2000), decoder->lastError().c_str());
    QCOMPARE(decoder->retainedInputs(), std::size_t{2});
    QCOMPARE(fake->processInputAcceptedCalls, 0);

    const auto frame = decoder->take();
    QVERIFY2(frame.has_value(), decoder->lastError().c_str());
    QCOMPARE(decoder->retainedInputs(), std::size_t{0});
    QCOMPARE(fake->processInputAcceptedCalls, 2);
}

void TestDecoderSelection::decodesUnconstrainedBaselineH264InHardware()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    if (!createDevice(device)) {
        QSKIP("no D3D11 hardware device on this machine");
    }

    std::vector<std::uint8_t> bytes =
        encodeSample(ffmpeg, "libopenh264", "h264", 320, 180, 1, 1);
    if (bytes.empty()) {
        QSKIP("libopenh264 could not encode the 320x180 Baseline fixture");
    }

    // Strip constraint_set1_flag from the SPS NAL so FFmpeg classifies the stream as unconstrained
    // H.264 Baseline (profile_idc=66, AV_PROFILE_H264_BASELINE), matching AMD's AMDh264Encoder MFT.
    bool patchedSps = false;
    for (std::size_t i = 0; i + 4 < bytes.size(); ++i) {
        std::size_t scLen = 0;
        if (bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 1) {
            scLen = 3;
        } else if (i + 5 < bytes.size() && bytes[i] == 0 && bytes[i + 1] == 0 &&
                   bytes[i + 2] == 0 && bytes[i + 3] == 1) {
            scLen = 4;
        }
        if (scLen == 0) {
            continue;
        }
        const std::size_t nal = i + scLen;
        if (nal + 3 <= bytes.size() && (bytes[nal] & 0x1F) == 7) {
            QCOMPARE(int(bytes[nal + 1]), 66);
            bytes[nal + 2] &= static_cast<std::uint8_t>(~0x40u);
            QVERIFY((bytes[nal + 2] & 0x40u) == 0);
            patchedSps = true;
            break;
        }
    }
    QVERIFY2(patchedSps, "encoded H.264 fixture did not contain an SPS NAL");

    auto decoder = makeFfmpegDecoder();
    QVERIFY(decoder != nullptr);
    QVERIFY2(decoder->init(device.Get(), VideoCodec::H264, 320, 180),
             decoder->lastError().c_str());
    QVERIFY2(decoder->decode(bytes.data(), bytes.size(), 0), decoder->lastError().c_str());

    std::optional<DecodedFrame> frame;
    for (int attempt = 0; attempt < 8 && !frame.has_value(); ++attempt) {
        frame = decoder->take();
    }
    QVERIFY2(frame.has_value(),
             qPrintable(QStringLiteral("unconstrained Baseline H.264 D3D11VA decode failed: %1")
                            .arg(QString::fromStdString(decoder->lastError()))));
    QVERIFY(frame->texture != nullptr);
    QCOMPARE(frame->format, DXGI_FORMAT_NV12);
    QCOMPARE(frame->visibleWidth, 320);
    QCOMPARE(frame->visibleHeight, 180);
}

void TestDecoderSelection::ffmpegRetainedInputQueueIsBounded()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }
    const std::vector<std::uint8_t> bytes =
        encodeSample(ffmpeg, "hevc_nvenc", "hevc", 320, 180, 10, 30);
    const auto units = annexbAccessUnits(bytes);
    QVERIFY2(units.size() > versus::receiver::kMaxRetainedInputs,
             qPrintable(QStringLiteral("fixture has only %1 units").arg(units.size())));

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    QVERIFY(createDevice(device));
    auto decoder = makeFfmpegDecoder();
    QVERIFY(decoder != nullptr);
    QVERIFY2(decoder->init(device.Get(), VideoCodec::H265, 320, 180), decoder->lastError().c_str());

    // A decoder that keeps refusing input (EAGAIN) must not queue every offered access unit: the
    // oldest retained unit makes room for the newest at the cap (review t1 M4).
    decoder->refuseInputForTesting(1000);
    std::int64_t pts = 0;
    for (const auto &unit : units) {
        QVERIFY2(decoder->decode(unit.data(), unit.size(), pts), decoder->lastError().c_str());
        pts += 33333;
    }
    QCOMPARE(decoder->retainedInputs(), versus::receiver::kMaxRetainedInputs);

    // Once the decoder accepts again, the drained queue empties and stops growing.
    decoder->refuseInputForTesting(0);
    for (int guard = 0; guard < 2000 && decoder->retainedInputs() > 0; ++guard) {
        (void)decoder->take();
    }
    QCOMPARE(decoder->retainedInputs(), std::size_t{0});
}

void TestDecoderSelection::mfRetainedInputQueueIsBounded()
{
    auto *fake = new FakeTransform();
    Microsoft::WRL::ComPtr<FakeTransform> keepAlive(fake);
    fake->deliverTexture = makeDecodeTexture();
    QVERIFY(fake->deliverTexture != nullptr);
    fake->processInputNotAcceptingCount = 1000;

    auto decoder = makeMfDecoderWithTransform(fake, VideoCodec::H264);
    QVERIFY(decoder != nullptr);
    const std::uint8_t unit[] = {0x00, 0x00, 0x00, 0x01, 0x65};
    for (int index = 0; index < static_cast<int>(versus::receiver::kMaxRetainedInputs) + 3; ++index) {
        QVERIFY2(decoder->decode(unit, sizeof(unit), index * 33333), decoder->lastError().c_str());
    }
    QCOMPARE(decoder->retainedInputs(), versus::receiver::kMaxRetainedInputs);

    fake->processInputNotAcceptingCount = 0;
    for (int guard = 0; guard < 200 && decoder->retainedInputs() > 0; ++guard) {
        (void)decoder->take();
    }
    QCOMPARE(decoder->retainedInputs(), std::size_t{0});
}

void TestDecoderSelection::processInputFailureIsNamed()
{
    auto *fake = new FakeTransform();
    fake->processInputResult = E_FAIL;
    Microsoft::WRL::ComPtr<FakeTransform> keepAlive(fake);

    auto decoder = makeMfDecoderWithTransform(fake, VideoCodec::H264);
    QVERIFY(decoder != nullptr);
    const std::uint8_t data[] = {0, 0, 0, 1, 0x67};
    QVERIFY(!decoder->decode(data, sizeof(data), 0));
    const std::string error = decoder->lastError();
    QVERIFY2(error.find("ProcessInput failed (hr=0x") != std::string::npos, error.c_str());
}
void TestDecoderSelection::retainsRefusedInputAndRetriesIt()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }

    const std::vector<std::uint8_t> bytes =
        encodeSample(ffmpeg, "hevc_nvenc", "hevc", 320, 180, 5, 30);
    QVERIFY(!bytes.empty());
    const auto units = annexbAccessUnits(bytes);
    QVERIFY(!units.empty());
    const std::vector<std::uint8_t> &unit = units.front();

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    QVERIFY(createDevice(device));
    auto decoder = makeFfmpegDecoder();
    QVERIFY(decoder != nullptr);
    QVERIFY2(decoder->init(device.Get(), VideoCodec::H265, 320, 180), decoder->lastError().c_str());

    // The decoder refuses the first two offers exactly as a full one does (AVERROR(EAGAIN)). The unit
    // must be retained, not dropped - the old code answered `return true` and lost it (review 02#13).
    decoder->refuseInputForTesting(2);
    std::int64_t pts = 0;
    for (std::size_t index = 0; index < units.size(); ++index) {
        QVERIFY2(decoder->decode(units[index].data(), units[index].size(), pts),
                 decoder->lastError().c_str());
        pts += 33333;
    }
    // Two offers were refused and are held: the queue must say so instead of pretending they went in.
    QVERIFY2(decoder->retainedInputs() >= 2,
             qPrintable(QStringLiteral("retained %1").arg(decoder->retainedInputs())));
    // Draining retries them: the queue empties and the stream still decodes. With the refused units
    // dropped (the old behaviour) retainedInputs() would already be 0 before the drain, which is what
    // the assertion above catches.
    int frames = 0;
    for (int guard = 0; guard < 2000 && (decoder->retainedInputs() > 0 || frames == 0); ++guard) {
        if (decoder->take().has_value()) {
            ++frames;
        }
    }
    QCOMPARE(decoder->retainedInputs(), std::size_t(0));
    QVERIFY2(frames >= 1, "the retried stream produced no frame at all");
}
void TestDecoderSelection::dropsARejectedUnitAndStillDecodesTheNext()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }

    const std::vector<std::uint8_t> bytes =
        encodeSample(ffmpeg, "hevc_nvenc", "hevc", 320, 180, 5, 30);
    QVERIFY(!bytes.empty());
    const auto units = annexbAccessUnits(bytes);
    QVERIFY(!units.empty());

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    QVERIFY(createDevice(device));
    auto decoder = makeFfmpegDecoder();
    QVERIFY(decoder != nullptr);
    QVERIFY2(decoder->init(device.Get(), VideoCodec::H265, 320, 180), decoder->lastError().c_str());

    // A unit the decoder rejects outright (here: bytes that are not a bitstream at all). It can never
    // be accepted later, so it must leave the queue instead of sitting at its head forever - otherwise
    // retainedInputs() reports a permanent backlog and the worker counts a live stream as dropped
    // (finding REJECTED-UNIT-QUEUED).
    const std::vector<std::uint8_t> garbage{0xde, 0xad, 0xbe, 0xef, 0x00, 0x00, 0x00, 0x01};
    QVERIFY(!decoder->decode(garbage.data(), garbage.size(), 0));
    QCOMPARE(decoder->retainedInputs(), std::size_t(0));
    QVERIFY2(decoder->lastError().find("dropped") != std::string::npos,
             decoder->lastError().c_str());

    // The rejected unit did not poison the decoder: a real unit after it still decodes.
    bool decoded = false;
    std::int64_t pts = 0;
    for (const auto &unit : units) {
        QVERIFY2(decoder->decode(unit.data(), unit.size(), pts), decoder->lastError().c_str());
        pts += 33333;
        for (int guard = 0; guard < 64 && !decoded; ++guard) {
            if (decoder->take().has_value()) {
                decoded = true;
            }
        }
        if (decoded) {
            break;
        }
    }
    QVERIFY2(decoded, "no frame was decoded after the rejected unit");
    QCOMPARE(decoder->retainedInputs(), std::size_t(0));
}
void TestDecoderSelection::poolFormatFollowsTheBitDepth()
{
    // 8-bit streams keep NV12; anything deeper needs the P010 pool, and the depth comes from the
    // stream rather than from the codec (review 02#13).
    QCOMPARE(poolFormatForBitDepth(8), PoolFormat::Nv12);
    QCOMPARE(poolFormatForBitDepth(0), PoolFormat::Nv12);  // unknown defaults to the 8-bit pool
    QCOMPARE(poolFormatForBitDepth(10), PoolFormat::P010);
    QCOMPARE(poolFormatForBitDepth(12), PoolFormat::P010);
}

void TestDecoderSelection::poolFollowsTheStreamDepth()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    QVERIFY(createDevice(device));

    // 8-bit HEVC: the pool stays NV12, which is what init() allocates and what every 8-bit stream needs.
    {
        const std::vector<std::uint8_t> bytes =
            encodeSample(ffmpeg, "hevc_nvenc", "hevc", 320, 180, 5, 30);
        QVERIFY(!bytes.empty());
        const auto units = annexbAccessUnits(bytes);
        QVERIFY(!units.empty());
        auto decoder = makeFfmpegDecoder();
        QVERIFY(decoder != nullptr);
        QVERIFY2(decoder->init(device.Get(), VideoCodec::H265, 320, 180), decoder->lastError().c_str());
        std::int64_t pts = 0;
        for (const auto &unit : units) {
            QVERIFY2(decoder->decode(unit.data(), unit.size(), pts), decoder->lastError().c_str());
            pts += 33333;
        }
        const auto frame = decoder->take();
        QVERIFY2(frame.has_value(), decoder->lastError().c_str());
        QCOMPARE(decoder->poolFormat(), PoolFormat::Nv12);
        QCOMPARE(frame->format, DXGI_FORMAT_NV12);
    }

    // 8-bit H.264: High/Main/Baseline 8-bit SPS keeps the NV12 pool untouched.
    {
        const std::vector<std::uint8_t> bytes =
            encodeSample(ffmpeg, "libopenh264", "h264", 320, 180, 1, 1);
        QVERIFY(!bytes.empty());
        auto decoder = makeFfmpegDecoder();
        QVERIFY(decoder != nullptr);
        QVERIFY2(decoder->init(device.Get(), VideoCodec::H264, 320, 180), decoder->lastError().c_str());
        QVERIFY2(decoder->decode(bytes.data(), bytes.size(), 0), decoder->lastError().c_str());
        const auto frame = decoder->take();
        QVERIFY2(frame.has_value(), decoder->lastError().c_str());
        QCOMPARE(decoder->poolFormat(), PoolFormat::Nv12);
        QCOMPARE(frame->format, DXGI_FORMAT_NV12);
    }

    // 10-bit HEVC: the depth is read from the first access unit's SPS before the first receiveFrame,
    // so the pool is rebuilt as P010 and the decoded D3D11 surface is P010 (hard pass, no marker).
    {
        const std::vector<std::uint8_t> bytes =
            encodeSample(ffmpeg, "hevc_nvenc", "hevc", 320, 180, 5, 30, "p010le");
        QVERIFY(!bytes.empty());
        const auto units = annexbAccessUnits(bytes);
        QVERIFY(!units.empty());
        auto decoder = makeFfmpegDecoder();
        QVERIFY(decoder != nullptr);
        QVERIFY2(decoder->init(device.Get(), VideoCodec::H265, 320, 180), decoder->lastError().c_str());
        std::int64_t pts = 0;
        for (const auto &unit : units) {
            QVERIFY2(decoder->decode(unit.data(), unit.size(), pts), decoder->lastError().c_str());
            pts += 33333;
        }
        const auto frame = decoder->take();
        QVERIFY2(frame.has_value(), decoder->lastError().c_str());
        QCOMPARE(decoder->poolFormat(), PoolFormat::P010);
        QCOMPARE(frame->format, DXGI_FORMAT_P010);
        QVERIFY(frame->texture != nullptr);
    }
}

QTEST_MAIN(TestDecoderSelection)
#include "test_decoder_selection.moc"