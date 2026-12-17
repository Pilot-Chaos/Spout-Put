#include <QtTest/QtTest>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <windows.h>

#include <rtc/description.hpp>
#include <rtc/peerconnection.hpp>
#include <rtc/track.hpp>

#include "versus/audio/opus_encoder.h"
#include "versus/receiver/receiver_worker.h"
#include "versus/receiver/viewer_session.h"

using versus::receiver::PackedAlphaLayout;
using versus::receiver::PackedAlphaMeta;
using versus::receiver::DecoderBackend;
using versus::receiver::DecodedFrame;
using versus::receiver::ReceiverWorker;
using versus::receiver::VideoCodec;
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

// AV1 is delivered as one temporal unit of OBUs per frame; IVF wraps each frame in a 12-byte
// header after a 32-byte file header.
std::vector<std::vector<std::uint8_t>> av1IvfUnits(const std::vector<std::uint8_t> &ivf)
{
    std::vector<std::vector<std::uint8_t>> units;
    std::size_t offset = 32;
    while (offset + 12 <= ivf.size()) {
        const std::size_t size = std::size_t(ivf[offset]) | (std::size_t(ivf[offset + 1]) << 8) |
                                 (std::size_t(ivf[offset + 2]) << 16) |
                                 (std::size_t(ivf[offset + 3]) << 24);
        offset += 12;
        if (size == 0 || offset + size > ivf.size()) {
            break;
        }
        units.emplace_back(ivf.begin() + static_cast<std::ptrdiff_t>(offset),
                           ivf.begin() + static_cast<std::ptrdiff_t>(offset + size));
        offset += size;
    }
    return units;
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
            // stream carries no decodable frame at all. Deliver one temporal unit per IVF frame,
            // matching Av1Depacketizer in production.
            const std::vector<std::uint8_t> ivf = runEncoder(ffmpeg, width, height, 5, "libaom-av1", "ivf", 1);
            return av1IvfUnits(ivf);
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

// A sink that refuses fatally, like SpoutVideoSink on a `_1` name collision, optionally after it has
// published N frames so the "already live" branch of the worker is reachable.
class FatalFrameSink : public WorkerFrameSink {
  public:
    explicit FatalFrameSink(int failAfter) : failAfter_(failAfter) {}

    bool submit(const WorkerVideoFrame &frame) override
    {
        if (published_ >= failAfter_) {
            ++refusals_;
            return false;
        }
        ++published_;
        lastFrame = frame;
        return true;
    }

    void clear() override {}
    [[nodiscard]] bool cleared() const override { return false; }

    [[nodiscard]] bool fatalError(std::string *detail) const override
    {
        if (refusals_ == 0) {
            return false;
        }
        if (detail != nullptr) {
            *detail = "Spout sender name rejected (name collision for \"SpoutPut: fatal\")";
        }
        return true;
    }

    [[nodiscard]] int published() const { return published_; }
    WorkerVideoFrame lastFrame;

  private:
    int failAfter_ = 0;
    int published_ = 0;
    int refusals_ = 0;
};

// A decoder that emits a scripted number of frames per access unit. A hardware decoder may buffer
// any number of B/P frames, so this is what makes the worker's multi-frame drain deterministic.
class ScriptedDecoder final : public versus::receiver::VideoDecoder {
  public:
    ScriptedDecoder(ID3D11Device *device, int width, int height, int framesPerUnit)
        : width_(width), height_(height), framesPerUnit_(framesPerUnit)
    {
        const std::vector<std::uint8_t> bytes(
            static_cast<std::size_t>(width) * static_cast<std::size_t>(height) +
                static_cast<std::size_t>(width) * static_cast<std::size_t>((height + 1) / 2),
            0);
        D3D11_TEXTURE2D_DESC description{};
        description.Width = static_cast<UINT>(width);
        description.Height = static_cast<UINT>(height);
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Format = DXGI_FORMAT_NV12;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = bytes.data();
        init.SysMemPitch = static_cast<UINT>(width);
        device->CreateTexture2D(&description, &init, texture_.GetAddressOf());
    }

    bool init(ID3D11Device *, VideoCodec, int, int) override { return texture_ != nullptr; }

    bool decode(const std::uint8_t *data, std::size_t size, std::int64_t ptsUs) override
    {
        if (failNext_) {
            failNext_ = false;
            return false;
        }
        if (data == nullptr || size == 0 || texture_ == nullptr) {
            return false;
        }
        if (decodeDelayMs_ > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(decodeDelayMs_));
        }
        pending_ = framesPerUnit_;
        ptsUs_ = ptsUs;
        return true;
    }

    std::optional<DecodedFrame> take() override
    {
        if (pending_ <= 0) {
            return std::nullopt;
        }
        --pending_;
        DecodedFrame frame;
        frame.texture = texture_.Get();
        frame.width = width_;
        frame.height = height_;
        frame.visibleWidth = visibleWidth_ > 0 ? visibleWidth_ : width_;
        frame.visibleHeight = visibleHeight_ > 0 ? visibleHeight_ : height_;
        frame.format = DXGI_FORMAT_NV12;
        frame.ptsUs = ptsUs_;
        frame.arraySlice = arraySlice_;
        return frame;
    }

    DecoderBackend backend() const override { return DecoderBackend::Ffmpeg; }
    std::string lastError() const override { return {}; }

    // The next access unit is refused outright, like a decoder that cannot decode the stream.
    void failNextUnit() { failNext_ = true; }

    // A decoder can report a texture array slice that is not part of the texture it handed back.
    void setArraySlice(int slice) { arraySlice_ = slice; }

    // Deterministic decode cost so the measured decode_ms path can be asserted without depending
    // on how fast the scripted decoder happens to run.
    void setDecodeDelayMs(int ms) { decodeDelayMs_ = ms; }

    // A decoder's visible picture can differ from its coded texture (conformance crop).
    void setVisibleSize(int width, int height)
    {
        visibleWidth_ = width;
        visibleHeight_ = height;
    }

  private:
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture_;
    int width_ = 0;
    int height_ = 0;
    int visibleWidth_ = 0;
    int visibleHeight_ = 0;
    int framesPerUnit_ = 0;
    int pending_ = 0;
    int decodeDelayMs_ = 0;
    std::int64_t ptsUs_ = 0;
    int arraySlice_ = 0;
    bool failNext_ = false;
};

// A decoder seam installed before the worker has a device, so the texture is created on the worker's
// device at the first decode. That models the state a failed unpacker init leaves behind: the decoder
// exists, the unpacker does not.
class LazyScriptedDecoder final : public versus::receiver::VideoDecoder {
  public:
    LazyScriptedDecoder(ReceiverWorker *worker, int width, int height)
        : worker_(worker), width_(width), height_(height)
    {
    }

    bool init(ID3D11Device *, VideoCodec, int, int) override { return true; }

    bool decode(const std::uint8_t *data, std::size_t size, std::int64_t ptsUs) override
    {
        if (data == nullptr || size == 0 || worker_ == nullptr) {
            return false;
        }
        if (texture_ == nullptr) {
            ID3D11Device *device = worker_->device();
            if (device == nullptr) {
                return false;
            }
            const std::vector<std::uint8_t> bytes(
                static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_) +
                    static_cast<std::size_t>(width_) *
                        static_cast<std::size_t>((height_ + 1) / 2),
                0);
            D3D11_TEXTURE2D_DESC description{};
            description.Width = static_cast<UINT>(width_);
            description.Height = static_cast<UINT>(height_);
            description.MipLevels = 1;
            description.ArraySize = 1;
            description.Format = DXGI_FORMAT_NV12;
            description.SampleDesc.Count = 1;
            description.Usage = D3D11_USAGE_DEFAULT;
            description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{};
            init.pSysMem = bytes.data();
            init.SysMemPitch = static_cast<UINT>(width_);
            if (FAILED(device->CreateTexture2D(&description, &init, texture_.GetAddressOf()))) {
                return false;
            }
        }
        pending_ = 1;
        ptsUs_ = ptsUs;
        return true;
    }

    std::optional<DecodedFrame> take() override
    {
        if (pending_ <= 0) {
            return std::nullopt;
        }
        --pending_;
        DecodedFrame frame;
        frame.texture = texture_.Get();
        frame.width = width_;
        frame.height = height_;
        frame.visibleWidth = width_;
        frame.visibleHeight = height_;
        frame.format = DXGI_FORMAT_NV12;
        frame.ptsUs = ptsUs_;
        return frame;
    }

    DecoderBackend backend() const override { return DecoderBackend::Ffmpeg; }
    std::string lastError() const override { return {}; }

  private:
    ReceiverWorker *worker_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture_;
    int width_ = 0;
    int height_ = 0;
    int pending_ = 0;
    std::int64_t ptsUs_ = 0;
};

// A decoder whose picture sits at a non-centred crop origin inside a larger coded texture. The luma
// plane is black outside the visible rectangle and bright inside it, so the published top-left pixel
// proves whether the crop origin was applied.
class CroppedDecoder final : public versus::receiver::VideoDecoder {
  public:
    CroppedDecoder(ID3D11Device *device, int codedWidth, int codedHeight, int cropLeft, int cropTop,
                   int visibleWidth, int visibleHeight)
        : codedWidth_(codedWidth)
        , codedHeight_(codedHeight)
        , cropLeft_(cropLeft)
        , cropTop_(cropTop)
        , visibleWidth_(visibleWidth)
        , visibleHeight_(visibleHeight)
    {
        std::vector<std::uint8_t> bytes(
            static_cast<std::size_t>(codedWidth) * static_cast<std::size_t>(codedHeight) +
                static_cast<std::size_t>(codedWidth) *
                    static_cast<std::size_t>((codedHeight + 1) / 2),
            0);
        for (int y = cropTop; y < cropTop + visibleHeight; ++y) {
            for (int x = cropLeft; x < cropLeft + visibleWidth; ++x) {
                bytes[static_cast<std::size_t>(y) * static_cast<std::size_t>(codedWidth) +
                      static_cast<std::size_t>(x)] = 0xC0;
            }
        }
        for (std::size_t i = static_cast<std::size_t>(codedWidth) * static_cast<std::size_t>(codedHeight);
             i < bytes.size(); ++i) {
            bytes[i] = 0x80;  // neutral chroma
        }
        D3D11_TEXTURE2D_DESC description{};
        description.Width = static_cast<UINT>(codedWidth);
        description.Height = static_cast<UINT>(codedHeight);
        description.MipLevels = 1;
        description.ArraySize = 1;
        description.Format = DXGI_FORMAT_NV12;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = bytes.data();
        init.SysMemPitch = static_cast<UINT>(codedWidth);
        device->CreateTexture2D(&description, &init, texture_.GetAddressOf());
    }

    bool init(ID3D11Device *, VideoCodec, int, int) override { return texture_ != nullptr; }
    bool decode(const std::uint8_t *data, std::size_t size, std::int64_t ptsUs) override
    {
        if (data == nullptr || size == 0 || texture_ == nullptr) {
            return false;
        }
        ptsUs_ = ptsUs;
        pending_ = 1;
        return true;
    }
    std::optional<DecodedFrame> take() override
    {
        if (pending_ <= 0) {
            return std::nullopt;
        }
        --pending_;
        DecodedFrame frame;
        frame.texture = texture_.Get();
        frame.width = codedWidth_;
        frame.height = codedHeight_;
        frame.visibleWidth = visibleWidth_;
        frame.visibleHeight = visibleHeight_;
        frame.cropLeft = cropLeft_;
        frame.cropTop = cropTop_;
        frame.format = DXGI_FORMAT_NV12;
        frame.ptsUs = ptsUs_;
        return frame;
    }
    DecoderBackend backend() const override { return DecoderBackend::Ffmpeg; }
    std::string lastError() const override { return {}; }

  private:
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture_;
    int codedWidth_ = 0;
    int codedHeight_ = 0;
    int cropLeft_ = 0;
    int cropTop_ = 0;
    int visibleWidth_ = 0;
    int visibleHeight_ = 0;
    int pending_ = 0;
    std::int64_t ptsUs_ = 0;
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
    void configureCredentials(const versus::receiver::ViewerConfig &config) override
    {
        // Applied before any id is derived, so the room password/salt reach the signalling port even
        // for a link that does not join a room.
        calls.push_back("credentials:" + config.room);
    }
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

    // Hand a real SDP offer to the session as if the publisher had sent it: the answer, the recvonly
    // tracks and their callbacks are the production path, only the socket is missing.
    void deliverOffer(const std::string &sdp)
    {
        if (callbacks_.onOffer) {
            callbacks_.onOffer("publisher-uuid", "session-1", sdp);
        }
    }

    // A transient signalling error from the WebSocket thread marks the session Failed.
    void deliverError(const std::string &reason)
    {
        if (callbacks_.onError) {
            callbacks_.onError(reason);
        }
    }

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
    std::uint64_t directSliceFrames = 0;
    std::uint64_t stagedSliceFrames = 0;
    std::vector<std::string> operations;
    bool clearedLast = false;
};

Microsoft::WRL::ComPtr<ID3D11Texture2D> makeBgraTexture(ID3D11Device *device, int width,
                                                         int height)
{
    D3D11_TEXTURE2D_DESC description{};
    description.Width = static_cast<UINT>(width);
    description.Height = static_cast<UINT>(height);
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    description.SampleDesc.Count = 1;
    description.Usage = D3D11_USAGE_DEFAULT;
    description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device->CreateTexture2D(&description, nullptr, texture.GetAddressOf()))) {
        return {};
    }
    return texture;
}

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
                                versus::receiver::VideoCodec::H264,
                            bool announceGeometry = true)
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
    if (announceGeometry) {
        config.announcedPackedWidth = packedWidth;
        config.announcedPackedHeight = packedHeight;
        config.announcedDisplayWidth = displayWidth;
        config.announcedDisplayHeight = displayHeight;
    }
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
    result.directSliceFrames = worker.directSliceFrames();
    result.stagedSliceFrames = worker.stagedSliceFrames();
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
        // A fresh endpoint starts its own stream at default gain, which is exactly the hazard 03#19
        // describes: anything the worker set before the reopen is gone unless it re-applies it.
        volumePercent = 100.0f;
        muted = false;
        events.push_back("open:" + deviceId);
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
        events.push_back("volume:" + std::to_string(percent));
    }

    void setMediaPositionSeconds(double seconds) override
    {
        mediaPositions.push_back(seconds);
    }

    void setMuted(bool value) override
    {
        muted = value;
        mutes.push_back(value);
        events.push_back(value ? "mute:1" : "mute:0");
    }

    [[nodiscard]] std::optional<int> avOffsetMs() const override { return reportedOffset; }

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
    std::vector<double> mediaPositions;
    std::vector<std::string> events;
    float volumePercent = 100.0f;
    bool muted = false;
    std::size_t totalFrames = 0;
    int openCount = 0;
    int closeCount = 0;
    std::optional<int> reportedOffset;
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

