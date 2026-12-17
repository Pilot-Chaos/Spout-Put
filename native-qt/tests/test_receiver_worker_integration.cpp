#include <QtTest/QtTest>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <windows.h>

#include "versus/audio/opus_encoder.h"
#include "versus/receiver/receiver_worker.h"
#include "versus/receiver/viewer_session.h"

using versus::receiver::ReceiverWorker;
using versus::receiver::WorkerAccessUnit;
using versus::receiver::WorkerAccessUnitSource;
using versus::receiver::WorkerAudioOutput;
using versus::receiver::WorkerAudioPacket;
using versus::receiver::WorkerAudioSource;
using versus::receiver::WorkerConfig;
using versus::receiver::WorkerFrameSink;
using versus::receiver::WorkerState;
using versus::receiver::WorkerVideoFrame;

namespace {

// A source that hands out a fixed number of access units and then has nothing, like a pipeline
// waiting on a keyframe.
class FakeAccessUnitSource : public WorkerAccessUnitSource {
  public:
    explicit FakeAccessUnitSource(int frames) : remaining_(frames) {}

    bool next(WorkerAccessUnit &unit) override
    {
        if (remaining_ <= 0) {
            return false;
        }
        --remaining_;
        unit.bytes = {static_cast<std::uint8_t>('A' + (remaining_ % 26)),
                      std::uint8_t{0x00}, std::uint8_t{0x00}, std::uint8_t{0x01}};
        unit.ptsMicroseconds = remaining_ * 33333;
        return true;
    }

  private:
    int remaining_ = 0;
};

// Hands out the real access units of a fixture, in order, so the video path runs the actual decoder
// and unpack. HEVC needs one NAL per call (its decoder refuses a packet holding the whole stream),
// while H.264 and AV1 take the whole sample in one call.
class SampleAccessUnitSource : public WorkerAccessUnitSource {
  public:
    explicit SampleAccessUnitSource(std::vector<std::vector<std::uint8_t>> units)
        : units_(std::move(units)) {}

    bool next(WorkerAccessUnit &unit) override
    {
        if (next_ >= units_.size()) {
            return false;
        }
        unit.bytes = units_[next_];
        unit.ptsMicroseconds = static_cast<std::int64_t>(next_) * 33333;
        ++next_;
        return true;
    }

  private:
    std::vector<std::vector<std::uint8_t>> units_;
    std::size_t next_ = 0;
};

// The staged bundle ships the encoder next to the test executable: build/bin/ffmpeg/bin/ffmpeg.exe.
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
    if (WideCharToMultiByte(CP_UTF8, 0, exe.c_str(), -1, narrow, sizeof(narrow), nullptr, nullptr) ==
        0) {
        return {};
    }
    return narrow;
}

// One keyframe access unit at 320x180. H.264 codes macroblock-aligned, so the decoded texture is
// taller than 180 rows (192 here) and the visible crop is what proves the geometry path.
std::vector<std::uint8_t> runEncoder(const std::string &ffmpeg, int width, int height,
                                      int frames, const std::string &encoder,
                                      const std::string &format, int gop)
{
    std::string command = "\"" + ffmpeg + "\" -hide_banner -loglevel error -f lavfi -i "
                          "testsrc2=size=" +
                          std::to_string(width) + "x" + std::to_string(height) + ":rate=10:duration=" +
                          std::to_string(0.1 * frames) +
                          (frames == 1 ? " -frames:v 1" : std::string()) + " -g " +
                          std::to_string(gop) + " -slices 1 -c:v " + encoder +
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
        if (size == 0 || offset + size > ivf.size()) {
            break;
        }
        obus.insert(obus.end(), ivf.begin() + static_cast<std::ptrdiff_t>(offset),
                    ivf.begin() + static_cast<std::ptrdiff_t>(offset + size));
        offset += size;
    }
    return obus;
}

// One NAL per access unit: the HEVC decoder refuses a packet holding the whole Annex-B stream.
std::vector<std::vector<std::uint8_t>> annexbUnits(const std::vector<std::uint8_t> &stream)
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

std::vector<std::vector<std::uint8_t>> encodeSample(const std::string &ffmpeg, int width, int height,
                                                    versus::receiver::VideoCodec codec =
                                                        versus::receiver::VideoCodec::H264)
{
    switch (codec) {
        case versus::receiver::VideoCodec::AV1: {
            // AV1 needs more than one frame and a width this decoder accepts: a single-frame libaom
            // stream carries no decodable frame at all.
            const std::vector<std::uint8_t> ivf = runEncoder(ffmpeg, width, height, 5, "libaom-av1", "ivf", 1);
            const std::vector<std::uint8_t> obus = av1ObuPayload(ivf);
            return obus.empty() ? std::vector<std::vector<std::uint8_t>>{}
                                : std::vector<std::vector<std::uint8_t>>{obus};
        }
        case versus::receiver::VideoCodec::H265: {
            // libkvazaar refuses these widths, so the HEVC fixture comes from nvenc, whose GOP has to
            // be longer than its B-frame count.
            return annexbUnits(runEncoder(ffmpeg, width, height, 5, "hevc_nvenc", "hevc", 30));
        }
        case versus::receiver::VideoCodec::H264:
        default:
            return {runEncoder(ffmpeg, width, height, 1, "libopenh264", "h264", 1)};
    }
}