// A real offer from a local peer connection, with the same m-lines VDO.Ninja sends (a video track of
// the requested codec plus an optional Opus track), so the session's answer path and both track
// callbacks run for real.
std::string makeLocalOffer(bool withAudio,
                           versus::receiver::ViewerCodec videoCodec =
                               versus::receiver::ViewerCodec::H264)
{
    try {
        rtc::Configuration configuration;
        auto publisher = std::make_shared<rtc::PeerConnection>(configuration);
        rtc::Description::Video video("video", rtc::Description::Direction::SendOnly);
        switch (videoCodec) {
            case versus::receiver::ViewerCodec::AV1:
                video.addAV1Codec(96);
                break;
            case versus::receiver::ViewerCodec::H265:
                video.addH265Codec(96);
                break;
            case versus::receiver::ViewerCodec::H264:
            case versus::receiver::ViewerCodec::None:
                video.addH264Codec(96);
                break;
        }
        // Kept alive until the offer is generated: a discarded track means nothing to negotiate.
        const auto videoTrack = publisher->addTrack(video);
        std::shared_ptr<rtc::Track> audioTrack;
        if (withAudio) {
            rtc::Description::Audio audio("audio", rtc::Description::Direction::SendOnly);
            audio.addOpusCodec(111);
            audioTrack = publisher->addTrack(audio);
        }
        publisher->setLocalDescription(rtc::Description::Type::Offer);
        const auto local = publisher->localDescription();
        return local.has_value() ? std::string(*local) : std::string();
    } catch (const std::exception &) {
        return {};
    }
}

// A tone encoded with the shipped encoder, as an audio source the worker can pull from.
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
    void sessionFailureReachesTheWorkerBeforeTheFirstFrameTimeout();
    void transientSessionFailureDoesNotKillALiveOrReconnectingWorker();
    void trackCallbackGateSerialisesTeardownAndRejectsStaleCallbacks();
    void staleAnnouncementDoesNotOverrideDecodedGeometry();
    void decodedCropOriginIsAppliedToThePublishedFrame();
    void reconnectResetsThePreviousStreamsAnnouncementLayout();
    void packedAlphaAnnouncementReappliesForHigherGenerationsAndReoffers();
    void setAudioAndBufferAreClamped();
    void openVideoPathOwnsAStartedSession();
    void prepareVideoPathBuildsAMissingUnpacker();
    void stallWipesAndRestartsTheSession();
    void decodesEncodedOpusIntoTheAudioOutput();
    void muteProducesZeros();
    void lossSubmitsOneFrameForTheGap();
    void onePumpDrainsTheWholeAudioBurst();
    void statsReportDroppedAccessUnits();
    void statsReportFpsAndBitrate();
    void statsReportMeasuredDecodeTimeAndAudioOffset();
    void statsDoNotCountARejectedUnitAsADrop();
    void statsDoNotCountAHeldUnitAsADrop();
    void statsCountARejectedUnitWhileOneStaysRetained();
    void tailLossIsConcealedWhenNoPacketFollows();
    void setBufferReachesTheLivePipelineAndAudioAttaches();
    void packedAlphaLayoutFollowsTheAnnouncement();
    void testTonePlaysThroughTheSamePath();
    void setAudioChangesReachTheOutput();
    void captureWindowHasTheFlagsStreamlabsRequires();
    void audioQueueMeasuresGapsWithTheLearnedPacketLength();
    void audioQueueUsesTheOpusPacketDurationNotAFixedTenMs();
    void audioQueueKeepsTheClockMonotonicAcrossWrapAndReorder();
    void av1SbsDecodesThroughTheWorker();
    void hevcSbsDecodesThroughTheWorker();
    void opaqueCodecsPublishOpaqueAlpha();
    void unannouncedStreamUsesVisibleDimensions();
    void refusesGeometryBeyondTheCodecLimit_data();
    void refusesGeometryBeyondTheCodecLimit();
    void spoutSinkPublishesMultipleFramesAndReopensOnChange();
    void videoCodecFollowsTheNegotiatedOffer();
    void unpackControlsReachTheUnpacker();
    void unacknowledgedStreamsStayOpaque();
    void oneAccessUnitPublishingTwoFramesCountsOnceAccepted();
    void audioBurstLossConcealsEveryGapButTheLast();
    void fatalSinkRefusalFailsTheWorker();
    void rejectsAnInvalidDecodedTextureSlice();
    void stagesOddFourTwoZeroVisibleDimensions();
    void rejectsOddFourTwoZeroCropOrigins();
    void refusedGeometryFailsTheWorker();
    void openAudioPathKeepsTheNegotiatedVideoState();
    void audioClockSurvivesAnAudioPathReopen();
    void aSenderRestartReattachesTheNewAudioTrack();
    void openVideoPathUsesTheCardSbsDeclaration();
    void senderPacksSbsUnpacksAnUnannouncedPackedFrame();
    void deviceEnablesVideoSupportWhereSupported();
    void firstFrameTimeoutIncludesDecoderTakeError();
    void skipsPreKeyframeAccessUnitsUntilFirstKeyframe();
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
    QVERIFY2(result.directSliceFrames >= 1 && result.stagedSliceFrames == 0,
             qPrintable(QStringLiteral("expected direct slice unpack without staging (direct=%1 staged=%2)")
                            .arg(result.directSliceFrames)
                            .arg(result.stagedSliceFrames)));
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
    QVERIFY2(result.directSliceFrames >= 1 && result.stagedSliceFrames == 0,
             qPrintable(QStringLiteral("expected direct AV1 D3D11VA slice unpack (direct=%1 staged=%2)")
                            .arg(result.directSliceFrames)
                            .arg(result.stagedSliceFrames)));
    // Real pixels, not just geometry: the published BGRA picture carries the colour half's blue and an
    // alpha channel taken from the mask half. An unpack that produced geometry but no pixels, or a mask
    // half that never arrived, fails here (review 03#14).
    QVERIFY2(result.blue > 0, qPrintable(QStringLiteral("top-left blue %1").arg(result.blue)));
    QVERIFY2(result.alpha > 0,
             qPrintable(QStringLiteral("top-left alpha %1: the mask half did not unpack")
                            .arg(result.alpha)));
    qInfo("AV1 worker SBS: coded %dx%d -> %dx%d BGRA, pixel b=%d a=%d", result.codedWidth,
          result.codedHeight, result.frame.width, result.frame.height, result.blue, result.alpha);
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
    QVERIFY2(result.directSliceFrames >= 1 && result.stagedSliceFrames == 0,
             qPrintable(QStringLiteral("expected direct HEVC D3D11VA slice unpack (direct=%1 staged=%2)")
                            .arg(result.directSliceFrames)
                            .arg(result.stagedSliceFrames)));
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

void TestReceiverWorkerIntegration::unannouncedStreamUsesVisibleDimensions()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }

    // No packed-sbs-v1 announcement at all: an opaque stream that never announced. The 1080-row
    // fixture codes as 1088, and publishing the coded height would add 8 padding rows (review 03#7).
    const FixtureResult result =
        decodeFixture(ffmpeg, 1920, 1080, 1920, 1080, false,
                      versus::receiver::VideoCodec::H264, false);
    if (!result.published && result.error.find("fixture could not be encoded") != std::string::npos) {
        QSKIP(qPrintable(QString::fromStdString(result.error)));
    }
    QVERIFY2(result.published, result.error.c_str());
    QCOMPARE(result.displayWidth, 1920);
    QCOMPARE(result.displayHeight, 1080);
    QCOMPARE(result.packedHeight, 1080);
    QVERIFY2(result.codedHeight > 1080,
             qPrintable(QStringLiteral("expected a padded coded height, got %1")
                            .arg(result.codedHeight)));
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

void TestReceiverWorkerIntegration::sessionFailureReachesTheWorkerBeforeTheFirstFrameTimeout()
{
    // t2 M3 / review F3: a viewer session that rejected the offer used to stay invisible to the
    // worker, which waited the full 8 s first-frame timeout and reported an anonymous failure. The
    // session's own error must become the worker's failure detail on the next pump tick.
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    worker.setFrameSink(std::make_unique<StubFrameSink>());
    auto port = std::make_unique<FakeSignaling>();
    FakeSignaling *portRaw = port.get();
    worker.setSignalingPort(std::move(port));

    WorkerConfig config;
    config.streamId = "no-supported-video";
    config.senderName = "SpoutPutNoCodec";
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY2(worker.openVideoPath(config, &error), error.c_str());
    QVERIFY2(worker.session() != nullptr, "openVideoPath must own a session");

    // An offer with only VP8: no H.264/HEVC/AV1 video, so the session fails before any track exists.
    portRaw->deliverOffer(
        "v=0\r\n"
        "o=- 1 1 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtpmap:96 VP8/90000\r\n");
    QCOMPARE(worker.session()->state(), versus::receiver::ViewerState::Failed);

    // One pump tick (well before the 8 s timeout) must surface the session's own reason.
    QVERIFY(!worker.pump(1000));
    QCOMPARE(worker.state(), WorkerState::Failed);
    QVERIFY2(worker.stateDetail().find("offers no H.264, HEVC or AV1") != std::string::npos,
             worker.stateDetail().c_str());
    worker.stop();
}

void TestReceiverWorkerIntegration::transientSessionFailureDoesNotKillALiveOrReconnectingWorker()
{
    // A transient signalling error marks the ViewerSession Failed without meaning the live media has
    // stopped. Once a frame has been published, that must not fail or tear down the live card, and a
    // reconnect attempt that hits the same error must not stop the reconnect budget at attempt 1.
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    auto port = std::make_unique<FakeSignaling>();
    FakeSignaling *signaling = port.get();
    worker.setSignalingPort(std::move(port));
    auto sink = std::make_unique<StubFrameSink>();
    worker.setFrameSink(std::move(sink));
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));
    worker.setDecoderForTesting(
        std::make_unique<ScriptedDecoder>(worker.device(), 320, 180, 1), 0, 0);

    WorkerConfig config;
    config.streamId = "session-failure-live";
    config.senderName = "SpoutPut: session-failure-live";
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY2(worker.openVideoPath(config, &error), error.c_str());
    QVERIFY2(worker.pump(1000), "the first frame must publish");
    QCOMPARE(worker.state(), WorkerState::Live);
    QVERIFY(worker.session() != nullptr);

    signaling->deliverError("transient signalling error");
    QCOMPARE(worker.session()->state(), versus::receiver::ViewerState::Failed);
    QVERIFY(!worker.pump(1500));
    QCOMPARE(worker.state(), WorkerState::Live);

    std::int64_t nextAttemptMs = 1000 + ReceiverWorker::kVideoSilenceMs;
    for (int attempt = 1; attempt <= ReceiverWorker::kReconnectAttempts; ++attempt) {
        QVERIFY(!worker.pump(nextAttemptMs));
        QCOMPARE(worker.state(), WorkerState::Live);
        QCOMPARE(worker.stats().viewerReconnectAttempts, static_cast<std::uint64_t>(attempt));
        QVERIFY(worker.session() != nullptr);
        signaling->deliverError("transient signalling error");
        QCOMPARE(worker.session()->state(), versus::receiver::ViewerState::Failed);
        nextAttemptMs += ReceiverWorker::reconnectDelayMsForAttempt(attempt);
    }

    // Only exhausting the whole reconnect budget fails the card, and it names the attempt count rather
    // than the last transient signalling error.
    QVERIFY(!worker.pump(nextAttemptMs));
    QCOMPARE(worker.state(), WorkerState::Failed);
    QVERIFY2(worker.stateDetail().find("reconnect attempts") != std::string::npos,
             worker.stateDetail().c_str());
    worker.closeVideoPath();
    worker.stop();
}

void TestReceiverWorkerIntegration::trackCallbackGateSerialisesTeardownAndRejectsStaleCallbacks()
{
    // t1 H2: teardown must wait for an in-flight track callback and then refuse the stale callback.
    versus::receiver::TrackCallbackGate gate;
    QVERIFY(gate.enter());
    std::atomic<bool> closed{false};
    std::thread closer([&gate, &closed] {
        gate.closeAndWait();
        closed.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    QVERIFY2(!closed.load(), "closeAndWait returned while a callback was still in flight");
    gate.leave();
    QTRY_VERIFY_WITH_TIMEOUT(closed.load(), 2000);
    closer.join();

    QVERIFY2(!gate.enter(), "a callback from the old session was admitted after closeAndWait");
    gate.reopen();
    QVERIFY2(gate.enter(), "a new session's callback must be admitted after reopen");
    gate.leave();
}

void TestReceiverWorkerIntegration::staleAnnouncementDoesNotOverrideDecodedGeometry()
{
    // t3 R1: the sender can change resolution without re-announcing. The decoded visible picture is
    // authoritative; a stale 1280x720 announcement must not crop the 1920x1080 frame, and a stale
    // 1920x1080 announcement must not fail the 1280x720 frame.
    struct Case {
        int announcedPackedWidth;
        int announcedPackedHeight;
        int announcedDisplayWidth;
        int announcedDisplayHeight;
        int decodedWidth;
        int decodedHeight;
        int expectedDisplayWidth;
        int expectedDisplayHeight;
    };
    const Case cases[] = {
        {1280, 720, 640, 720, 1920, 1080, 960, 1080},
        {1920, 1080, 960, 1080, 1280, 720, 640, 720},
    };
    for (const Case &testCase : cases) {
        ReceiverWorker worker;
        std::string error;
        QVERIFY2(worker.initialize(&error), error.c_str());
        QVERIFY(worker.device() != nullptr);
        auto sink = std::make_unique<StubFrameSink>();
        StubFrameSink *sinkRaw = sink.get();
        worker.setFrameSink(std::move(sink));
        worker.setDecoderForTesting(std::make_unique<ScriptedDecoder>(worker.device(),
                                                                       testCase.decodedWidth,
                                                                       testCase.decodedHeight, 1),
                                    testCase.announcedPackedWidth, testCase.announcedPackedHeight);
        worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));

        WorkerConfig config;
        config.streamId = "stale-announcement";
        config.packedAlpha = true;
        config.announcedPackedWidth = testCase.announcedPackedWidth;
        config.announcedPackedHeight = testCase.announcedPackedHeight;
        config.announcedDisplayWidth = testCase.announcedDisplayWidth;
        config.announcedDisplayHeight = testCase.announcedDisplayHeight;
        QVERIFY2(worker.start(config, &error), error.c_str());
        QVERIFY2(worker.pump(1000), worker.videoError().c_str());
        QCOMPARE(worker.state(), WorkerState::Live);
        QCOMPARE(sinkRaw->lastFrame.width, testCase.expectedDisplayWidth);
        QCOMPARE(sinkRaw->lastFrame.height, testCase.expectedDisplayHeight);
        QCOMPARE(worker.displayWidth(), testCase.expectedDisplayWidth);
        QCOMPARE(worker.displayHeight(), testCase.expectedDisplayHeight);
        QCOMPARE(worker.packedWidth(), testCase.decodedWidth);
        QCOMPARE(worker.packedHeight(), testCase.decodedHeight);
        worker.stop();
    }
}

void TestReceiverWorkerIntegration::decodedCropOriginIsAppliedToThePublishedFrame()
{
    // t3 #2: the decoder's picture sits at (4,4) inside a 16x16 coded texture; the published 8x8
    // top-left pixel must come from the visible rectangle, not from the black (0,0) corner.
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    QVERIFY(worker.device() != nullptr);
    auto sink = std::make_unique<StubFrameSink>();
    StubFrameSink *sinkRaw = sink.get();
    worker.setFrameSink(std::move(sink));
    worker.setDecoderForTesting(
        std::make_unique<CroppedDecoder>(worker.device(), 16, 16, 4, 4, 8, 8), 0, 0);
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));

    WorkerConfig config;
    config.streamId = "crop-origin";
    config.packedAlpha = false;  // opaque: the whole visible 8x8 frame is colour
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY2(worker.pump(1000), worker.videoError().c_str());
    QCOMPARE(worker.state(), WorkerState::Live);
    QCOMPARE(sinkRaw->lastFrame.width, 8);
    QCOMPARE(sinkRaw->lastFrame.height, 8);
    QCOMPARE(worker.stagedSliceFrames(), std::uint64_t{1});

    FixtureResult pixel;
    readTextureTopLeft(worker.device(), sinkRaw->lastFrame.texture, pixel);
    QVERIFY2(pixel.blue > 80,
             qPrintable(QStringLiteral("published top-left blue %1 is the uncropped corner")
                            .arg(int(pixel.blue))));
    QCOMPARE(int(pixel.alpha), 255);
    worker.stop();
}

void TestReceiverWorkerIntegration::reconnectResetsThePreviousStreamsAnnouncementLayout()
{
    // t1 M1: an acknowledged SBS announcement belongs to the stream that sent it. A session restart
    // for a new stream must fall back to the card's own declaration and drop the old geometry.
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    QVERIFY(worker.device() != nullptr);
    auto sink = std::make_unique<StubFrameSink>();
    worker.setFrameSink(std::move(sink));
    auto port = std::make_unique<FakeSignaling>();
    FakeSignaling *portRaw = port.get();
    worker.setSignalingPort(std::move(port));

    WorkerConfig config;
    config.streamId = "announcement-reconnect";
    config.senderName = "SpoutPutAnnounce";
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY2(worker.openVideoPath(config, &error), error.c_str());
    const std::string offer = makeLocalOffer(/*withAudio=*/false);
    QVERIFY2(!offer.empty(), "the local publisher could not produce an offer");
    portRaw->deliverOffer(offer);

    // The decoder seam runs after the offer: the session's track replaced source_ with its pipeline.
    worker.setDecoderForTesting(std::make_unique<ScriptedDecoder>(worker.device(), 320, 180, 1), 0,
                                0);
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));
    QVERIFY2(worker.pump(1000), worker.videoError().c_str());
    QCOMPARE(worker.state(), WorkerState::Live);

    // The publisher acknowledges a packed-sbs-v1 announcement and the worker adopts it.
    PackedAlphaMeta packed;
    packed.carrier = "2w";
    packed.layout = "sbs-h";
    packed.packedW = 640;
    packed.packedH = 180;
    packed.displayW = 320;
    packed.displayH = 180;
    worker.session()->setDataChannelSenderForTesting([](std::string_view) { return true; });
    worker.session()->handleDataChannelMessage(
        versus::receiver::encodePackedAlphaSend(worker.session()->videoMid(), packed));
    QVERIFY(worker.session()->alphaAcknowledged());
    worker.applyPackedAlphaAnnouncement();
    QVERIFY2(worker.packedAlpha(), "the acknowledged announcement must be adopted");
    QCOMPARE(worker.config().announcedPackedWidth, 640);

    // No frames for 2 s while Live: serviceVideoStall starts the reconnect, whose new session has
    // not announced anything. The card's declaration (opaque) is back in force.
    QVERIFY(!worker.pump(3000));
    QVERIFY2(!worker.packedAlpha(), "the dead stream's SBS announcement survived the reconnect");
    QCOMPARE(worker.config().announcedPackedWidth, 0);
    QCOMPARE(worker.config().announcedPackedHeight, 0);
    QCOMPARE(worker.config().announcedDisplayWidth, 0);
    QCOMPARE(worker.config().announcedDisplayHeight, 0);
    worker.stop();
}

void TestReceiverWorkerIntegration::packedAlphaAnnouncementReappliesForHigherGenerationsAndReoffers()
{
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    auto port = std::make_unique<FakeSignaling>();
    FakeSignaling *portRaw = port.get();
    worker.setSignalingPort(std::move(port));

    WorkerConfig config;
    config.streamId = "announcement-reapply";
    config.senderName = "SpoutPutAnnounceReapply";
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY2(worker.openVideoPath(config, &error), error.c_str());
    const std::string firstOffer = makeLocalOffer(/*withAudio=*/false);
    QVERIFY2(!firstOffer.empty(), "the local publisher could not produce an offer");
    portRaw->deliverOffer(firstOffer);
    QVERIFY(worker.session() != nullptr);
    worker.session()->setDataChannelSenderForTesting([](std::string_view) { return true; });

    PackedAlphaMeta first;
    first.gen = 1;
    first.carrier = "2w";
    first.layout = "sbs-h";
    first.packedW = 640;
    first.packedH = 180;
    first.displayW = 320;
    first.displayH = 180;
    QVERIFY(!worker.session()
                 ->handleDataChannelMessage(versus::receiver::encodePackedAlphaSend(
                     worker.session()->videoMid(), first))
                 .empty());
    QCOMPARE(worker.session()->alphaAnnouncementRevision(), std::uint64_t{1});
    worker.applyPackedAlphaAnnouncement();
    QVERIFY(worker.packedAlphaApplied());
    QVERIFY(worker.packedAlpha());
    QCOMPARE(worker.config().announcedPackedWidth, 640);
    QCOMPARE(worker.config().announcedDisplayWidth, 320);

    // A higher generation replaces the layout. The old one-shot flag would keep the first.
    PackedAlphaMeta second = first;
    second.gen = 2;
    second.packedW = 1920;
    second.packedH = 1080;
    second.displayW = 960;
    second.displayH = 1080;
    QVERIFY(!worker.session()
                 ->handleDataChannelMessage(versus::receiver::encodePackedAlphaSend(
                     worker.session()->videoMid(), second))
                 .empty());
    QCOMPARE(worker.session()->alphaAnnouncementRevision(), std::uint64_t{2});
    worker.applyPackedAlphaAnnouncement();
    QVERIFY(worker.packedAlphaApplied());
    QVERIFY(worker.packedAlpha());
    QCOMPARE(worker.config().announcedPackedWidth, 1920);
    QCOMPARE(worker.config().announcedPackedHeight, 1080);
    QCOMPARE(worker.config().announcedDisplayWidth, 960);
    QCOMPARE(worker.config().announcedDisplayHeight, 1080);

    // A failed acknowledgement does not advance the revision: the metadata it stored must not apply.
    PackedAlphaMeta unacknowledged = second;
    unacknowledged.gen = 3;
    unacknowledged.packedW = 1280;
    unacknowledged.displayW = 640;
    worker.session()->setDataChannelSenderForTesting([](std::string_view) { return false; });
    QVERIFY(worker.session()
                ->handleDataChannelMessage(versus::receiver::encodePackedAlphaSend(
                    worker.session()->videoMid(), unacknowledged))
                .empty());
    QVERIFY2(worker.session()->alphaAcknowledged(),
             "the previous generation's acknowledgement must still be in force");
    QCOMPARE(worker.session()->alphaAnnouncementRevision(), std::uint64_t{2});
    worker.applyPackedAlphaAnnouncement();
    QCOMPARE(worker.config().announcedPackedWidth, 1920);
    QCOMPARE(worker.config().announcedDisplayWidth, 960);

    // A same-session re-offer drops the old peer's acknowledgement and the layout it announced.
    const std::string secondOffer = makeLocalOffer(/*withAudio=*/false);
    QVERIFY2(!secondOffer.empty(), "the local publisher could not produce a replacement offer");
    portRaw->deliverOffer(secondOffer);
    QVERIFY(!worker.session()->alphaAcknowledged());
    QCOMPARE(worker.session()->alphaAnnouncementRevision(), std::uint64_t{2});
    worker.applyPackedAlphaAnnouncement();
    QVERIFY2(!worker.packedAlphaApplied(), "the old peer's layout must not survive a re-offer");
    QVERIFY2(!worker.packedAlpha(), "an unannounced re-offer falls back to the card declaration");
    QCOMPARE(worker.config().announcedPackedWidth, 0);
    QCOMPARE(worker.config().announcedDisplayWidth, 0);

    // The replacement peer restarts its generation at 1; its accepted announcement re-applies.
    worker.session()->setDataChannelSenderForTesting([](std::string_view) { return true; });
    PackedAlphaMeta reoffered = first;
    reoffered.gen = 1;
    reoffered.packedW = 800;
    reoffered.packedH = 450;
    reoffered.displayW = 400;
    reoffered.displayH = 450;
    QVERIFY(!worker.session()
                 ->handleDataChannelMessage(versus::receiver::encodePackedAlphaSend(
                     worker.session()->videoMid(), reoffered))
                 .empty());
    QCOMPARE(worker.session()->alphaAnnouncementRevision(), std::uint64_t{3});
    worker.applyPackedAlphaAnnouncement();
    QVERIFY(worker.packedAlphaApplied());
    QVERIFY(worker.packedAlpha());
    QCOMPARE(worker.config().announcedPackedWidth, 800);
    QCOMPARE(worker.config().announcedPackedHeight, 450);
    QCOMPARE(worker.config().announcedDisplayWidth, 400);
    QCOMPARE(worker.config().announcedDisplayHeight, 450);
    worker.stop();
}

void TestReceiverWorkerIntegration::spoutSinkPublishesMultipleFramesAndReopensOnChange()
{
    // The real sink, not a stub: review 03#2 found submit() reopening the sender on every frame, so
    // Frame 1 published and Frame 2 onward failed forever (SpoutReceiverSender::open is not
    // re-entrant). Three frames and a resolution change are what prove the fix.
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    ID3D11Device *device = worker.device();
    QVERIFY(device != nullptr);

    auto sink = ReceiverWorker::makeSpoutFrameSink(device, "SpoutPut: wire-multiframe");
    QVERIFY(sink != nullptr);


    Microsoft::WRL::ComPtr<ID3D11Texture2D> wide = makeBgraTexture(device, 64, 36);
    QVERIFY(wide != nullptr);
    for (int frame = 0; frame < 3; ++frame) {
        WorkerVideoFrame published;
        published.texture = wide.Get();
        published.width = 64;
        published.height = 36;
        QVERIFY2(sink->submit(published),
                 qPrintable(QStringLiteral("frame %1 failed: the sender was reopened per frame")
                                .arg(frame + 1)));
    }

    // A real resolution change must close and reopen at the new size, and publish again.
    // Not small: rpcndr.h defines that as a macro for char on Windows.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> resized = makeBgraTexture(device, 32, 18);
    QVERIFY(resized != nullptr);
    WorkerVideoFrame changed;
    changed.texture = resized.Get();
    changed.width = 32;
    changed.height = 18;
    QVERIFY2(sink->submit(changed), "a resolution change must reopen the sender, not fail");

    // A frame of the same size continues on the reopened sender.
    QVERIFY2(sink->submit(changed), "the frame after a reopen must publish");

    sink->clear();
    QVERIFY(sink->cleared());
}