// Records the order the sink was asked to do things, which is what "the clear is last" is about.
class StubFrameSink : public WorkerFrameSink {
  public:
    bool submit(const WorkerVideoFrame &frame) override
    {
        operations.push_back("frame:" + std::to_string(frame.width) + "x" +
                             std::to_string(frame.height));
        lastFrame = frame;
        clearedFlag = false;
        return true;
    }

    void clear() override
    {
        operations.push_back("clear");
        clearedFlag = true;
    }

    [[nodiscard]] bool cleared() const override { return clearedFlag; }

    std::vector<std::string> operations;
    WorkerVideoFrame lastFrame;
    bool clearedFlag = false;
};

// A signalling port that records what the worker asked for and never touches a socket, so the
// session wiring is testable without a VDO.Ninja server.
class FakeSignaling final : public versus::receiver::ViewerSignalingPort {
  public:
    void setCallbacks(Callbacks callbacks) override { callbacks_ = std::move(callbacks); }
    bool connect(const std::string &server) override
    {
        calls.push_back("connect:" + server);
        return true;
    }
    void disconnect() override { calls.push_back("disconnect"); }
    bool joinRoom(const versus::receiver::ViewerConfig &config) override
    {
        calls.push_back("join:" + config.room);
        return true;
    }
    bool requestStream(const std::string &streamId) override
    {
        calls.push_back("play:" + streamId);
        return true;
    }
    bool sendAnswer(const std::string &, const std::string &, const std::string &) override
    {
        calls.push_back("answer");
        return true;
    }
    bool sendCandidate(const std::string &, const std::string &, const std::string &, const std::string &,
                       int) override
    {
        return true;
    }
    std::string plannedPlayId(const std::string &streamId) const override { return streamId; }

    std::vector<std::string> calls;

  private:
    Callbacks callbacks_;
};

// Drives one packed frame through the whole video path (decode -> crop -> unpack -> sink) and hands
// back everything the slot asserts, so the worker and its sink can die with the call.
struct FixtureResult {
    bool published = false;
    std::uint8_t alpha = 0;      // top-left BGRA alpha of the published frame
    std::uint8_t blue = 0;       // top-left colour, so "full width" can be checked as real pixels
    std::string error;
    WorkerVideoFrame frame;
    int packedWidth = 0;
    int packedHeight = 0;
    int displayWidth = 0;
    int displayHeight = 0;
    int codedWidth = 0;
    int codedHeight = 0;
    int ringIndex = 0;
    std::vector<std::string> operations;
    bool clearedLast = false;
};

// Copies the top-left texel of a published frame back to the CPU. The worker device is the one the
// texture lives on, so the copy needs nothing but a staging texture.
void readTextureTopLeft(ID3D11Device *device, ID3D11Texture2D *texture, FixtureResult &result)
{
    if (device == nullptr || texture == nullptr) {
        return;
    }
    D3D11_TEXTURE2D_DESC description{};
    texture->GetDesc(&description);
    description.Usage = D3D11_USAGE_STAGING;
    description.BindFlags = 0;
    description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    description.MiscFlags = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&description, nullptr, staging.GetAddressOf()))) {
        return;
    }
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    device->GetImmediateContext(context.GetAddressOf());
    context->CopyResource(staging.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        const auto *pixels = static_cast<const std::uint8_t *>(mapped.pData);
        result.blue = pixels[0];
        result.alpha = pixels[3];
        context->Unmap(staging.Get(), 0);
    }
}


FixtureResult decodeFixture(const std::string &ffmpeg, int packedWidth, int packedHeight,
                            int displayWidth, int displayHeight, bool packedAlpha = true,
                            versus::receiver::VideoCodec codec =
                                versus::receiver::VideoCodec::H264)
{
    FixtureResult result;
    std::vector<std::vector<std::uint8_t>> sample = encodeSample(ffmpeg, packedWidth, packedHeight, codec);
    if (sample.empty() || sample.front().empty()) {
        result.error = std::string("the ") + versus::receiver::videoCodecName(codec) +
                       " fixture could not be encoded";
        return result;
    }

    ReceiverWorker worker;
    std::string error;
    if (!worker.initialize(&error)) {
        result.error = error;
        return result;
    }

    auto sink = std::make_unique<StubFrameSink>();
    StubFrameSink *sinkRaw = sink.get();
    worker.setAccessUnitSource(std::make_unique<SampleAccessUnitSource>(sample));
    worker.setFrameSink(std::move(sink));

    WorkerConfig config;
    config.streamId = "stream-a";
    config.codec = codec;
    config.packedAlpha = packedAlpha;
    config.announcedPackedWidth = packedWidth;
    config.announcedPackedHeight = packedHeight;
    config.announcedDisplayWidth = displayWidth;
    config.announcedDisplayHeight = displayHeight;
    if (!worker.start(config, &error)) {
        result.error = error;
        return result;
    }

    // One pump tick delivers one access unit, and a HEVC fixture arrives as several (parameter sets,
    // then the slice), so the harness ticks until a frame lands or the source is spent. A card that
    // failed says so and stops; that is the difference between "not yet" and "never".
    for (int tick = 0; tick < 64 && !result.published; ++tick) {
        if (worker.pump(1000)) {
            result.published = true;
            break;
        }
        if (worker.state() == WorkerState::Failed || worker.framesFetched() >= sample.size()) {
            break;
        }
    }
    result.error = worker.videoError();
    result.frame = sinkRaw->lastFrame;
    result.packedWidth = worker.packedWidth();
    result.packedHeight = worker.packedHeight();
    result.displayWidth = worker.displayWidth();
    result.displayHeight = worker.displayHeight();
    result.codedWidth = worker.codedWidth();
    result.codedHeight = worker.codedHeight();
    result.ringIndex = worker.ringIndex();
    // The opaque case is only proven when the texture's alpha is actually opaque: an all-zero alpha
    // channel would composite as fully transparent in Streamlabs and look like a missing frame.
    if (result.frame.texture != nullptr) {
        readTextureTopLeft(worker.device(), result.frame.texture, result);
    }
    worker.stop();
    result.operations = sinkRaw->operations;
    result.clearedLast = !result.operations.empty() && result.operations.back() == "clear";
    return result;
}