void TestReceiverWorkerIntegration::videoCodecFollowsTheNegotiatedOffer()
{
    // Review 03#3: the worker pre-picked H.264 before the offer, so HEVC and AV1 decoded as H.264.
    using versus::receiver::VideoCodec;
    using versus::receiver::ViewerCodec;
    QCOMPARE(ReceiverWorker::videoCodecForViewerCodec(ViewerCodec::H264), VideoCodec::H264);
    QCOMPARE(ReceiverWorker::videoCodecForViewerCodec(ViewerCodec::H265), VideoCodec::H265);
    QCOMPARE(ReceiverWorker::videoCodecForViewerCodec(ViewerCodec::AV1), VideoCodec::AV1);
    // None means the offer named nothing usable; H.264 is the caller's default, and the session has
    // already failed in that case.
    QCOMPARE(ReceiverWorker::videoCodecForViewerCodec(ViewerCodec::None), VideoCodec::H264);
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

    // The worker owns the session and drove connect -> credentials -> join -> play through the
    // injected port.
    QVERIFY(worker.session() != nullptr);
    QCOMPARE(portRaw->calls.size(), std::size_t{4});
    QCOMPARE(portRaw->calls[0], std::string("connect:wss://wss.vdo.ninja"));
    QCOMPARE(portRaw->calls[1], std::string("credentials:myroom"));
    QCOMPARE(portRaw->calls[2], std::string("join:myroom"));
    QCOMPARE(portRaw->calls[3], std::string("play:abc123"));
    // No offer yet, so the card is waiting, not live and not failed.
    QCOMPARE(worker.session()->state(), versus::receiver::ViewerState::WaitingOffer);

    worker.closeVideoPath();
    QVERIFY(!worker.videoPathOpen());
}

void TestReceiverWorkerIntegration::prepareVideoPathBuildsAMissingUnpacker()
{
    // A decoder that exists while the unpacker is not ready is the state a failed unpacker init
    // leaves behind. prepareVideoPath() must build the missing unpacker instead of returning early
    // on the decoder alone.
    ReceiverWorker worker;
    worker.setDecoderForTesting(std::make_unique<LazyScriptedDecoder>(&worker, 320, 180), 0, 0);
    auto sink = std::make_unique<StubFrameSink>();
    StubFrameSink *sinkRaw = sink.get();
    worker.setFrameSink(std::move(sink));
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));

    WorkerConfig config;
    config.streamId = "lazy-unpacker";
    config.packedAlpha = false;
    std::string error;
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY2(worker.pump(1000), worker.videoError().c_str());
    QCOMPARE(worker.state(), WorkerState::Live);
    QCOMPARE(sinkRaw->lastFrame.width, 320);
    QCOMPARE(sinkRaw->lastFrame.height, 180);
    QVERIFY(worker.videoPathReady());
    worker.stop();
}

void TestReceiverWorkerIntegration::stallWipesAndRestartsTheSession()
{
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());

    auto port = std::make_unique<FakeSignaling>();
    FakeSignaling *signaling = port.get();
    worker.setSignalingPort(std::move(port));

    auto sink = std::make_unique<StubFrameSink>();
    StubFrameSink *sinkRaw = sink.get();
    worker.setFrameSink(std::move(sink));
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));
    worker.setDecoderForTesting(
        std::make_unique<ScriptedDecoder>(worker.device(), 320, 180, 1), 0, 0);

    WorkerConfig config;
    config.streamId = "reconnect-test";
    config.senderName = "SpoutPut: reconnect-test";
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY2(worker.openVideoPath(config, &error), error.c_str());
    const std::size_t callsAfterOpen = signaling->calls.size();

    QVERIFY2(worker.pump(1000), "the first frame must publish");
    QCOMPARE(worker.state(), WorkerState::Live);

    // Below the silence threshold the card does nothing: the last frame is held.
    QVERIFY(!worker.pump(1000 + ReceiverWorker::kVideoSilenceMs - 1));
    QCOMPARE(signaling->calls.size(), callsAfterOpen);
    QCOMPARE(static_cast<int>(std::count(sinkRaw->operations.begin(), sinkRaw->operations.end(),
                                         "clear")),
             0);

    // At 2 s the retry starts DURING the hold; the frame is still there, and the card reports
    // "reconnecting" with the attempt counter.
    QVERIFY(!worker.pump(1000 + ReceiverWorker::kVideoSilenceMs));
    QVERIFY(signaling->calls.size() > callsAfterOpen);
    QCOMPARE(QString::fromStdString(worker.stateName()), QStringLiteral("reconnecting"));
    QCOMPARE(QString::fromStdString(worker.stateDetail()),
             QStringLiteral("attempt 1/%1").arg(ReceiverWorker::kReconnectAttempts));
    QCOMPARE(worker.stats().viewerReconnectAttempts, std::uint64_t{1});
    QCOMPARE(static_cast<int>(std::count(sinkRaw->operations.begin(), sinkRaw->operations.end(),
                                         "clear")),
             0);

    // Exponential backoff across kReconnectAttempts (8 total: 4s, 8s, 15s... capped at 15s).
    // The 5 s tick also replaces the held frame with a transparent one.
    QCOMPARE(ReceiverWorker::reconnectDelayMsForAttempt(1), 4000);
    QCOMPARE(ReceiverWorker::reconnectDelayMsForAttempt(2), 8000);
    QCOMPARE(ReceiverWorker::reconnectDelayMsForAttempt(3), 15000);
    std::int64_t attemptMs = 1000 + ReceiverWorker::kVideoSilenceMs;
    for (int attempt = 2; attempt <= ReceiverWorker::kReconnectAttempts; ++attempt) {
        const std::int64_t delayMs = ReceiverWorker::reconnectDelayMsForAttempt(attempt - 1);
        const std::int64_t nextAtMs = attemptMs + delayMs;
        // Before the backoff interval expires, no retry fires.
        QVERIFY(!worker.pump(nextAtMs - 1));
        QCOMPARE(worker.stats().viewerReconnectAttempts, static_cast<std::uint64_t>(attempt - 1));
        if (attempt == 2) {
            // Crossing the 5 s hold mark (1000 + 5000 = 6000 ms) clears the frozen frame once.
            QVERIFY(!worker.pump(1000 + ReceiverWorker::kVideoHoldMs));
            QCOMPARE(static_cast<int>(std::count(sinkRaw->operations.begin(),
                                                 sinkRaw->operations.end(), "clear")),
                     1);
        }
        QVERIFY(!worker.pump(nextAtMs));
        QCOMPARE(worker.stats().viewerReconnectAttempts, static_cast<std::uint64_t>(attempt));
        attemptMs = nextAtMs;
    }
    const std::int64_t finalBudgetMs =
        attemptMs + ReceiverWorker::reconnectDelayMsForAttempt(ReceiverWorker::kReconnectAttempts);
    QCOMPARE(worker.state(), WorkerState::Live);  // final attempt just ran; no frame came back
    QCOMPARE(worker.stats().viewerReconnectAttempts,
             std::uint64_t{ReceiverWorker::kReconnectAttempts});

    // Once the final attempt's cooldown elapses (or before, at exhaustion check), the worker fails.
    QVERIFY(!worker.pump(finalBudgetMs));
    QCOMPARE(worker.state(), WorkerState::Failed);
    QVERIFY2(worker.stateDetail().find(std::to_string(ReceiverWorker::kReconnectAttempts) +
                                       " reconnect attempts") != std::string::npos,
             worker.stateDetail().c_str());
    QVERIFY2(worker.stateDetail().find("deactivated") != std::string::npos,
             worker.stateDetail().c_str());
    // The wipe happens once, not once per retry.
    QCOMPARE(static_cast<int>(std::count(sinkRaw->operations.begin(), sinkRaw->operations.end(),
                                         "clear")),
             1);

    worker.closeVideoPath();
    worker.stop();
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
    // One tick drains the queue: both queued packets reach the output here (review 03#13).

    QCOMPARE(worker.audioFramesSubmitted(), std::uint64_t{960});
    QCOMPARE(recorder->totalFrames, std::size_t{960});
    QCOMPARE(recorder->blocks.size(), std::size_t{2});
    QCOMPARE(recorder->blocks.back().size(), std::size_t{480 * 2});  // 10 ms stereo
    // The renderer's drift trim is wired (review t1 M2): each submitted block carries the media time
    // at its end, so the 10 ms packets at 0 and 10000 us end at 10 ms and 20 ms.
    QCOMPARE(recorder->mediaPositions.size(), std::size_t{2});
    QVERIFY2(std::abs(recorder->mediaPositions[0] - 0.01) < 1e-9,
             qPrintable(QStringLiteral("first block ended at %1 s").arg(recorder->mediaPositions[0])));
    QVERIFY2(std::abs(recorder->mediaPositions[1] - 0.02) < 1e-9,
             qPrintable(QStringLiteral("second block ended at %1 s").arg(recorder->mediaPositions[1])));
    QVERIFY2(blockRms(recorder->blocks.back()) > 0.01, "the decoded tone reached the output silent");
    QVERIFY2(worker.stats().audioLevelRms > 0.01, "stats report silence after a decoded tone");
    QCOMPARE(worker.audioError(), std::string());
    worker.stop();
}

void TestReceiverWorkerIntegration::muteProducesZeros()
{
    const auto packets = encodeOpusPackets(1920);  // four 10 ms packets
    QCOMPARE(packets.size(), std::size_t{4});

    ReceiverWorker worker;
    auto output = std::make_unique<RecordingAudioOutput>();
    RecordingAudioOutput *recorder = output.get();
    worker.setAudioOutput(std::move(output));
    // The first half arrives before the mute, the second half after it. One tick drains whatever is
    // queued (review 03#13), so the muted audio has to be a later source, not a later tick.
    worker.setAudioSource(std::make_unique<ScriptedAudioSource>(
        std::vector<WorkerAudioPacket>{std::move(packets[0]), std::move(packets[1])}));

    WorkerConfig config;
    config.streamId = "stream-a";
    config.senderName = "Guest 1";
    std::string error;
    QVERIFY2(worker.openAudioPath(config, &error), error.c_str());
    QVERIFY(worker.pumpAudio());
    QCOMPARE(recorder->blocks.size(), std::size_t{2});
    QVERIFY(blockRms(recorder->blocks.back()) > 0.01);

    worker.setAudio("", 100, true);
    QVERIFY(recorder->mutes.back());
    worker.setAudioSource(std::make_unique<ScriptedAudioSource>(
        std::vector<WorkerAudioPacket>{std::move(packets[2]), std::move(packets[3])}));
    QVERIFY(worker.pumpAudio());

    QCOMPARE(recorder->blocks.size(), std::size_t{4});
    QCOMPARE(blockRms(recorder->blocks.back()), 0.0);
    QVERIFY2(worker.stats().audioLevelRms < 0.01, "stats still report a level while muted");
    worker.stop();
}

void TestReceiverWorkerIntegration::aSenderRestartReattachesTheNewAudioTrack()
{
    // A sender stop/start sends a new offer, so the session surfaces a NEW audio track on the same
    // worker. The old guard ignored it and the card stayed silent until it was restarted; a reconnect
    // must replace the queue, while re-attaching the same track stays idempotent.
    rtc::Configuration configuration;
    auto publisher = std::make_shared<rtc::PeerConnection>(configuration);
    rtc::Description::Audio first("audio", rtc::Description::Direction::SendOnly);
    first.addOpusCodec(111);
    auto firstTrack = publisher->addTrack(first);
    QVERIFY(firstTrack != nullptr);
    rtc::Description::Audio second("audio-2", rtc::Description::Direction::SendOnly);
    second.addOpusCodec(111);
    auto secondTrack = publisher->addTrack(second);
    QVERIFY(secondTrack != nullptr);

    ReceiverWorker worker;
    QVERIFY2(worker.attachAudioTrack(firstTrack), "the first received track must attach");
    QVERIFY2(!worker.attachAudioTrack(firstTrack), "the same track must not be attached twice");
    QVERIFY2(worker.attachAudioTrack(secondTrack),
             "the new track from a sender restart must replace the old queue");
}

void TestReceiverWorkerIntegration::lossSubmitsOneFrameForTheGap()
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

    // One tick: the packet, the held gap recovered from the next packet's in-band FEC, then that
    // packet's own audio. The drain is what lets the recovery reach the output in the same tick.
    QVERIFY(worker.pumpAudio());

    // Review 03#8: exactly one frame per lost packet. PLC is not also submitted, so the timeline gains
    // one 10 ms slot, not two (the old code added +10 ms of drift per loss).
    QCOMPARE(worker.audioFecDecodes(), std::uint64_t{1});
    QCOMPARE(worker.audioConcealedFrames(), std::uint64_t{0});
    QCOMPARE(worker.audioFramesSubmitted(), std::uint64_t{1440});
    QCOMPARE(recorder->blocks.size(), std::size_t{3});
    for (const auto &block : recorder->blocks) {
        QCOMPARE(block.size(), std::size_t{480 * 2});
    }
    worker.stop();
}

void TestReceiverWorkerIntegration::onePumpDrainsTheWholeAudioBurst()
{
    // 100 Opus packets a second against a pump that runs at best at 100 Hz (and ~64 Hz on Windows
    // without timeBeginPeriod): a one-packet-per-tick pump can never keep up. Five queued packets must
    // leave in a single tick (review 03#13).
    const auto packets = encodeOpusPackets(5 * 480);  // five 10 ms packets
    QCOMPARE(packets.size(), std::size_t{5});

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

    QVERIFY(worker.pumpAudio());  // one tick
    QCOMPARE(recorder->blocks.size(), std::size_t{5});
    QCOMPARE(worker.audioFramesSubmitted(), std::uint64_t{5 * 480});
    QVERIFY(!worker.pumpAudio());  // and the queue is empty afterwards
    worker.stop();
}

void TestReceiverWorkerIntegration::statsReportDroppedAccessUnits()
{
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());

    auto sink = std::make_unique<StubFrameSink>();
    StubFrameSink *sinkRaw = sink.get();
    worker.setFrameSink(std::move(sink));

    WorkerConfig config;
    config.streamId = "stream-a";
    config.codec = versus::receiver::VideoCodec::H264;
    config.packedAlpha = false;
    config.announcedPackedWidth = 0;
    config.announcedPackedHeight = 0;
    QVERIFY2(worker.start(config, &error), error.c_str());

    // Two access units the decoder cannot use: each one is fetched and dropped, so the card's drop
    // counter has to move. A hardcoded 0 (the old stats()) would fail this.
    std::vector<std::uint8_t> garbage{0x00, 0x00, 0x00, 0x01, 0x09, 0x10, 0x20, 0x30};
    worker.setAccessUnitSource(std::make_unique<SampleAccessUnitSource>(
        std::vector<std::vector<std::uint8_t>>{garbage, garbage}));
    for (int tick = 0; tick < 4; ++tick) {
        worker.pump(1000 + tick * 10);
    }
    QCOMPARE(worker.framesFetched(), std::uint64_t{2});
    QCOMPARE(worker.framesSubmitted(), std::uint64_t{0});
    QCOMPARE(worker.stats().framesDropped, std::uint64_t{2});
    (void)sinkRaw;
    worker.stop();
}

void TestReceiverWorkerIntegration::statsDoNotCountAHeldUnitAsADrop()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }
    std::vector<std::vector<std::uint8_t>> sample = encodeSample(ffmpeg, 320, 180);
    if (sample.empty() || sample.front().empty()) {
        QSKIP("the H.264 fixture could not be encoded");
    }

    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    auto sink = std::make_unique<StubFrameSink>();
    worker.setFrameSink(std::move(sink));
    worker.setAccessUnitSource(std::make_unique<SampleAccessUnitSource>(sample));
    // The decoder refuses every offer for this run: the unit stays queued (AVERROR(EAGAIN) is "not
    // now", not "go away") and can never publish, which is exactly the held state the drop counter must
    // not count. decode() returns true while the unit is retained, so the accepted counter already
    // keeps it out of the drop count.
    worker.refuseDecoderInputForTesting(1000);

    WorkerConfig config;
    config.streamId = "stream-a";
    config.codec = versus::receiver::VideoCodec::H264;
    config.packedAlpha = false;
    QVERIFY2(worker.start(config, &error), error.c_str());

    std::int64_t now = 1000;
    for (int tick = 0; tick < 4; ++tick) {
        worker.pump(now);
        now += 100;
    }

    QVERIFY2(worker.framesFetched() >= 1, "no access unit reached the decoder");
    QCOMPARE(worker.framesSubmitted(), std::uint64_t{0});
    // Held, not dropped: decode() returned true while the unit was retained, so the accepted counter
    // already keeps it out of the drop count; nothing extra is subtracted.
    QCOMPARE(worker.stats().framesDropped, std::uint64_t{0});
    worker.stop();
}
void TestReceiverWorkerIntegration::statsDoNotCountARejectedUnitAsADrop()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }
    std::vector<std::vector<std::uint8_t>> sample = encodeSample(ffmpeg, 320, 180);
    if (sample.empty() || sample.front().empty()) {
        QSKIP("the H.264 fixture could not be encoded");
    }

    // One unit the decoder rejects outright, then one good unit. The decoder drops the rejected one
    // (t180), so it never shows up as retained input - and the good unit publishes. framesDropped must
    // therefore read exactly 1: the rejected unit, not two "fetched but not submitted".
    std::vector<std::vector<std::uint8_t>> units;
    units.push_back(std::vector<std::uint8_t>{0xde, 0xad, 0xbe, 0xef, 0x00, 0x00, 0x00, 0x01});
    units.push_back(sample.front());

    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    auto sink = std::make_unique<StubFrameSink>();
    worker.setFrameSink(std::move(sink));
    worker.setAccessUnitSource(std::make_unique<SampleAccessUnitSource>(units));

    WorkerConfig config;
    config.streamId = "stream-a";
    config.codec = versus::receiver::VideoCodec::H264;
    config.packedAlpha = false;
    QVERIFY2(worker.start(config, &error), error.c_str());

    std::int64_t now = 1000;
    for (int tick = 0; tick < 6 && worker.state() != WorkerState::Failed; ++tick) {
        worker.pump(now);
        now += 100;
    }

    QCOMPARE(worker.framesFetched(), std::uint64_t{2});
    QCOMPARE(worker.framesSubmitted(), std::uint64_t{1});
    // A held EAGAIN unit counts as accepted (decode() returned true), so it is not a drop either; the
    // decoder slot retainsRefusedInputAndRetriesIt proves that only held units appear in
    // retainedInputs().
    QCOMPARE(worker.stats().framesDropped, std::uint64_t{1});
    worker.stop();
}
void TestReceiverWorkerIntegration::statsCountARejectedUnitWhileOneStaysRetained()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }
    std::vector<std::vector<std::uint8_t>> sample = encodeSample(ffmpeg, 320, 180);
    if (sample.empty() || sample.front().empty()) {
        QSKIP("the H.264 fixture could not be encoded");
    }

    // One hard-rejected unit while units stay retained: four refusals keep the bad unit and good0
    // queued across the first two pumps; the third fetch pushes good1 behind them and the pump then
    // sends the bad unit first, hard-rejecting it and leaving good0 and good1 retained. Fetched 3,
    // accepted 2 -> one drop. The old formula also subtracted the retained units and reported 0.
    std::vector<std::vector<std::uint8_t>> units;
    units.push_back(std::vector<std::uint8_t>{0xde, 0xad, 0xbe, 0xef, 0x00, 0x00, 0x00, 0x01});
    units.push_back(sample.front());
    units.push_back(sample.front());

    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    auto sink = std::make_unique<StubFrameSink>();
    worker.setFrameSink(std::move(sink));
    worker.setAccessUnitSource(std::make_unique<SampleAccessUnitSource>(units));
    worker.refuseDecoderInputForTesting(4);

    WorkerConfig config;
    config.streamId = "stream-a";
    config.codec = versus::receiver::VideoCodec::H264;
    config.packedAlpha = false;
    QVERIFY2(worker.start(config, &error), error.c_str());

    std::int64_t now = 1000;
    for (int tick = 0; tick < 3; ++tick) {
        worker.pump(now);
        now += 100;
    }

    QCOMPARE(worker.framesFetched(), std::uint64_t{3});
    QCOMPARE(worker.framesSubmitted(), std::uint64_t{0});
    QCOMPARE(worker.stats().framesDropped, std::uint64_t{1});
    worker.stop();
}
void TestReceiverWorkerIntegration::statsReportFpsAndBitrate()
{
    const std::string ffmpeg = ffmpegExecutable();
    if (ffmpeg.empty() || GetFileAttributesA(ffmpeg.c_str()) == INVALID_FILE_ATTRIBUTES) {
        QSKIP("the staged FFmpeg bundle is missing; run native-qt/tools/fetch-ffmpeg-lgpl.ps1");
    }
    std::vector<std::vector<std::uint8_t>> sample = encodeSample(ffmpeg, 320, 180);
    if (sample.empty() || sample.front().empty()) {
        QSKIP("the H.264 fixture could not be encoded");
    }

    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    auto sink = std::make_unique<StubFrameSink>();
    worker.setFrameSink(std::move(sink));
    worker.setAccessUnitSource(std::make_unique<SampleAccessUnitSource>(sample));

    WorkerConfig config;
    config.streamId = "stream-a";
    config.codec = versus::receiver::VideoCodec::H264;
    config.packedAlpha = false;
    QVERIFY2(worker.start(config, &error), error.c_str());

    // The stats window opens on the first tick and latches a rate once a second has passed: one frame
    // in that second reads as fps 1 and a non-zero bitrate. Reading before the roll, or after a second
    // with no frames, would honestly read 0, so the read happens right at the roll.
    std::int64_t now = 1000;
    for (int tick = 0; tick < 2; ++tick) {
        worker.pump(now);
        now += 1000;
    }
    const auto stats = worker.stats();
    QVERIFY2(stats.fps > 0.0, qPrintable(QStringLiteral("fps %1").arg(stats.fps)));
    QVERIFY2(stats.bitrateKbps > 0,
             qPrintable(QStringLiteral("bitrate %1 kbps").arg(stats.bitrateKbps)));
    // The codec/decoder/geometry the diagnostics now publish: real values from the live path, not
    // empty strings and zeros.
    QCOMPARE(QString::fromStdString(stats.codec), QStringLiteral("H.264"));
    QVERIFY2(!stats.decoderBackend.empty(), "a live decoder must name its backend");
    QVERIFY2(stats.codedWidth > 0 && stats.codedHeight > 0,
             qPrintable(QStringLiteral("coded %1x%2").arg(stats.codedWidth).arg(stats.codedHeight)));
    QVERIFY2(stats.displayWidth > 0 && stats.displayHeight > 0,
             qPrintable(QStringLiteral("display %1x%2").arg(stats.displayWidth).arg(stats.displayHeight)));
    worker.stop();
}

void TestReceiverWorkerIntegration::statsReportMeasuredDecodeTimeAndAudioOffset()
{
    // decode_ms is the real time spent in the decoder calls for the most recent access unit. The
    // scripted decoder sleeps 15 ms so a fabricated 0 or a clock that is not running is impossible.
    {
        ReceiverWorker worker;
        std::string error;
        QVERIFY2(worker.initialize(&error), error.c_str());
        auto signaling = std::make_unique<FakeSignaling>();
        worker.setSignalingPort(std::move(signaling));
        worker.setFrameSink(std::make_unique<StubFrameSink>());
        worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));
        auto decoder = std::make_unique<ScriptedDecoder>(worker.device(), 320, 180, 1);
        decoder->setDecodeDelayMs(15);
        worker.setDecoderForTesting(std::move(decoder), 0, 0);

        WorkerConfig config;
        config.streamId = "measured-stats";
        config.senderName = "SpoutPut: measured-stats";
        QVERIFY2(worker.start(config, &error), error.c_str());
        QVERIFY2(worker.openVideoPath(config, &error), error.c_str());
        QVERIFY2(!worker.stats().decodeMs.has_value(),
                 "before any access unit is processed decode_ms must be unmeasured");
        QVERIFY2(worker.pump(1000), "the first frame must publish");
        const auto stats = worker.stats();
        QVERIFY2(stats.decodeMs.has_value(), "a processed access unit must report a decode time");
        QVERIFY2(*stats.decodeMs >= 10.0,
                 qPrintable(QStringLiteral("decode_ms %1 was below the decoder's 15 ms cost")
                                .arg(*stats.decodeMs)));
        QVERIFY2(*stats.decodeMs < 5000.0,
                 qPrintable(QStringLiteral("decode_ms %1 is implausible").arg(*stats.decodeMs)));

        // Closing the video path clears the measurement: no decoder is live any more.
        worker.closeVideoPath();
        QVERIFY(!worker.stats().decodeMs.has_value());
        worker.stop();
    }

    // av_offset_ms is the renderer's real measured offset; unavailable stays nullopt, while a
    // measured zero is a value.
    {
        ReceiverWorker worker;
        auto output = std::make_unique<RecordingAudioOutput>();
        RecordingAudioOutput *recorder = output.get();
        worker.setAudioOutput(std::move(output));
        worker.setAudioSource(std::make_unique<ScriptedAudioSource>(std::vector<WorkerAudioPacket>{}));

        WorkerConfig config;
        config.streamId = "measured-offset";
        config.senderName = "SpoutPut: measured-offset";
        std::string error;
        QVERIFY2(worker.openAudioPath(config, &error), error.c_str());
        QVERIFY2(!worker.stats().avOffsetMs.has_value(),
                 "an output with no measured clock must report av_offset_ms as unavailable");
        recorder->reportedOffset = -12;
        QVERIFY(worker.stats().avOffsetMs.has_value());
        QCOMPARE(*worker.stats().avOffsetMs, -12.0);
        recorder->reportedOffset = 0;
        QVERIFY2(worker.stats().avOffsetMs.has_value(),
                 "a measured zero offset is a measurement, not an absent value");
        QCOMPARE(*worker.stats().avOffsetMs, 0.0);
        recorder->reportedOffset.reset();
        QVERIFY(!worker.stats().avOffsetMs.has_value());
        worker.stop();
    }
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

    // One tick drains the packet, holds the loss, then conceals the tail when the queue is empty.
    QVERIFY(worker.pumpAudio());
    // The tail concealment happens in that same tick: the queue is empty right after the loss.
    QVERIFY(!worker.pumpAudio());  // drained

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

    // 03#19: the reopen reset the fake to defaults (as a fresh endpoint would), so the worker must
    // have re-applied the card's values afterwards - reaching 40 %/muted only via writes that come
    // after the open event.
    QCOMPARE(recorder->volumePercent, 40.0f);
    QVERIFY(recorder->muted);
    std::size_t lastOpen = 0;
    std::size_t lastVolume = 0;
    std::size_t lastMute = 0;
    for (std::size_t index = 0; index < recorder->events.size(); ++index) {
        const std::string &event = recorder->events[index];
        if (event.rfind("open:", 0) == 0) {
            lastOpen = index;
        } else if (event.rfind("volume:", 0) == 0) {
            lastVolume = index;
        } else if (event.rfind("mute:", 0) == 0) {
            lastMute = index;
        }
    }
    QVERIFY2(lastVolume > lastOpen, "volume was not re-applied after the device reopen");
    QVERIFY2(lastMute > lastOpen, "mute was not re-applied after the device reopen");
    QCOMPARE(recorder->events[lastVolume], std::string("volume:40.000000"));
    QCOMPARE(recorder->events[lastMute], std::string("mute:1"));
    QVERIFY(worker.audioError().empty());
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
    // Owned by a hidden window: no taskbar button, but OBS still lists the window.
    QVERIFY(GetWindow(window, GW_OWNER) != nullptr);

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