// Records what the worker submitted and applies gain/mute exactly as AudioRenderer does. A worker
// that forgot to forward set_mute therefore fails the zeros assertion: the test does not invent it.
class RecordingAudioOutput final : public WorkerAudioOutput {
  public:
    bool open(const std::string &deviceId) override
    {
        deviceIds.push_back(deviceId);
        ++openCount;
        return true;
    }

    void submit(const float *samples, std::size_t frames) override
    {
        const float gain = muted ? 0.0f : std::clamp(volumePercent / 100.0f, 0.0f, 1.0f);
        std::vector<float> block(samples, samples + (frames * 2));
        for (float &sample : block) {
            sample *= gain;
        }
        blocks.push_back(std::move(block));
        totalFrames += frames;
    }

    void setVolumePercent(float percent) override
    {
        volumePercent = percent;
        volumes.push_back(percent);
    }

    void setMuted(bool value) override
    {
        muted = value;
        mutes.push_back(value);
    }

    [[nodiscard]] double levelRms() const override
    {
        if (blocks.empty()) {
            return 0.0;
        }
        const std::vector<float> &block = blocks.back();
        double sum = 0.0;
        for (const float sample : block) {
            sum += static_cast<double>(sample) * static_cast<double>(sample);
        }
        return std::sqrt(sum / static_cast<double>(block.size()));
    }

    void close() override { ++closeCount; }

    std::vector<std::string> deviceIds;
    std::vector<std::vector<float>> blocks;
    std::vector<float> volumes;
    std::vector<bool> mutes;
    float volumePercent = 100.0f;
    bool muted = false;
    std::size_t totalFrames = 0;
    int openCount = 0;
    int closeCount = 0;
};

// The injected audio source: the same shape the RTP queue has, so the worker's decode and submit path
// runs without a peer connection.
class ScriptedAudioSource final : public WorkerAudioSource {
  public:
    explicit ScriptedAudioSource(std::vector<WorkerAudioPacket> packets)
        : packets_(std::move(packets))
    {
    }

    bool next(WorkerAudioPacket &packet) override
    {
        if (next_ >= packets_.size()) {
            return false;
        }
        packet = std::move(packets_[next_++]);
        return true;
    }

  private:
    std::vector<WorkerAudioPacket> packets_;
    std::size_t next_ = 0;
};

// Encodes a 1 kHz tone with the shipped encoder: 10 ms packets, 480 frames each, on the encoder's own
// timeline. This is the packet VDO.Ninja would deliver.
std::vector<WorkerAudioPacket> encodeOpusPackets(std::size_t frames)
{
    versus::audio::OpusEncoder encoder;
    versus::audio::AudioEncoderConfig config;
    config.sampleRate = 48000;
    config.channels = 2;
    if (!encoder.initialize(config)) {
        return {};
    }

    std::vector<WorkerAudioPacket> packets;
    encoder.setPacketCallback([&packets](const versus::audio::EncodedAudioPacket &encoded) {
        WorkerAudioPacket packet;
        packet.opus = encoded.data;
        packet.ptsMicroseconds = encoded.pts / 10;  // 100 ns -> us
        packets.push_back(std::move(packet));
    });

    std::vector<float> tone(frames * 2);
    for (std::size_t frame = 0; frame < frames; ++frame) {
        const float value =
            0.4f * std::sin(6.2831853f * 1000.0f * static_cast<float>(frame) / 48000.0f);
        tone[frame * 2] = value;
        tone[frame * 2 + 1] = value;
    }
    if (!encoder.encode(tone, 48000, 2, 0)) {
        return {};
    }
    return packets;
}

double blockRms(const std::vector<float> &block)
{
    if (block.empty()) {
        return 0.0;
    }
    double sum = 0.0;
    for (const float sample : block) {
        sum += static_cast<double>(sample) * static_cast<double>(sample);
    }
    return std::sqrt(sum / static_cast<double>(block.size()));
}

}  // namespace

class TestReceiverWorkerIntegration : public QObject {
    Q_OBJECT

  private slots:
    void ownsOneDeviceWithMultithreadProtection();
    void ringHasThreeTexturesAndReuseDistanceThree();
    void aFrameReachesTheSinkAndClearIsLast();
    void cropsCodedPaddingBeforeUnpack();
    void lowResolutionSbsEdgeStaysConsistent();
    void rejectsAnAnnouncementThatIsNotTwoWByH();
    void opaqueFrameIsWideAsTheAnnouncedFrame();
    void firstFrameTimeoutNamesFailed();
    void setAudioAndBufferAreClamped();
    void openVideoPathOwnsAStartedSession();
    void decodesEncodedOpusIntoTheAudioOutput();
    void muteProducesZeros();
    void lossConcealsThenNextPacketUsesFec();
    void tailLossIsConcealedWhenNoPacketFollows();
    void testTonePlaysThroughTheSamePath();
    void setAudioChangesReachTheOutput();
    void captureWindowHasTheFlagsStreamlabsRequires();
    void av1SbsDecodesThroughTheWorker();
    void hevcSbsDecodesThroughTheWorker();
    void opaqueCodecsPublishOpaqueAlpha();
    void refusesGeometryBeyondTheCodecLimit_data();
    void refusesGeometryBeyondTheCodecLimit();
};

void TestReceiverWorkerIntegration::ownsOneDeviceWithMultithreadProtection()
{
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    QVERIFY2(worker.device() != nullptr, "the worker owns no D3D11 device");
    QVERIFY2(worker.multithreadProtected(),
             "ID3D11Multithread protection is off, so the sender thread and the unpack would race "
             "on one immediate context");

    // A second call is a no-op that keeps the same device, never a second device.
    ID3D11Device *first = worker.device();
    QVERIFY(worker.initialize(&error));
    QCOMPARE(worker.device(), first);
}

void TestReceiverWorkerIntegration::ringHasThreeTexturesAndReuseDistanceThree()
{
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    QCOMPARE(worker.ringSize(), ReceiverWorker::kRingSize);
    QVERIFY(worker.ringSize() >= 3);
    QCOMPARE(worker.ringReuseDistance(), 3);
    for (int index = 0; index < worker.ringSize(); ++index) {
        QVERIFY2(worker.ringTexture(index) != nullptr, qPrintable(QString::number(index)));
    }
    QVERIFY(worker.ringTexture(worker.ringSize()) == nullptr);
}

void TestReceiverWorkerIntegration::aFrameReachesTheSinkAndClearIsLast()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }

    // 1280x720 SBS: the packed frame is 2560x720, so the displayed picture is 1280x720 - exactly the
    // resolution the sender client selected.
    const FixtureResult result = decodeFixture(ffmpeg, 2560, 720, 1280, 720);
    QVERIFY2(result.published, result.error.c_str());
    QCOMPARE(result.frame.width, 1280);
    QCOMPARE(result.frame.height, 720);
    QCOMPARE(result.frame.packedWidth, 2560);
    QCOMPARE(result.frame.packedHeight, 720);
    QCOMPARE(result.displayWidth, 1280);
    QCOMPARE(result.displayHeight, 720);
    QCOMPARE(result.codedWidth, 2560);
    QCOMPARE(result.codedHeight, 720);  // 720 is macroblock-aligned, so nothing to crop here
    QCOMPARE(result.ringIndex, 1);
    QVERIFY(result.clearedLast);
}

void TestReceiverWorkerIntegration::cropsCodedPaddingBeforeUnpack()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }

    // 1920x1080 SBS: packed 3840x1080, but H.264 codes 1080 rows as 1088. The padding is a texture
    // property and must be cropped, never adopted as packed height.
    const FixtureResult result = decodeFixture(ffmpeg, 3840, 1080, 1920, 1080);
    QVERIFY2(result.published, result.error.c_str());
    QCOMPARE(result.frame.width, 1920);
    QCOMPARE(result.frame.height, 1080);
    QCOMPARE(result.frame.packedHeight, 1080);
    QCOMPARE(result.packedHeight, 1080);
    QCOMPARE(result.codedWidth, 3840);
    QVERIFY2(result.codedHeight > 1080,
             qPrintable(QStringLiteral("expected a padded coded height, got %1")
                            .arg(result.codedHeight)));
    QVERIFY(result.clearedLast);
}

void TestReceiverWorkerIntegration::lowResolutionSbsEdgeStaysConsistent()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }

    // The low-res edge: packed 320x90, displayed 160x90. The height is shared, only the width halves.
    const FixtureResult result = decodeFixture(ffmpeg, 320, 90, 160, 90);
    QVERIFY2(result.published, result.error.c_str());
    QCOMPARE(result.frame.width, 160);
    QCOMPARE(result.frame.height, 90);
    QCOMPARE(result.packedWidth, 320);
    QCOMPARE(result.packedHeight, 90);
    QCOMPARE(result.displayWidth, 160);
    QCOMPARE(result.displayHeight, 90);
    QVERIFY(result.codedHeight >= 90);  // 90 rows code as 96, cropped back to 90
    QVERIFY(result.clearedLast);
}