void TestReceiverWorkerIntegration::audioQueueMeasuresGapsWithTheLearnedPacketLength()
{
    ReceiverWorker worker;
    // Opus TOC 0x40: config 8 (SILK WB, 10 ms), code 0 (one frame). 10 ms at 48 kHz is 480 ticks.
    const std::uint8_t payload[2] = {0x40, 0xFF};

    // 10 ms at 48 kHz is 480 timestamp units.
    worker.pushAudioRtpForTesting(0, payload, sizeof payload);
    worker.pushAudioRtpForTesting(480, payload, sizeof payload);
    worker.pushAudioRtpForTesting(960, payload, sizeof payload);
    auto packets = worker.drainAudioPacketsForTesting();
    QCOMPARE(packets.size(), std::size_t{3});
    for (const auto &packet : packets) {
        QVERIFY(!packet.lost);
    }
    QCOMPARE(packets[1].ptsMicroseconds, std::int64_t{10000});
    QCOMPARE(packets[2].ptsMicroseconds, std::int64_t{20000});

    // A 40 ms jump is four packet lengths, so three frames are missing.
    worker.pushAudioRtpForTesting(960 + (4 * 480), payload, sizeof payload);
    packets = worker.drainAudioPacketsForTesting();
    QCOMPARE(packets.size(), std::size_t{4});
    QVERIFY(packets[0].lost);
    QVERIFY(packets[1].lost);
    QVERIFY(packets[2].lost);
    QVERIFY(!packets[3].lost);
    QCOMPARE(packets[3].ptsMicroseconds, std::int64_t{60000});

    // The gap must not have inflated the learned length: a 20 ms jump still reports one missing
    // frame. With the old code frameDurationUs_ became 40 ms here, so 20 ms read as consecutive and
    // PLC/FEC never fired again.
    worker.pushAudioRtpForTesting(960 + (4 * 480) + 960, payload, sizeof payload);
    packets = worker.drainAudioPacketsForTesting();
    QCOMPARE(packets.size(), std::size_t{2});
    QVERIFY(packets[0].lost);
    QVERIFY(!packets[1].lost);
}

void TestReceiverWorkerIntegration::audioQueueUsesTheOpusPacketDurationNotAFixedTenMs()
{
    ReceiverWorker worker;
    // Opus TOC 0xF8: config 31 (CELT FB), code 0 - one 20 ms frame. A 20 ms publisher must not look
    // like a 10 ms stream with a gap before every packet (review t1 H1).
    const std::uint8_t payload[2] = {0xF8, 0xFF};
    worker.pushAudioRtpForTesting(0, payload, sizeof payload);
    worker.pushAudioRtpForTesting(960, payload, sizeof payload);
    worker.pushAudioRtpForTesting(1920, payload, sizeof payload);
    auto packets = worker.drainAudioPacketsForTesting();
    QCOMPARE(packets.size(), std::size_t{3});
    for (const auto &packet : packets) {
        QVERIFY2(!packet.lost, "a 20 ms stream produced a fake loss on a consecutive packet");
    }
    QCOMPARE(packets[1].ptsMicroseconds, std::int64_t{20000});
    QCOMPARE(packets[2].ptsMicroseconds, std::int64_t{40000});

    // A 60 ms jump is three 20 ms frames, so two frames are missing and one packet follows.
    worker.pushAudioRtpForTesting(1920 + 3 * 960, payload, sizeof payload);
    packets = worker.drainAudioPacketsForTesting();
    QCOMPARE(packets.size(), std::size_t{3});
    QVERIFY(packets[0].lost);
    QVERIFY(packets[1].lost);
    QVERIFY(!packets[2].lost);
    QCOMPARE(packets[2].ptsMicroseconds, std::int64_t{100000});

    // Hybrid SWB/FB: TOCs 0x60/0x68 (configs 12/13) and 0x70/0x78 (configs 14/15) are 10/20 ms
    // alternately. Config 14/15 used to index past the two-entry duration table instead of wrapping.
    struct HybridCase {
        std::uint8_t toc;
        std::uint32_t rtpSamples;
        std::int64_t durationUs;
    };
    const HybridCase hybrids[] = {
        {0x60, 480, 10000},
        {0x68, 960, 20000},
        {0x70, 480, 10000},
        {0x78, 960, 20000},
    };
    for (const HybridCase &testCase : hybrids) {
        ReceiverWorker hybridWorker;
        const std::uint8_t hybridPayload[2] = {testCase.toc, 0xFF};
        hybridWorker.pushAudioRtpForTesting(0, hybridPayload, sizeof hybridPayload);
        hybridWorker.pushAudioRtpForTesting(testCase.rtpSamples, hybridPayload, sizeof hybridPayload);
        hybridWorker.pushAudioRtpForTesting(2 * testCase.rtpSamples, hybridPayload,
                                             sizeof hybridPayload);
        const std::vector<WorkerAudioPacket> hybridPackets =
            hybridWorker.drainAudioPacketsForTesting();
        QCOMPARE(hybridPackets.size(), std::size_t{3});
        for (const WorkerAudioPacket &packet : hybridPackets) {
            QVERIFY2(!packet.lost, "a Hybrid packet produced a fake loss on a consecutive packet");
        }
        QCOMPARE(hybridPackets[1].ptsMicroseconds, testCase.durationUs);
        QCOMPARE(hybridPackets[2].ptsMicroseconds, 2 * testCase.durationUs);
    }
}

void TestReceiverWorkerIntegration::audioQueueKeepsTheClockMonotonicAcrossWrapAndReorder()
{
    ReceiverWorker worker;
    const std::uint8_t payload[1] = {0x00};

    // Timestamps just below the 32-bit wrap; the next packet wraps to a small value (512 frames,
    // 10666 us). A real wrap must be a small forward delta, not a 24.8 hour jump.
    worker.pushAudioRtpForTesting(0xFFFFFF00U, payload, sizeof payload);
    worker.pushAudioRtpForTesting(0x00000100U, payload, sizeof payload);
    auto packets = worker.drainAudioPacketsForTesting();
    QCOMPARE(packets.size(), std::size_t{2});
    QVERIFY(!packets[0].lost);
    QVERIFY(!packets[1].lost);
    QCOMPARE(packets[1].ptsMicroseconds, std::int64_t{10666});

    // Out of order: an earlier timestamp is not a gap and must not move the clock.
    worker.pushAudioRtpForTesting(0x000000F0U, payload, sizeof payload);
    packets = worker.drainAudioPacketsForTesting();
    QCOMPARE(packets.size(), std::size_t{1});
    QVERIFY(!packets[0].lost);
    QCOMPARE(packets[0].ptsMicroseconds, std::int64_t{10666});

    // The next in-order packet is still measured from the newest anchor (480 frames = 10 ms).
    worker.pushAudioRtpForTesting(0x00000100U + 480U, payload, sizeof payload);
    packets = worker.drainAudioPacketsForTesting();
    QCOMPARE(packets.size(), std::size_t{1});
    QVERIFY(!packets[0].lost);
    QCOMPARE(packets[0].ptsMicroseconds, std::int64_t{20666});
}

void TestReceiverWorkerIntegration::setBufferReachesTheLivePipelineAndAudioAttaches()
{
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    QVERIFY(!worker.audioTrackAttached());

    auto port = std::make_unique<FakeSignaling>();
    FakeSignaling *portRaw = port.get();
    worker.setSignalingPort(std::move(port));

    WorkerConfig config;
    config.streamId = "abc123";
    config.room = "myroom";
    config.senderName = "SpoutPutTestBuffer";
    config.bufferMs = 60;
    QVERIFY2(worker.openVideoPath(config, &error), error.c_str());
    QCOMPARE(worker.effectiveBufferMs(), 60);  // no track yet: the configured value is in force

    const std::string offer = makeLocalOffer(/*withAudio=*/true);
    QVERIFY2(!offer.empty(), "the local publisher could not produce an offer");
    portRaw->deliverOffer(offer);

    // The session answered the audio m-line recvonly and surfaced the track, so the worker attached
    // its Opus depacketizer without a room or a socket (03#3 audio).
    QVERIFY2(worker.audioTrackAttached(), "the received audio track was not attached");
    // The video track created the receive pipeline; a runtime buffer update must reach it, not only
    // the config the next start would read.
    worker.setBuffer(120);
    QCOMPARE(worker.effectiveBufferMs(), 120);
    QCOMPARE(worker.config().bufferMs, 120);
    worker.setBuffer(900);  // clamped
    QCOMPARE(worker.effectiveBufferMs(), 250);
    worker.closeVideoPath();
}

void TestReceiverWorkerIntegration::packedAlphaLayoutFollowsTheAnnouncement()
{
    // What a packed-sbs-v1 publisher describes: carrier "2w" is colour left / mask right, with the
    // packed and display sizes it announced.
    PackedAlphaMeta packed;
    packed.carrier = "2w";
    packed.layout = "sbs-h";
    packed.packedW = 2560;
    packed.packedH = 720;
    packed.displayW = 1280;
    packed.displayH = 720;
    const PackedAlphaLayout layout = versus::receiver::packedAlphaLayoutFrom(packed);
    QVERIFY(layout.packed);
    QCOMPARE(layout.packedWidth, 2560);
    QCOMPARE(layout.packedHeight, 720);
    QCOMPARE(layout.displayWidth, 1280);
    QCOMPARE(layout.displayHeight, 720);

    // A publisher that only names the layout still describes itself.
    PackedAlphaMeta layoutOnly;
    layoutOnly.layout = "sbs-h";
    QVERIFY(versus::receiver::packedAlphaLayoutFrom(layoutOnly).packed);

    // No announcement at all is opaque: the worker must not guess SBS and halve the picture.
    const PackedAlphaLayout opaque = versus::receiver::packedAlphaLayoutFrom(PackedAlphaMeta{});
    QVERIFY(!opaque.packed);
    QCOMPARE(opaque.packedWidth, 0);
    QCOMPARE(opaque.displayWidth, 0);

    // A plain-frame carrier is opaque even when it announces sizes.
    PackedAlphaMeta plain;
    plain.carrier = "1w";
    plain.layout = "opaque";
    plain.packedW = 1280;
    plain.displayW = 1280;
    QVERIFY(!versus::receiver::packedAlphaLayoutFrom(plain).packed);
}

void TestReceiverWorkerIntegration::unpackControlsReachTheUnpacker()
{
    // Review 04#20: the worker constructed UnpackParams and then overwrote split with a hardcoded 0.5,
    // so nothing an operator set could reach the shader. The values are live atomics now: setUnpackParams
    // is the set_unpack path, and the same numbers are what the pump thread reads per frame.
    ReceiverWorker worker;
    QCOMPARE(worker.unpackSplitFraction(), 0.5);
    QCOMPARE(worker.unpackLimitedRange(), true);
    QCOMPARE(worker.unpackAlphaGain(), 1.0);
    QCOMPARE(worker.unpackAlphaLift(), 0.0);

    worker.setUnpackParams(0.55, false, 1.5, 0.25);
    QCOMPARE(worker.unpackSplitFraction(), 0.55);
    QCOMPARE(worker.unpackLimitedRange(), false);
    QCOMPARE(worker.unpackAlphaGain(), 1.5);
    QCOMPARE(worker.unpackAlphaLift(), 0.25);

    // The worker clamps like the supervisor, so a value that slipped past the decoder still cannot push
    // the shader outside the band it was designed for.
    worker.setUnpackParams(0.99, true, -3.0, 7.0);
    QCOMPARE(worker.unpackSplitFraction(), 0.60);
    QCOMPARE(worker.unpackAlphaGain(), 0.0);
    QCOMPARE(worker.unpackAlphaLift(), 1.0);

    // Initial Start unpack controls must also reach the live atomics (review 03#5).
    WorkerConfig startConfig;
    startConfig.streamId = "unpack-start";
    startConfig.splitFraction = 0.44;
    startConfig.limitedRange = false;
    startConfig.alphaGain = 2.25;
    startConfig.alphaLift = -0.35;
    std::string error;
    QVERIFY2(worker.start(startConfig, &error), error.c_str());
    QCOMPARE(worker.unpackSplitFraction(), 0.44);
    QCOMPARE(worker.unpackLimitedRange(), false);
    QCOMPARE(worker.unpackAlphaGain(), 2.25);
    QCOMPARE(worker.unpackAlphaLift(), -0.35);
    worker.stop();
}

void TestReceiverWorkerIntegration::unacknowledgedStreamsStayOpaque()
{
    // 03#3: the worker defaulted packedAlpha = true and halved an unacknowledged opaque stream. The
    // safe layout is the default; t27's per-card "sender packs SBS" switch (config.packedAlpha) is the
    // only explicit way to start packed, and only an acknowledged packed-sbs-v1 announcement may turn
    // SBS on without it (the switch itself is covered by openVideoPathUsesTheCardSbsDeclaration).
    const WorkerConfig defaults;
    QVERIFY2(!defaults.packedAlpha,
             "the default WorkerConfig assumes SBS and would halve an opaque stream");

    // The unacknowledged half with a real answer: the announcement is recorded, its ack never leaves,
    // and a W x H frame must publish at its own size instead of being cut in half.
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    auto sink = std::make_unique<StubFrameSink>();
    StubFrameSink *sinkRaw = sink.get();
    worker.setFrameSink(std::move(sink));
    QVERIFY(worker.device() != nullptr);
    worker.setDecoderForTesting(
        std::make_unique<ScriptedDecoder>(worker.device(), 320, 180, 1), 0, 0);

    auto port = std::make_unique<FakeSignaling>();
    FakeSignaling *portRaw = port.get();
    worker.setSignalingPort(std::move(port));

    WorkerConfig config;
    config.streamId = "opaque-unacknowledged";
    config.senderName = "SpoutPutOpaqueSession";
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY2(!worker.packedAlpha(), "a worker started from defaults must be opaque");
    QVERIFY2(worker.openVideoPath(config, &error), error.c_str());

    const std::string offer = makeLocalOffer(/*withAudio=*/false);
    QVERIFY2(!offer.empty(), "the local publisher could not produce an offer");
    portRaw->deliverOffer(offer);

    PackedAlphaMeta meta;
    meta.carrier = "2w";
    meta.layout = "sbs-h";
    meta.packedW = 2560;
    meta.packedH = 720;
    meta.displayW = 1280;
    meta.displayH = 720;
    meta.gen = 1;
    worker.session()->setDataChannelSenderForTesting([](std::string_view) { return false; });
    worker.session()->handleDataChannelMessage(
        versus::receiver::encodePackedAlphaSend(worker.session()->videoMid(), meta));
    QVERIFY2(!worker.session()->alphaAcknowledged(),
             "an acknowledgement that never left must not grant the packed layout");
    QCOMPARE(worker.session()->alphaMeta().carrier, std::string("2w"));

    worker.applyPackedAlphaAnnouncement();
    QVERIFY2(!worker.packedAlphaApplied(), "an unacknowledged announcement must not be applied");
    QVERIFY2(!worker.packedAlpha(), "an unacknowledged stream must stay opaque");
    QCOMPARE(worker.config().announcedPackedWidth, 0);

    // Opaque 320x180 in, 320x180 out: the SBS layout would halve it to 160x180.
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));
    QVERIFY2(worker.pump(1000), "a W x H frame must publish");
    QCOMPARE(worker.state(), WorkerState::Live);
    QCOMPARE(sinkRaw->lastFrame.width, 320);
    QCOMPARE(sinkRaw->lastFrame.height, 180);
    QCOMPARE(worker.displayWidth(), 320);
    QCOMPARE(worker.displayHeight(), 180);
    QCOMPARE(worker.config().announcedPackedWidth, 0);
    worker.stop();
}