void TestReceiverWorkerIntegration::rejectsAnAnnouncementThatIsNotTwoWByH()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }

    // The 2W x 2H reading (packed 320x180, display 160x90) is not this wire format: the packed height
    // must equal the displayed height, so the frame is refused by name instead of half-published.
    const FixtureResult result = decodeFixture(ffmpeg, 320, 180, 160, 90);
    QVERIFY(!result.published);
    QVERIFY2(result.error.find("not 2W x H") != std::string::npos, result.error.c_str());
    // No frame reached the sink: the only operation recorded is stop()'s clear.
    QVERIFY(result.frame.texture == nullptr);
    QCOMPARE(result.operations.size(), std::size_t{1});
    QCOMPARE(result.operations.back(), std::string("clear"));
}
void TestReceiverWorkerIntegration::opaqueFrameIsWideAsTheAnnouncedFrame()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }

    // Opaque: the packed frame IS the picture, so W x H in and W x H out. The old split=1.0 workaround
    // clamped the colour read to width-2 and lost the last column; a copy has no split at all.
    for (const auto &size : {std::pair<int, int>{1280, 720}, std::pair<int, int>{1920, 1080}}) {
        const FixtureResult result = decodeFixture(ffmpeg, size.first, size.second, size.first,
                                                   size.second, /*packedAlpha=*/false);
        QVERIFY2(result.published, result.error.c_str());
        QCOMPARE(result.frame.width, size.first);
        QCOMPARE(result.frame.height, size.second);
        QCOMPARE(result.frame.packedWidth, size.first);
        QCOMPARE(result.frame.packedHeight, size.second);
        QCOMPARE(result.displayWidth, size.first);
        QCOMPARE(result.displayHeight, size.second);
        QVERIFY(result.clearedLast);
    }
}
void TestReceiverWorkerIntegration::av1SbsDecodesThroughTheWorker()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }

    // 1280x720 SBS from real AV1 access units: the packed frame is 2560x720, the picture 1280x720.
    // A skip here is only ever the driver's own words, never an assumption about the platform.
    const FixtureResult result =
        decodeFixture(ffmpeg, 2560, 720, 1280, 720, true, versus::receiver::VideoCodec::AV1);
    if (!result.published && result.error.find("fixture could not be encoded") != std::string::npos) {
        QSKIP(qPrintable(QString::fromStdString(result.error)));
    }
    QVERIFY2(result.published, result.error.c_str());
    QCOMPARE(result.frame.width, 1280);
    QCOMPARE(result.frame.height, 720);
    QCOMPARE(result.frame.packedWidth, 2560);
    QCOMPARE(result.frame.packedHeight, 720);
    QCOMPARE(result.displayWidth, 1280);
    QCOMPARE(result.displayHeight, 720);
    QVERIFY2(result.codedWidth >= 2560 && result.codedHeight >= 720,
             qPrintable(QStringLiteral("coded %1x%2").arg(result.codedWidth).arg(result.codedHeight)));
    QVERIFY(result.frame.texture != nullptr);
    QVERIFY(result.clearedLast);
    qInfo("AV1 worker SBS: coded %dx%d -> %dx%d BGRA", result.codedWidth, result.codedHeight,
          result.frame.width, result.frame.height);
}

void TestReceiverWorkerIntegration::hevcSbsDecodesThroughTheWorker()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }

    // HEVC codes 720 rows exactly but pads the width to its alignment, so the coded size is wider than
    // 2560 and the visible crop is what keeps the published picture at 1280x720.
    const FixtureResult result =
        decodeFixture(ffmpeg, 2560, 720, 1280, 720, true, versus::receiver::VideoCodec::H265);
    if (!result.published && result.error.find("fixture could not be encoded") != std::string::npos) {
        QSKIP(qPrintable(QString::fromStdString(result.error)));
    }
    QVERIFY2(result.published, result.error.c_str());
    QCOMPARE(result.frame.width, 1280);
    QCOMPARE(result.frame.height, 720);
    QCOMPARE(result.frame.packedWidth, 2560);
    QCOMPARE(result.frame.packedHeight, 720);
    QVERIFY2(result.codedWidth >= 2560 && result.codedHeight >= 720,
             qPrintable(QStringLiteral("coded %1x%2").arg(result.codedWidth).arg(result.codedHeight)));
    QVERIFY(result.frame.texture != nullptr);
    QVERIFY(result.clearedLast);
    qInfo("HEVC worker SBS: coded %dx%d -> %dx%d BGRA", result.codedWidth, result.codedHeight,
          result.frame.width, result.frame.height);
}

void TestReceiverWorkerIntegration::opaqueCodecsPublishOpaqueAlpha()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }

    // Opaque W x H through the pass-through: AV1 and HEVC both publish the full 1280x720 picture and
    // the alpha channel must be 255 all over, or Streamlabs composites it as transparent.
    const versus::receiver::VideoCodec codecs[] = {versus::receiver::VideoCodec::AV1,
                                                   versus::receiver::VideoCodec::H265};
    for (const auto codec : codecs) {
        const FixtureResult result = decodeFixture(ffmpeg, 1280, 720, 1280, 720, false, codec);
        if (!result.published && result.error.find("fixture could not be encoded") != std::string::npos) {
            QSKIP(qPrintable(QString::fromStdString(result.error)));
        }
        QVERIFY2(result.published, result.error.c_str());
        QCOMPARE(result.frame.width, 1280);
        QCOMPARE(result.frame.height, 720);
        QCOMPARE(result.frame.packedWidth, 1280);
        QCOMPARE(result.frame.packedHeight, 720);
        QCOMPARE(result.displayWidth, 1280);
        QCOMPARE(result.displayHeight, 720);
        QCOMPARE(int(result.alpha), 255);
        QVERIFY2(result.frame.texture != nullptr, "an opaque frame must still carry a texture");
        QVERIFY(result.clearedLast);
        qInfo("%s worker opaque: %dx%d BGRA alpha %d",
              versus::receiver::videoCodecName(codec), result.frame.width, result.frame.height,
              int(result.alpha));
    }
}

void TestReceiverWorkerIntegration::refusesGeometryBeyondTheCodecLimit_data()
{
    QTest::addColumn<int>("codec");
    QTest::addColumn<int>("packedWidth");
    QTest::addColumn<int>("packedHeight");
    QTest::addColumn<int>("displayWidth");
    QTest::addColumn<int>("displayHeight");
    QTest::addColumn<bool>("accepted");

    const int h264 = int(versus::receiver::VideoCodec::H264);
    const int hevc = int(versus::receiver::VideoCodec::H265);
    const int av1 = int(versus::receiver::VideoCodec::AV1);

    // Refused: every H.264 level stops at 4096 per axis, so these packed SBS frames cannot exist on a
    // sending machine at all.
    QTest::newRow("h264-5120x1440") << h264 << 5120 << 1440 << 2560 << 1440 << false;
    QTest::newRow("h264-7680x2160") << h264 << 7680 << 2160 << 3840 << 2160 << false;
    // Accepted: ordinary send resolutions, including portrait and the low-res edge.
    QTest::newRow("h264-3840x1080") << h264 << 3840 << 1080 << 1920 << 1080 << true;
    QTest::newRow("h264-2160x1920") << h264 << 2160 << 1920 << 1080 << 1920 << true;
    QTest::newRow("h264-1440x1280") << h264 << 1440 << 1280 << 720 << 1280 << true;
    // HEVC and AV1 reach 8192, so the same frames are fine for them.
    QTest::newRow("hevc-5120x1440") << hevc << 5120 << 1440 << 2560 << 1440 << true;
    QTest::newRow("hevc-7680x2160") << hevc << 7680 << 2160 << 3840 << 2160 << true;
    QTest::newRow("av1-5120x1440") << av1 << 5120 << 1440 << 2560 << 1440 << true;
    QTest::newRow("av1-7680x2160") << av1 << 7680 << 2160 << 3840 << 2160 << true;
    // The layout check still runs first: a 2W x 2H announcement is refused for every codec.
    QTest::newRow("sbs-not-2w") << hevc << 320 << 180 << 160 << 90 << false;
    QTest::newRow("opaque-not-w") << av1 << 1280 << 720 << 1280 << 1080 << false;
}

void TestReceiverWorkerIntegration::refusesGeometryBeyondTheCodecLimit()
{
    QFETCH(int, codec);
    QFETCH(int, packedWidth);
    QFETCH(int, packedHeight);
    QFETCH(int, displayWidth);
    QFETCH(int, displayHeight);
    QFETCH(bool, accepted);

    const auto videoCodec = static_cast<versus::receiver::VideoCodec>(codec);
    const bool packedAlpha = packedWidth == 2 * displayWidth;
    const std::string refusal = ReceiverWorker::geometryRefusal(
        videoCodec, packedWidth, packedHeight, displayWidth, displayHeight, packedAlpha);
    if (accepted) {
        QVERIFY2(refusal.empty(), refusal.c_str());
        return;
    }
    QVERIFY2(!refusal.empty(), "an impossible geometry must be refused");
    // A layout error names the geometry; a size error must also tell the sending party what to do.
    const bool sizeRefusal = packedWidth > 4096 || packedHeight > 4096;
    if (!sizeRefusal) {
        QVERIFY2(refusal.find("is not") != std::string::npos, refusal.c_str());
        return;
    }
    QVERIFY2(refusal.find("lower its resolution") != std::string::npos, refusal.c_str());
    QVERIFY2(refusal.find("turn packing off") != std::string::npos, refusal.c_str());
    QVERIFY2(refusal.find("HEVC/AV1") != std::string::npos, refusal.c_str());
    qInfo("refused %s %dx%d: %s", versus::receiver::videoCodecName(videoCodec), packedWidth,
          packedHeight, refusal.c_str());
}
void TestReceiverWorkerIntegration::firstFrameTimeoutNamesFailed()
{
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());

    // A source that never delivers: the starting card must fail by name instead of sitting on
    // "Connecting" forever.
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(0));
    worker.setFrameSink(std::make_unique<StubFrameSink>());

    WorkerConfig config;
    QVERIFY(worker.start(config, &error));
    QVERIFY(!worker.pump(1000));
    QCOMPARE(worker.state(), WorkerState::Starting);

    QVERIFY(!worker.pump(1000 + ReceiverWorker::kFirstFrameTimeoutMs));
    QCOMPARE(worker.state(), WorkerState::Failed);
    QCOMPARE(worker.stateName(), std::string("failed"));
    QVERIFY2(worker.stateDetail().find("first frame") != std::string::npos,
             worker.stateDetail().c_str());
}

void TestReceiverWorkerIntegration::setAudioAndBufferAreClamped()
{
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    WorkerConfig config;
    QVERIFY(worker.start(config, &error));

    worker.setAudio("{0.0.0.00000000}.{device}", 140, true);
    QCOMPARE(worker.config().volume, 100);
    QVERIFY(worker.config().mute);
    worker.setBuffer(900);
    QCOMPARE(worker.config().bufferMs, 250);
    worker.setBuffer(-5);
    QCOMPARE(worker.config().bufferMs, 0);
}

void TestReceiverWorkerIntegration::openVideoPathOwnsAStartedSession()
{
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());

    auto port = std::make_unique<FakeSignaling>();
    FakeSignaling *portRaw = port.get();
    worker.setSignalingPort(std::move(port));

    WorkerConfig config;
    config.streamId = "abc123";
    config.room = "myroom";
    config.senderName = "SpoutPutTestSession";
    QVERIFY2(worker.openVideoPath(config, &error), error.c_str());
    QVERIFY(worker.videoPathOpen());

    // The worker owns the session and drove connect -> join -> play through the injected port.
    QVERIFY(worker.session() != nullptr);
    QCOMPARE(portRaw->calls.size(), std::size_t{3});
    QCOMPARE(portRaw->calls[0], std::string("connect:wss://wss.vdo.ninja"));
    QCOMPARE(portRaw->calls[1], std::string("join:myroom"));
    QCOMPARE(portRaw->calls[2], std::string("play:abc123"));
    // No offer yet, so the card is waiting, not live and not failed.
    QCOMPARE(worker.session()->state(), versus::receiver::ViewerState::WaitingOffer);

    worker.closeVideoPath();
    QVERIFY(!worker.videoPathOpen());
}