void TestReceiverWorkerIntegration::oneAccessUnitPublishingTwoFramesCountsOnceAccepted()
{
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    QVERIFY(worker.device() != nullptr);

    auto decoder = std::make_unique<ScriptedDecoder>(worker.device(), 320, 180, 2);
    ScriptedDecoder *script = decoder.get();
    worker.setDecoderForTesting(std::move(decoder), 0, 0);
    auto sink = std::make_unique<StubFrameSink>();
    StubFrameSink *sinkRaw = sink.get();
    worker.setFrameSink(std::move(sink));
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(2));

    WorkerConfig config;
    config.streamId = "multi-frame";
    QVERIFY2(worker.start(config, &error), error.c_str());

    // One access unit, two decoded frames: both are published, and the unit is accepted exactly once.
    QVERIFY2(worker.pump(1000), "the first unit must publish");
    QCOMPARE(worker.framesFetched(), std::uint64_t{1});
    QCOMPARE(worker.framesSubmitted(), std::uint64_t{2});
    QCOMPARE(worker.framesUnpacked(), std::uint64_t{2});
    QCOMPARE(worker.stats().framesDropped, std::uint64_t{0});
    QCOMPARE(sinkRaw->operations.size(), std::size_t{2});
    QCOMPARE(sinkRaw->operations[0], std::string("frame:320x180"));

    // A refused unit is one drop, not two: the accepted count is per access unit, so a second frame
    // from the first unit cannot mask a real drop.
    script->failNextUnit();
    QVERIFY(!worker.pump(1100));
    QCOMPARE(worker.framesFetched(), std::uint64_t{2});
    QCOMPARE(worker.framesSubmitted(), std::uint64_t{2});
    QCOMPARE(worker.stats().framesDropped, std::uint64_t{1});
    worker.stop();
}

void TestReceiverWorkerIntegration::audioBurstLossConcealsEveryGapButTheLast()
{
    const auto packets = encodeOpusPackets(960);  // two 10 ms packets
    QCOMPARE(packets.size(), std::size_t{2});

    // Three consecutive lost packets: Opus in-band FEC recovers only the single frame the following
    // packet describes, so the two earlier frames must be concealed (N - 1).
    std::vector<WorkerAudioPacket> scripted;
    scripted.push_back(packets[0]);
    for (int gap = 0; gap < 3; ++gap) {
        WorkerAudioPacket lost;
        lost.lost = true;
        lost.ptsMicroseconds = 10000 * (gap + 1);
        scripted.push_back(lost);
    }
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
    QVERIFY(worker.pumpAudio());

    QCOMPARE(worker.audioConcealedFrames(), std::uint64_t{2 * 480});
    QCOMPARE(worker.audioFecDecodes(), std::uint64_t{1});
    QCOMPARE(worker.audioFramesSubmitted(), std::uint64_t{5 * 480});
    QCOMPARE(recorder->blocks.size(), std::size_t{5});
    worker.stop();
}

void TestReceiverWorkerIntegration::fatalSinkRefusalFailsTheWorker()
{
    // A sink that refuses the second frame, as SpoutVideoSink does on a `_1` name collision: the
    // worker has already published a frame and is Live, and must still go Failed on the refusal.
    {
        ReceiverWorker worker;
        std::string error;
        QVERIFY2(worker.initialize(&error), error.c_str());
        auto sink = std::make_unique<FatalFrameSink>(1);
        FatalFrameSink *sinkRaw = sink.get();
        worker.setFrameSink(std::move(sink));
        worker.setDecoderForTesting(
            std::make_unique<ScriptedDecoder>(worker.device(), 320, 180, 2), 0, 0);
        worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));

        WorkerConfig config;
        config.streamId = "fatal-after-frame";
        QVERIFY2(worker.start(config, &error), error.c_str());
        QVERIFY2(!worker.pump(1000), "a fatal refusal must end the pump even after a publish");
        QCOMPARE(sinkRaw->published(), 1);
        QCOMPARE(worker.framesSubmitted(), std::uint64_t{1});
        QCOMPARE(worker.state(), WorkerState::Failed);
        QVERIFY2(worker.stateDetail().find("name rejected") != std::string::npos,
                 worker.stateDetail().c_str());
        worker.stop();
    }

    // The same refusal on the very first frame: nothing published, still Failed.
    {
        ReceiverWorker worker;
        std::string error;
        QVERIFY2(worker.initialize(&error), error.c_str());
        auto sink = std::make_unique<FatalFrameSink>(0);
        FatalFrameSink *sinkRaw = sink.get();
        worker.setFrameSink(std::move(sink));
        worker.setDecoderForTesting(
            std::make_unique<ScriptedDecoder>(worker.device(), 320, 180, 1), 0, 0);
        worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));

        WorkerConfig config;
        config.streamId = "fatal-first-frame";
        QVERIFY2(worker.start(config, &error), error.c_str());
        QVERIFY(!worker.pump(1000));
        QCOMPARE(sinkRaw->published(), 0);
        QCOMPARE(worker.state(), WorkerState::Failed);
        QVERIFY2(worker.stateDetail().find("name rejected") != std::string::npos,
                 worker.stateDetail().c_str());
        worker.stop();
    }
}

void TestReceiverWorkerIntegration::rejectsAnInvalidDecodedTextureSlice()
{
    // An out-of-range array slice must fail the frame by name instead of falling through to the
    // staging copy, where the dropped copy would publish stale staging memory as a frame.
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    auto sink = std::make_unique<StubFrameSink>();
    StubFrameSink *sinkRaw = sink.get();
    worker.setFrameSink(std::move(sink));
    auto decoder = std::make_unique<ScriptedDecoder>(worker.device(), 320, 180, 1);
    decoder->setArraySlice(-1);
    worker.setDecoderForTesting(std::move(decoder), 0, 0);
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));

    WorkerConfig config;
    config.streamId = "invalid-slice";
    config.packedAlpha = false;
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY2(!worker.pump(1000), "an out-of-range slice must not publish");
    QCOMPARE(worker.state(), WorkerState::Failed);
    QVERIFY2(worker.videoError().find("slice") != std::string::npos, worker.videoError().c_str());
    QVERIFY2(sinkRaw->operations.empty(), "no frame may reach the sink from an invalid slice");
    worker.stop();
}

void TestReceiverWorkerIntegration::stagesOddFourTwoZeroVisibleDimensions()
{
    // Odd visible dimensions are legal for an opaque stream, but NV12/P010 staging textures require
    // even dimensions. The staging copy has to round the resource up and copy a coverable rectangle.
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    auto sink = std::make_unique<StubFrameSink>();
    StubFrameSink *sinkRaw = sink.get();
    worker.setFrameSink(std::move(sink));
    worker.setDecoderForTesting(
        std::make_unique<CroppedDecoder>(worker.device(), 16, 16, 2, 2, 7, 7), 0, 0);
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));

    WorkerConfig config;
    config.streamId = "odd-staging";
    config.packedAlpha = false;
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY2(worker.pump(1000), worker.videoError().c_str());
    QCOMPARE(worker.state(), WorkerState::Live);
    QCOMPARE(sinkRaw->lastFrame.width, 7);
    QCOMPARE(sinkRaw->lastFrame.height, 7);
    QCOMPARE(worker.stagedSliceFrames(), std::uint64_t{1});

    FixtureResult pixel;
    readTextureTopLeft(worker.device(), sinkRaw->lastFrame.texture, pixel);
    QVERIFY2(pixel.blue > 80,
             qPrintable(QStringLiteral("published top-left blue %1 is the uncropped corner")
                            .arg(int(pixel.blue))));
    QCOMPARE(int(pixel.alpha), 255);
    worker.stop();
}

void TestReceiverWorkerIntegration::rejectsOddFourTwoZeroCropOrigins()
{
    // A 4:2:0 chroma block spans two rows and columns, so an odd crop origin cannot be staged
    // without resampling. It must fail by name instead of issuing an unaligned copy.
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    auto sink = std::make_unique<StubFrameSink>();
    StubFrameSink *sinkRaw = sink.get();
    worker.setFrameSink(std::move(sink));
    worker.setDecoderForTesting(
        std::make_unique<CroppedDecoder>(worker.device(), 16, 16, 3, 3, 6, 6), 0, 0);
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));

    WorkerConfig config;
    config.streamId = "odd-crop";
    config.packedAlpha = false;
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY(!worker.pump(1000));
    QCOMPARE(worker.state(), WorkerState::Failed);
    QVERIFY2(worker.videoError().find("chroma-aligned") != std::string::npos,
             worker.videoError().c_str());
    QVERIFY2(sinkRaw->operations.empty(), "an unaligned crop must not publish a frame");
    worker.stop();
}

void TestReceiverWorkerIntegration::refusedGeometryFailsTheWorker()
{
    // 03#11: a geometry refusal is terminal too, including when the decoder is live - the old worker
    // stayed Starting while every frame failed.
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    worker.setFrameSink(std::make_unique<StubFrameSink>());
    worker.setDecoderForTesting(
        std::make_unique<ScriptedDecoder>(worker.device(), 320, 180, 1), 320, 180);
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));

    // packed 320x180 with display 160x90 describes 2W x 2H, which this wire format never carries.
    WorkerConfig config;
    config.streamId = "bad-geometry";
    config.announcedPackedWidth = 320;
    config.announcedPackedHeight = 180;
    config.announcedDisplayWidth = 160;
    config.announcedDisplayHeight = 90;
    QVERIFY2(worker.start(config, &error), error.c_str());

    QVERIFY(!worker.pump(1000));
    QCOMPARE(worker.state(), WorkerState::Failed);
    QVERIFY2(worker.stateDetail().find("not W x H") != std::string::npos,
             worker.stateDetail().c_str());
    worker.stop();
}

void TestReceiverWorkerIntegration::openAudioPathKeepsTheNegotiatedVideoState()
{
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    auto output = std::make_unique<RecordingAudioOutput>();
    worker.setAudioOutput(std::move(output));

    auto port = std::make_unique<FakeSignaling>();
    FakeSignaling *portRaw = port.get();
    worker.setSignalingPort(std::move(port));

    WorkerConfig videoConfig;
    videoConfig.streamId = "stream-av1";
    videoConfig.senderName = "SpoutPutNegotiated";
    QVERIFY2(worker.start(videoConfig, &error), error.c_str());
    QVERIFY2(worker.openVideoPath(videoConfig, &error), error.c_str());

    const std::string offer =
        makeLocalOffer(/*withAudio=*/true, versus::receiver::ViewerCodec::AV1);
    QVERIFY2(!offer.empty(), "the local publisher could not produce an AV1 offer");
    portRaw->deliverOffer(offer);
    QCOMPARE(worker.videoCodec(), VideoCodec::AV1);
    QVERIFY(worker.audioTrackAttached());
    QVERIFY(!worker.packedAlpha());

    // 03#4: openAudioPath() used to assign the whole config, resetting the codec the offer negotiated
    // to H.264 and packedAlpha to the audio Start's default. The audio-only settings may change; the
    // video path's negotiated state and identity may not.
    WorkerConfig audioConfig;
    audioConfig.packedAlpha = true;  // a hostile default: the audio Start cannot authorise SBS
    audioConfig.audioDeviceId = "{0.0.0.00000000}.{audio-device}";
    audioConfig.volume = 40;
    audioConfig.card = 2;
    QVERIFY2(worker.openAudioPath(audioConfig, &error), error.c_str());

    QCOMPARE(worker.videoCodec(), VideoCodec::AV1);
    QVERIFY2(!worker.packedAlpha(), "the audio Start must not re-enable the SBS layout");
    QCOMPARE(worker.config().senderName, std::string("SpoutPutNegotiated"));
    QCOMPARE(worker.config().streamId, std::string("stream-av1"));
    QCOMPARE(worker.config().volume, 40);
    QCOMPARE(worker.config().card, 2);
    worker.stop();

    // The cross-thread half of 03#4 (track callbacks racing the pump, and the AV1 handler holding a
    // raw `this`) needs a data-channel callback running concurrently under TSAN; this suite has no
    // such scheduler, so the deterministic half above is what a mutation is pinned to.
}

void TestReceiverWorkerIntegration::audioClockSurvivesAnAudioPathReopen()
{
    // 03#8's reopen ordering, at the worker level: re-opening the audio path is the reconnect the
    // worker performs on a device change, and it must keep the session's received queue and its
    // timestamp clock, so media time continues instead of restarting at zero.
    ReceiverWorker worker;
    auto output = std::make_unique<RecordingAudioOutput>();
    worker.setAudioOutput(std::move(output));
    auto port = std::make_unique<FakeSignaling>();
    FakeSignaling *portRaw = port.get();
    worker.setSignalingPort(std::move(port));

    WorkerConfig config;
    config.streamId = "clock-reconnect";
    config.senderName = "SpoutPutClock";
    std::string error;
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY2(worker.openVideoPath(config, &error), error.c_str());
    const std::string offer = makeLocalOffer(/*withAudio=*/true);
    QVERIFY2(!offer.empty(), "the local publisher could not produce an offer");
    portRaw->deliverOffer(offer);
    QVERIFY(worker.audioTrackAttached());

    const std::uint8_t payload[2] = {0x40, 0xFF};  // Opus TOC: one 10 ms frame
    worker.pushAudioRtpForTesting(0, payload, sizeof payload);
    worker.pushAudioRtpForTesting(480, payload, sizeof payload);
    auto packets = worker.drainAudioPacketsForTesting();
    QCOMPARE(packets.size(), std::size_t{2});
    QCOMPARE(packets[1].ptsMicroseconds, std::int64_t{10000});

    // The reopen: openAudioPath() closes the old output and keeps the attached RTP queue.
    QVERIFY2(worker.openAudioPath(config, &error), error.c_str());

    worker.pushAudioRtpForTesting(960, payload, sizeof payload);
    worker.pushAudioRtpForTesting(1440, payload, sizeof payload);
    packets = worker.drainAudioPacketsForTesting();
    QCOMPARE(packets.size(), std::size_t{2});
    QCOMPARE(packets[0].ptsMicroseconds, std::int64_t{20000});
    QCOMPARE(packets[1].ptsMicroseconds, std::int64_t{30000});
    worker.stop();
}