void TestReceiverWorkerIntegration::decodesEncodedOpusIntoTheAudioOutput()
{
    const auto packets = encodeOpusPackets(960);  // two 10 ms packets
    QCOMPARE(packets.size(), std::size_t{2});

    ReceiverWorker worker;
    auto output = std::make_unique<RecordingAudioOutput>();
    RecordingAudioOutput *recorder = output.get();
    worker.setAudioOutput(std::move(output));
    worker.setAudioSource(std::make_unique<ScriptedAudioSource>(packets));

    WorkerConfig config;
    config.streamId = "stream-a";
    config.senderName = "Guest 1";
    config.card = 1;
    std::string error;
    QVERIFY2(worker.openAudioPath(config, &error), error.c_str());
    QVERIFY(worker.audioPathOpen());

    QVERIFY(worker.pumpAudio());
    QVERIFY(worker.pumpAudio());

    QCOMPARE(worker.audioFramesSubmitted(), std::uint64_t{960});
    QCOMPARE(recorder->totalFrames, std::size_t{960});
    QCOMPARE(recorder->blocks.size(), std::size_t{2});
    QCOMPARE(recorder->blocks.back().size(), std::size_t{480 * 2});  // 10 ms stereo
    QVERIFY2(blockRms(recorder->blocks.back()) > 0.01, "the decoded tone reached the output silent");
    QVERIFY2(worker.stats().audioLevelRms > 0.01, "stats report silence after a decoded tone");
    QCOMPARE(worker.audioError(), std::string());
    worker.stop();
}

void TestReceiverWorkerIntegration::muteProducesZeros()
{
    const auto packets = encodeOpusPackets(1440);  // three 10 ms packets
    QCOMPARE(packets.size(), std::size_t{3});

    ReceiverWorker worker;
    auto output = std::make_unique<RecordingAudioOutput>();
    RecordingAudioOutput *recorder = output.get();
    worker.setAudioOutput(std::move(output));
    worker.setAudioSource(std::make_unique<ScriptedAudioSource>(packets));

    WorkerConfig config;
    config.streamId = "stream-a";
    config.senderName = "Guest 1";
    std::string error;
    QVERIFY2(worker.openAudioPath(config, &error), error.c_str());
    QVERIFY(worker.pumpAudio());
    QVERIFY(blockRms(recorder->blocks.back()) > 0.01);

    worker.setAudio("", 100, true);
    QVERIFY(recorder->mutes.back());
    QVERIFY(worker.pumpAudio());

    QCOMPARE(recorder->blocks.size(), std::size_t{2});
    QCOMPARE(blockRms(recorder->blocks.back()), 0.0);
    QVERIFY2(worker.stats().audioLevelRms < 0.01, "stats still report a level while muted");
    worker.stop();
}

void TestReceiverWorkerIntegration::lossConcealsThenNextPacketUsesFec()
{
    const auto packets = encodeOpusPackets(960);
    QCOMPARE(packets.size(), std::size_t{2});

    std::vector<WorkerAudioPacket> scripted;
    scripted.push_back(packets[0]);
    WorkerAudioPacket lost;
    lost.lost = true;
    lost.ptsMicroseconds = 10000;
    scripted.push_back(lost);
    scripted.push_back(packets[1]);

    ReceiverWorker worker;
    auto output = std::make_unique<RecordingAudioOutput>();
    RecordingAudioOutput *recorder = output.get();
    worker.setAudioOutput(std::move(output));
    worker.setAudioSource(std::make_unique<ScriptedAudioSource>(scripted));

    WorkerConfig config;
    config.streamId = "stream-a";
    config.senderName = "Guest 1";
    std::string error;
    QVERIFY2(worker.openAudioPath(config, &error), error.c_str());

    QVERIFY(worker.pumpAudio());  // packet
    QVERIFY(worker.pumpAudio());  // PLC conceals the lost frame and keeps the 10 ms cadence
    QVERIFY(worker.pumpAudio());  // the next packet: one FEC recovery attempt, then its own audio

    // The agreed ordering: PLC for the lost frame, then FEC exactly once on the packet after it. The
    // FEC call reconstructs the very frame PLC just concealed, so this costs one duplicated 10 ms
    // frame per loss - kept deliberately, because a stream whose encoder carries LBRR recovers real
    // audio there and the contract asks for the attempt.
    QCOMPARE(worker.audioFecDecodes(), std::uint64_t{1});
    QCOMPARE(worker.audioConcealedFrames(), std::uint64_t{480});
    QCOMPARE(worker.audioFramesSubmitted(), std::uint64_t{1920});
    QCOMPARE(recorder->blocks.size(), std::size_t{4});
    for (const auto &block : recorder->blocks) {
        QCOMPARE(block.size(), std::size_t{480 * 2});
    }
    worker.stop();
}

void TestReceiverWorkerIntegration::tailLossIsConcealedWhenNoPacketFollows()
{
    const auto packets = encodeOpusPackets(480);  // one 10 ms packet
    QCOMPARE(packets.size(), std::size_t{1});

    std::vector<WorkerAudioPacket> scripted;
    scripted.push_back(packets[0]);
    WorkerAudioPacket lost;
    lost.lost = true;
    lost.ptsMicroseconds = 10000;
    scripted.push_back(lost);

    ReceiverWorker worker;
    auto output = std::make_unique<RecordingAudioOutput>();
    RecordingAudioOutput *recorder = output.get();
    worker.setAudioOutput(std::move(output));
    worker.setAudioSource(std::make_unique<ScriptedAudioSource>(scripted));

    WorkerConfig config;
    config.streamId = "stream-a";
    config.senderName = "Guest 1";
    std::string error;
    QVERIFY2(worker.openAudioPath(config, &error), error.c_str());

    QVERIFY(worker.pumpAudio());   // packet
    QVERIFY(worker.pumpAudio());   // nothing follows, so PLC alone covers the gap
    QVERIFY(!worker.pumpAudio());  // the source is drained

    QCOMPARE(worker.audioConcealedFrames(), std::uint64_t{480});
    QCOMPARE(worker.audioFecDecodes(), std::uint64_t{0});
    QCOMPARE(worker.audioFramesSubmitted(), std::uint64_t{960});
    QCOMPARE(recorder->blocks.size(), std::size_t{2});
    worker.stop();
}

void TestReceiverWorkerIntegration::testTonePlaysThroughTheSamePath()
{
    ReceiverWorker worker;
    auto output = std::make_unique<RecordingAudioOutput>();
    RecordingAudioOutput *recorder = output.get();
    worker.setAudioOutput(std::move(output));

    WorkerConfig config;
    config.streamId = "stream-a";
    config.senderName = "Tone";
    config.testTone = true;
    config.card = 2;
    std::string error;
    QVERIFY2(worker.openAudioPath(config, &error), error.c_str());

    QVERIFY(worker.pumpAudio());
    QVERIFY(worker.pumpAudio());
    QVERIFY(worker.pumpAudio());
    QCOMPARE(worker.audioFramesSubmitted(), std::uint64_t{1440});
    QCOMPARE(recorder->blocks.back().size(), std::size_t{480 * 2});
    QVERIFY2(blockRms(recorder->blocks.back()) > 0.1, "the test tone is silent");

    // The tone goes through the same gain/mute path as decoded audio.
    worker.setAudio("", 100, true);
    QVERIFY(worker.pumpAudio());
    QCOMPARE(blockRms(recorder->blocks.back()), 0.0);
    worker.stop();
}

void TestReceiverWorkerIntegration::setAudioChangesReachTheOutput()
{
    ReceiverWorker worker;
    auto output = std::make_unique<RecordingAudioOutput>();
    RecordingAudioOutput *recorder = output.get();
    worker.setAudioOutput(std::move(output));

    WorkerConfig config;
    config.streamId = "stream-a";
    config.senderName = "Guest 1";
    config.volume = 100;
    std::string error;
    QVERIFY2(worker.openAudioPath(config, &error), error.c_str());
    QCOMPARE(recorder->openCount, 1);
    QCOMPARE(recorder->volumes.back(), 100.0f);
    QVERIFY(!recorder->muted);

    worker.setAudio("{0.0.0.00000000}.{device-b}", 40, true);
    QCOMPARE(worker.config().volume, 40);
    QVERIFY(worker.config().mute);
    QCOMPARE(recorder->volumePercent, 40.0f);
    QVERIFY(recorder->muted);

    // A device change reopens the renderer on the new endpoint.
    QCOMPARE(recorder->openCount, 2);
    QCOMPARE(recorder->deviceIds.back(), std::string("{0.0.0.00000000}.{device-b}"));
    worker.stop();
}

void TestReceiverWorkerIntegration::captureWindowHasTheFlagsStreamlabsRequires()
{
    ReceiverWorker worker;
    auto output = std::make_unique<RecordingAudioOutput>();
    worker.setAudioOutput(std::move(output));

    WorkerConfig config;
    config.streamId = "stream-a";
    config.senderName = "Guest Audio";
    config.card = 4;
    std::string error;
    QVERIFY2(worker.openAudioPath(config, &error), error.c_str());

    // Streamlabs lists EnumWindows results that are visible and are neither WS_CHILD nor
    // WS_EX_TOOLWINDOW, then captures that window's process tree.
    HWND window = static_cast<HWND>(worker.audioWindowHandle());
    QVERIFY(window != nullptr);
    QVERIFY(IsWindow(window));
    QVERIFY(IsWindowVisible(window));
    QCOMPARE(GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW, 0);
    QCOMPARE(GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD, 0);

    RECT client{};
    QVERIFY(GetClientRect(window, &client));
    QCOMPARE(client.right - client.left, 1L);
    QCOMPARE(client.bottom - client.top, 1L);
    RECT bounds{};
    QVERIFY(GetWindowRect(window, &bounds));
    QCOMPARE(bounds.left, -32000L);
    QCOMPARE(bounds.top, -32000L);

    QCOMPARE(FindWindowExW(nullptr, nullptr, L"SpoutPutReceiverAudio_4",
                           L"Spout Put Receiver \x2014 Guest Audio"),
             window);

    worker.stop();
    QVERIFY(FindWindowExW(nullptr, nullptr, L"SpoutPutReceiverAudio_4",
                          L"Spout Put Receiver \x2014 Guest Audio") == nullptr);
}

QTEST_GUILESS_MAIN(TestReceiverWorkerIntegration)
#include "test_receiver_worker_integration.moc"