void TestReceiverWorkerIntegration::openVideoPathUsesTheCardSbsDeclaration()
{
    // The card's explicit "sender packs SBS" declaration sets the session's initial layout for an
    // unannounced publisher; an acknowledged packed-sbs-v1 announcement is the other layout source.
    // openVideoPath() must carry the declaration instead of forcing opaque.
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    auto port = std::make_unique<FakeSignaling>();
    FakeSignaling *portRaw = port.get();
    worker.setSignalingPort(std::move(port));

    // Default: an unannounced stream stays opaque.
    WorkerConfig config;
    config.streamId = "packed-default";
    config.senderName = "SpoutPutPackedDefault";
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY2(worker.openVideoPath(config, &error), error.c_str());
    QVERIFY2(!worker.packedAlpha(), "without the declaration an unannounced stream stays opaque");
    worker.closeVideoPath();

    // The card declared it: the config's flag is the initial layout.
    config.streamId = "packed-declared";
    config.packedAlpha = true;
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY2(worker.openVideoPath(config, &error), error.c_str());
    QVERIFY2(worker.packedAlpha(), "the explicit SBS declaration must be the initial layout");

    // A packed-sbs-v1 announcement decides the layout once acknowledged, even against the
    // declaration; one the viewer cannot acknowledge changes nothing. The announcement handshake is
    // active, so a peer that announces is honoured.
    const std::string offer = makeLocalOffer(/*withAudio=*/false);
    QVERIFY2(!offer.empty(), "the local publisher could not produce an offer");
    portRaw->deliverOffer(offer);
    PackedAlphaMeta opaqueMeta;
    opaqueMeta.carrier = "1w";
    opaqueMeta.layout = "opaque";
    opaqueMeta.packedW = 1280;
    opaqueMeta.packedH = 720;
    opaqueMeta.displayW = 1280;
    opaqueMeta.displayH = 720;
    opaqueMeta.gen = 1;
    worker.session()->setDataChannelSenderForTesting([](std::string_view) { return false; });
    worker.session()->handleDataChannelMessage(
        versus::receiver::encodePackedAlphaSend(worker.session()->videoMid(), opaqueMeta));
    QVERIFY(!worker.session()->alphaAcknowledged());
    worker.applyPackedAlphaAnnouncement();
    QVERIFY2(!worker.packedAlphaApplied(), "an unacknowledged announcement must not be applied");
    QVERIFY2(worker.packedAlpha(), "an unacknowledged announcement cannot overrule the declaration");

    worker.session()->setDataChannelSenderForTesting([](std::string_view) { return true; });
    worker.session()->handleDataChannelMessage(
        versus::receiver::encodePackedAlphaSend(worker.session()->videoMid(), opaqueMeta));
    QVERIFY(worker.session()->alphaAcknowledged());
    worker.applyPackedAlphaAnnouncement();
    QVERIFY(worker.packedAlphaApplied());
    QVERIFY2(!worker.packedAlpha(), "an acknowledged opaque announcement must clear the layout");
    QCOMPARE(worker.config().announcedPackedWidth, 1280);
    worker.stop();
}

void TestReceiverWorkerIntegration::senderPacksSbsUnpacksAnUnannouncedPackedFrame()
{
    // A scripted 640x180 packed texture. Declaration on: the published frame is W x H either from an
    // announcement-shaped geometry or, on the real 0.2.82 path, derived from the packed frame because
    // no announcement ever arrives. Declaration off: the same texture stays opaque at 2W x H.
    struct Case {
        bool declared;
        int announcedPackedWidth;
        int announcedPackedHeight;
        int announcedDisplayWidth;
        int announcedDisplayHeight;
        int expectedWidth;
        int expectedHeight;
    };
    const Case cases[] = {
        // Announcement-shaped geometry (not what a 0.2.82 publisher sends; the geometry is explicit).
        {true, 640, 180, 320, 180, 320, 180},
        // The real 0.2.82 path: declared SBS, no announcement at all, so the display width must come
        // from the derivation `sbs ? packedWidth / 2 : packedWidth`, not from announcedDisplayWidth.
        {true, 0, 0, 0, 0, 320, 180},
        // Undeclared and unannounced: opaque W x H in, opaque W x H out (no halving, no guessing).
        {false, 640, 180, 640, 180, 640, 180},
    };
    for (const Case &testCase : cases) {
        ReceiverWorker worker;
        std::string error;
        QVERIFY2(worker.initialize(&error), error.c_str());
        auto sink = std::make_unique<StubFrameSink>();
        StubFrameSink *sinkRaw = sink.get();
        worker.setFrameSink(std::move(sink));
        // The seam's geometry is what prepareVideoPath() must treat as already prepared: it matches
        // the announced packed size, so an unannounced case prepares at 0x0 and the derivation runs.
        worker.setDecoderForTesting(
            std::make_unique<ScriptedDecoder>(worker.device(), 640, 180, 1),
            testCase.announcedPackedWidth, testCase.announcedPackedHeight);
        worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));

        WorkerConfig config;
        config.streamId = testCase.declared ? "packed-declared" : "packed-opaque";
        config.packedAlpha = testCase.declared;
        config.announcedPackedWidth = testCase.announcedPackedWidth;
        config.announcedPackedHeight = testCase.announcedPackedHeight;
        config.announcedDisplayWidth = testCase.announcedDisplayWidth;
        config.announcedDisplayHeight = testCase.announcedDisplayHeight;
        QVERIFY2(worker.start(config, &error), error.c_str());
        QVERIFY2(worker.pump(1000), "the packed frame must publish");
        QCOMPARE(worker.state(), WorkerState::Live);
        QCOMPARE(sinkRaw->lastFrame.width, testCase.expectedWidth);
        QCOMPARE(sinkRaw->lastFrame.height, testCase.expectedHeight);
        QCOMPARE(worker.displayWidth(), testCase.expectedWidth);
        QCOMPARE(worker.displayHeight(), testCase.expectedHeight);
        QCOMPARE(worker.packedAlpha(), testCase.declared);
        worker.stop();
    }

    // A geometry the declaration contradicts is refused by name instead of being published.
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    worker.setFrameSink(std::make_unique<StubFrameSink>());
    worker.setDecoderForTesting(
        std::make_unique<ScriptedDecoder>(worker.device(), 640, 180, 1), 640, 180);
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));

    WorkerConfig config;
    config.streamId = "packed-contradiction";
    config.packedAlpha = true;
    config.announcedPackedWidth = 640;
    config.announcedPackedHeight = 180;
    config.announcedDisplayWidth = 640;  // W x H, not 2W x H: the declaration says otherwise
    config.announcedDisplayHeight = 180;
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY(!worker.pump(1000));
    QCOMPARE(worker.state(), WorkerState::Failed);
    QVERIFY2(worker.stateDetail().find("not 2W x H") != std::string::npos,
             worker.stateDetail().c_str());
    worker.stop();
}

void TestReceiverWorkerIntegration::deviceEnablesVideoSupportWhereSupported()
{
    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    QVERIFY(worker.device() != nullptr);

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    Microsoft::WRL::ComPtr<ID3D11Device> probe;
    const bool hostSupportsVideo = SUCCEEDED(D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels,
        static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, probe.GetAddressOf(), nullptr,
        nullptr));
    if (hostSupportsVideo) {
        QVERIFY2((worker.device()->GetCreationFlags() & D3D11_CREATE_DEVICE_VIDEO_SUPPORT) != 0,
                 "worker device must include D3D11_CREATE_DEVICE_VIDEO_SUPPORT when supported");
    }
}

void TestReceiverWorkerIntegration::firstFrameTimeoutIncludesDecoderTakeError()
{
    class DecodeTakeFailDecoder final : public versus::receiver::VideoDecoder {
      public:
        bool init(ID3D11Device *, VideoCodec, int, int) override { return true; }
        bool decode(const std::uint8_t *, std::size_t, std::int64_t) override { return true; }
        std::optional<versus::receiver::DecodedFrame> take() override { return std::nullopt; }
        DecoderBackend backend() const override { return DecoderBackend::Ffmpeg; }
        std::string lastError() const override
        {
            return "avcodec_receive_frame failed (-542398533)";
        }
    };

    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    worker.setFrameSink(std::make_unique<StubFrameSink>());
    worker.setDecoderForTesting(std::make_unique<DecodeTakeFailDecoder>(), 0, 0);
    worker.setAccessUnitSource(std::make_unique<FakeAccessUnitSource>(1));

    WorkerConfig config;
    config.streamId = "decode-take-error";
    QVERIFY2(worker.start(config, &error), error.c_str());
    QVERIFY(!worker.pump(1000));
    QCOMPARE(worker.state(), WorkerState::Starting);
    QVERIFY2(worker.videoError().find("avcodec_receive_frame failed (-542398533)") !=
                 std::string::npos,
             worker.videoError().c_str());

    QVERIFY(!worker.pump(1000 + ReceiverWorker::kFirstFrameTimeoutMs));
    QCOMPARE(worker.state(), WorkerState::Failed);
    QVERIFY2(worker.stateDetail().find("no first frame within") != std::string::npos,
             worker.stateDetail().c_str());
    QVERIFY2(worker.stateDetail().find("avcodec_receive_frame failed (-542398533)") !=
                 std::string::npos,
             worker.stateDetail().c_str());
    worker.stop();
}

void TestReceiverWorkerIntegration::skipsPreKeyframeAccessUnitsUntilFirstKeyframe()
{
    class ScriptedKeyframeSource final : public WorkerAccessUnitSource {
      public:
        explicit ScriptedKeyframeSource(std::vector<WorkerAccessUnit> units)
            : units_(std::move(units))
        {
        }

        bool next(WorkerAccessUnit &unit) override
        {
            if (index_ >= units_.size()) {
                return false;
            }
            unit = units_[index_++];
            return true;
        }

      private:
        std::vector<WorkerAccessUnit> units_;
        std::size_t index_ = 0;
    };

    class CountingDecoder final : public versus::receiver::VideoDecoder {
      public:
        CountingDecoder(ID3D11Device *device, int width, int height)
            : inner_(device, width, height, 1)
        {
        }

        bool init(ID3D11Device *device, VideoCodec codec, int width, int height) override
        {
            return inner_.init(device, codec, width, height);
        }

        bool decode(const std::uint8_t *data, std::size_t size, std::int64_t ptsUs) override
        {
            ++decodeCalls;
            return inner_.decode(data, size, ptsUs);
        }

        std::optional<DecodedFrame> take() override { return inner_.take(); }
        DecoderBackend backend() const override { return inner_.backend(); }
        std::string lastError() const override { return inner_.lastError(); }

        int decodeCalls = 0;

      private:
        ScriptedDecoder inner_;
    };

    ReceiverWorker worker;
    std::string error;
    QVERIFY2(worker.initialize(&error), error.c_str());
    auto *sink = new StubFrameSink();
    worker.setFrameSink(std::unique_ptr<StubFrameSink>(sink));
    auto decoder = std::make_unique<CountingDecoder>(worker.device(), 320, 180);
    CountingDecoder *decoderRaw = decoder.get();
    worker.setDecoderForTesting(std::move(decoder), 320, 180);

    WorkerAccessUnit p1;
    p1.bytes = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A};
    p1.ptsMicroseconds = 1000;
    p1.keyframe = false;

    WorkerAccessUnit p2;
    p2.bytes = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9B};
    p2.ptsMicroseconds = 2000;
    p2.keyframe = false;

    WorkerAccessUnit keyframe;
    keyframe.bytes = {0x00, 0x00, 0x00, 0x01, 0x65, 0x88};
    keyframe.ptsMicroseconds = 3000;
    keyframe.keyframe = true;

    WorkerAccessUnit p3;
    p3.bytes = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9C};
    p3.ptsMicroseconds = 4000;
    p3.keyframe = false;

    worker.setAccessUnitSource(
        std::make_unique<ScriptedKeyframeSource>(std::vector<WorkerAccessUnit>{p1, p2, keyframe, p3}));

    WorkerConfig config;
    config.streamId = "keyframe-gate";
    QVERIFY2(worker.start(config, &error), error.c_str());

    // Pre-keyframe P-frames are skipped without calling decode().
    QVERIFY(!worker.pump(1000));
    QCOMPARE(decoderRaw->decodeCalls, 0);
    QCOMPARE(worker.state(), WorkerState::Starting);

    QVERIFY(!worker.pump(1033));
    QCOMPARE(decoderRaw->decodeCalls, 0);
    QCOMPARE(worker.state(), WorkerState::Starting);

    // The first keyframe enters the decoder and transitions to Live.
    QVERIFY(worker.pump(1066));
    QCOMPARE(decoderRaw->decodeCalls, 1);
    QCOMPARE(worker.state(), WorkerState::Live);

    // Once Live, subsequent P-frames decode normally.
    QVERIFY(worker.pump(1100));
    QCOMPARE(decoderRaw->decodeCalls, 2);
    QCOMPARE(sink->operations.size(), std::size_t{2});
    worker.stop();
}

QTEST_GUILESS_MAIN(TestReceiverWorkerIntegration)
#include "test_receiver_worker_integration.moc"
