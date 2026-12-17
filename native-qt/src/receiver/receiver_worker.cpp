#include "versus/receiver/receiver_worker.h"

#include <d3d11_4.h>

#include <rtc/rtpdepacketizer.hpp>
#include <rtc/track.hpp>

#include <algorithm>
#include <cmath>
#include <deque>
#include <mutex>
#include <utility>

#include "versus/receiver/audio_renderer.h"
#include "versus/receiver/opus_decoder.h"
#include "versus/receiver/receive_media_pipeline.h"
#include "versus/receiver/receiver_audio_window.h"
#include "versus/receiver/spout_receiver_sender.h"
#include "versus/receiver/viewer_session.h"

namespace versus::receiver {

namespace {

// What the ring is created at before the first frame names its geometry.
constexpr UINT kInitialRingWidth = 320;
constexpr UINT kInitialRingHeight = 180;

Microsoft::WRL::ComPtr<ID3D11Texture2D> createBgraTexture(ID3D11Device *device, int width, int height)
{
    D3D11_TEXTURE2D_DESC description{};
    description.Width = static_cast<UINT>(width);
    description.Height = static_cast<UINT>(height);
    description.MipLevels = 1;
    description.ArraySize = 1;
    description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    description.SampleDesc.Count = 1;
    // SHARED: SpoutDX publishes this texture, and the unpack writes it on the same device.
    description.Usage = D3D11_USAGE_DEFAULT;
    // UNORDERED_ACCESS is what the SBS unpack writes through; without it the compute dispatch has no
    // UAV to bind and every frame fails with "output UAV creation failed".
    description.BindFlags =
        D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
    description.CPUAccessFlags = 0;
    description.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device->CreateTexture2D(&description, nullptr, texture.GetAddressOf()))) {
        return {};
    }
    return texture;
}

UnpackBitDepth depthFor(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_P010 ? UnpackBitDepth::Ten : UnpackBitDepth::Eight;
}

// The production sink: publishes the colour half of the packed frame through SpoutDX, and releases
// the sender name on close so a restarted worker is not `<name>_1` forever.
class SpoutVideoSink final : public WorkerFrameSink {
  public:
    explicit SpoutVideoSink(ID3D11Device *device) : device_(device) {}

    ~SpoutVideoSink() override { close(); }

    bool submit(const WorkerVideoFrame &frame) override
    {
        if (frame.texture == nullptr || frame.width <= 0 || frame.height <= 0) {
            return false;
        }
        if (!sender_.open(name_, device_, frame.width, frame.height)) {
            return false;
        }
        opened_ = true;
        openWidth_ = frame.width;
        openHeight_ = frame.height;
        cleared_ = false;
        // The published picture is the colour half: the unpack already wrote display-size BGRA, so
        // the region is the whole texture.
        return sender_.send(frame.texture, 0, 0, frame.width, frame.height);
    }

    void clear() override
    {
        if (!opened_) {
            return;
        }
        sender_.clear(openWidth_, openHeight_);
        cleared_ = true;
    }

    [[nodiscard]] bool cleared() const override { return cleared_; }

    void setName(std::string name) { name_ = std::move(name); }

    bool nameAccepted() const { return sender_.nameAccepted(); }

    void close()
    {
        if (opened_) {
            sender_.close();
            opened_ = false;
        }
    }

  private:
    ID3D11Device *device_ = nullptr;
    SpoutReceiverSender sender_;
    std::string name_;
    int openWidth_ = 0;
    int openHeight_ = 0;
    bool opened_ = false;
    bool cleared_ = false;
};

// The production source: the worker's viewer session and its receive pipeline. One pipeline per
// track, and the RTCP session is installed before the pipeline's handler chain (attach preserves the
// previous handler and dispatches the tail first).
class SessionAccessUnitSource final : public WorkerAccessUnitSource {
  public:
    SessionAccessUnitSource(std::shared_ptr<ReceiveMediaPipeline> pipeline,
                            std::shared_ptr<void> keepAlive)
        : pipeline_(std::move(pipeline)), keepAlive_(std::move(keepAlive))
    {
    }

    bool next(WorkerAccessUnit &unit) override
    {
        if (!pipeline_) {
            return false;
        }
        auto access = pipeline_->popAccessUnit();
        if (!access.has_value()) {
            return false;
        }
        unit.bytes = std::move(access->data);
        unit.ptsMicroseconds = static_cast<std::int64_t>(
            (static_cast<std::uint64_t>(access->timestamp) * 1000000ULL) / 90000ULL);
        return true;
    }

  private:
    std::shared_ptr<ReceiveMediaPipeline> pipeline_;
    std::shared_ptr<void> keepAlive_;
};

// RTP timestamps are a 32-bit 48 kHz count that wraps every ~24.8 hours. Unwrap the deltas into one
// monotonic media clock, so a quiet stream never jumps back to zero.
class RtpTimestampClock {
  public:
    std::int64_t advance(std::uint32_t timestamp)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!have_) {
            have_ = true;
            last_ = timestamp;
            return micro_ = 0;
        }
        const std::uint32_t delta = timestamp - last_;
        micro_ += static_cast<std::int64_t>((static_cast<std::uint64_t>(delta) * 1000000ULL) /
                                           48000ULL);
        last_ = timestamp;
        return micro_;
    }

  private:
    std::mutex mutex_;
    bool have_ = false;
    std::uint32_t last_ = 0;
    std::int64_t micro_ = 0;
};

// The production audio source: frame payloads from the RTP depacketizer on the session's audio
// track, in arrival order. A timestamp jump larger than one packet becomes `lost` packets, which is
// how the decoder gets asked for concealment instead of the timeline silently shortening.
class QueueAudioSource final : public WorkerAudioSource {
  public:
    void push(const std::uint8_t *data, std::size_t size, std::int64_t ptsMicroseconds)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lastPts_ >= 0 && ptsMicroseconds > lastPts_) {
            const std::int64_t delta = ptsMicroseconds - lastPts_;
            if (delta > frameDurationUs_) {
                frameDurationUs_ = delta;  // learn the packet length from consecutive frames
            }
            const std::int64_t threshold = frameDurationUs_ + (frameDurationUs_ / 2);
            if (delta > threshold) {
                std::int64_t missing = (delta / frameDurationUs_) - 1;
                if (missing > 5) {
                    missing = 5;  // a long stall is a gap, not 300 concealment frames
                }
                for (std::int64_t index = 0; index < missing; ++index) {
                    WorkerAudioPacket lost;
                    lost.lost = true;
                    lost.ptsMicroseconds = lastPts_ + ((index + 1) * frameDurationUs_);
                    queue_.push_back(std::move(lost));
                }
            }
        }
        lastPts_ = ptsMicroseconds;
        WorkerAudioPacket packet;
        if (data != nullptr && size > 0) {
            packet.opus.assign(data, data + size);
        } else {
            packet.lost = true;
        }
        packet.ptsMicroseconds = ptsMicroseconds;
        queue_.push_back(std::move(packet));
    }

    bool next(WorkerAudioPacket &packet) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.empty()) {
            return false;
        }
        packet = std::move(queue_.front());
        queue_.pop_front();
        return true;
    }

  private:
    std::mutex mutex_;
    std::deque<WorkerAudioPacket> queue_;
    std::int64_t lastPts_ = -1;
    std::int64_t frameDurationUs_ = 10000;  // 10 ms, the VDO.Ninja Opus packet length
};

// The production audio output: the shared-mode WASAPI renderer from Task 9. The renderer owns gain,
// mute and the 220 ms fade-then-stop, so the worker only forwards settings and submits frames.
class RendererAudioOutput final : public WorkerAudioOutput {
  public:
    bool open(const std::string &deviceId) override { return renderer_.open(deviceId); }

    void submit(const float *samples, std::size_t frames) override
    {
        renderer_.submit(samples, frames);
    }

    void setVolumePercent(float percent) override { renderer_.setVolumePercent(percent); }
    void setMuted(bool muted) override { renderer_.setMuted(muted); }
    [[nodiscard]] double levelRms() const override { return renderer_.levelRms(); }
    void close() override { renderer_.close(); }

  private:
    AudioRenderer renderer_;
};

}  // namespace

std::unique_ptr<WorkerAudioOutput> makeRendererAudioOutput()
{
    return std::make_unique<RendererAudioOutput>();
}

ReceiverWorker::ReceiverWorker() = default;

ReceiverWorker::~ReceiverWorker()
{
    shutdown();
}

bool ReceiverWorker::initialize(std::string *error)
{
    if (device_ != nullptr) {
        return true;
    }

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    const HRESULT created = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                              levels, static_cast<UINT>(std::size(levels)),
                                              D3D11_SDK_VERSION, device_.GetAddressOf(), nullptr,
                                              context_.GetAddressOf());
    if (FAILED(created)) {
        if (error != nullptr) {
            *error = "D3D11CreateDevice failed (hardware)";
        }
        return false;
    }

    // One device, two threads that touch it (the sender thread and the unpack). Without protection
    // the immediate context serialises nothing and the two threads corrupt each other's state.
    Microsoft::WRL::ComPtr<ID3D11Multithread> multithread;
    if (SUCCEEDED(device_.As(&multithread)) && multithread != nullptr) {
        multithread->SetMultithreadProtected(TRUE);
        multithreadProtected_ = multithread->GetMultithreadProtected() != FALSE;
    }

    ring_.clear();
    ring_.reserve(kRingSize);
    for (int index = 0; index < kRingSize; ++index) {
        auto texture = createBgraTexture(device_.Get(), kInitialRingWidth, kInitialRingHeight);
        if (texture == nullptr) {
            if (error != nullptr) {
                *error = "ring texture creation failed";
            }
            shutdown();
            return false;
        }
        ring_.push_back(std::move(texture));
    }
    ringIndex_ = 0;
    return true;
}

void ReceiverWorker::shutdown()
{
    if (state_ == WorkerState::Live || state_ == WorkerState::Starting) {
        stop();
    }
    closeVideoPath();
    ring_.clear();
    staged_.Reset();
    context_.Reset();
    device_.Reset();
    multithreadProtected_ = false;
}

void ReceiverWorker::setAccessUnitSource(std::unique_ptr<WorkerAccessUnitSource> source)
{
    source_ = std::move(source);
}

void ReceiverWorker::setFrameSink(std::unique_ptr<WorkerFrameSink> sink)
{
    sink_ = std::move(sink);
}

void ReceiverWorker::setSignalingPort(std::unique_ptr<ViewerSignalingPort> port)
{
    signaling_ = std::move(port);
}

bool ReceiverWorker::prepareVideoPath(int packedWidth, int packedHeight)
{
    if (device_ == nullptr) {
        videoError_ = "no D3D11 device";
        return false;
    }
    if (decoder_ != nullptr && packedWidth == preparedPackedWidth_ &&
        packedHeight == preparedPackedHeight_) {
        return true;
    }

    decoder_ = makeDecoder(device_.Get(), config_.codec, DecoderBackend::Auto, &videoError_);
    if (decoder_ == nullptr) {
        videoError_ = std::string("no hardware decoder for ") + videoCodecName(config_.codec) +
                      ": " + videoError_;
        return false;
    }
    if (!decoder_->init(device_.Get(), config_.codec, packedWidth, packedHeight)) {
        videoError_ = std::string("the ") + videoCodecName(config_.codec) +
                      " decoder did not initialise: " + decoder_->lastError();
        decoder_.reset();
        return false;
    }

    if (!unpacker_) {
        unpacker_ = std::make_unique<SbsUnpacker>();
        if (!unpacker_->init(device_.Get())) {
            videoError_ = "the SBS unpacker refused the worker device: " + unpacker_->lastError();
            unpackerReady_ = false;
            return false;
        }
    }
    unpackerReady_ = true;
    preparedPackedWidth_ = packedWidth;
    preparedPackedHeight_ = packedHeight;
    return true;
}

void ReceiverWorker::closeVideoPath()
{
    if (auto *spout = dynamic_cast<SpoutVideoSink *>(sink_.get())) {
        spout->close();
    }
    if (session_) {
        session_->stop();
    }
    session_.reset();
    decoder_.reset();
    unpacker_.reset();
    unpackerReady_ = false;
    staged_.Reset();
    stagedFormat_ = DXGI_FORMAT_UNKNOWN;
    stagedWidth_ = 0;
    stagedHeight_ = 0;
    preparedPackedWidth_ = 0;
    preparedPackedHeight_ = 0;
    videoPathOpen_ = false;
}

bool ReceiverWorker::openVideoPath(const WorkerConfig &config, std::string *error)
{
    const auto failOpen = [this, error](std::string reason) {
        videoError_ = std::move(reason);
        if (error != nullptr) {
            *error = videoError_;
        }
        closeVideoPath();
        return false;
    };

    if (device_ == nullptr && !initialize(error)) {
        return false;
    }
    if (signaling_ == nullptr) {
        return failOpen("no signalling port was supplied");
    }
    if (config.senderName.empty()) {
        return failOpen("no Spout sender name was supplied");
    }
    config_ = config;

    // The sender is created lazily at the first frame's geometry: SpoutDX fixes a sender's format at
    // open time, and the display size only arrives with the decoded frame (or the announcement).
    if (sink_ == nullptr) {
        // No injected sink: the worker publishes through SpoutDX itself.
        auto spout = std::make_unique<SpoutVideoSink>(device_.Get());
        spout->setName(config.senderName);
        sink_ = std::move(spout);
    }

    ViewerConfig viewer;
    viewer.streamId = config.streamId;
    viewer.room = config.room;
    viewer.password = config.password;
    viewer.salt = config.salt;
    viewer.wss = config.wss;
    viewer.passwordDisabled = config.passwordDisabled;
    session_ = std::make_unique<ViewerSession>(signaling_.get(), viewer);

    // A received track creates exactly one pipeline and installs RTCP before the media handler.
    auto pipeline = std::make_shared<ReceiveMediaPipeline>(config.codec == VideoCodec::H265
                                                               ? ReceiveCodec::H265
                                                               : ReceiveCodec::H264);
    pipeline->setBufferMs(config.bufferMs);
    session_->setOnVideoTrack([this, pipeline] {
        auto track = session_ ? session_->videoTrack() : nullptr;
        if (!track) {
            return;
        }
        // RTCP first, then the pipeline: attach chains the previous handler behind its own and
        // dispatches the tail first, so the RTCP session has to be that tail.
        installViewerReceivePath(*track, [pipeline, track](rtc::Track &) { pipeline->attach(track); });
    });

    std::string startError;
    if (!session_->start(&startError)) {
        return failOpen(startError.empty() ? "the viewer session did not start" : startError);
    }
    source_ = std::make_unique<SessionAccessUnitSource>(pipeline, nullptr);
    videoPathOpen_ = true;
    return true;
}

bool ReceiverWorker::stageDecodedSlice(const DecodedFrame &frame)
{
    const DXGI_FORMAT format = frame.format;
    const int width = frame.width;
    const int height = frame.height;
    if (staged_ == nullptr || stagedFormat_ != format || stagedWidth_ != width ||
        stagedHeight_ != height) {
        D3D11_TEXTURE2D_DESC description{};
        description.Width = static_cast<UINT>(width);
        description.Height = static_cast<UINT>(height);
        description.MipLevels = 1;
        description.ArraySize = 1;  // one plane pair, not the decoder's array
        description.Format = format;
        description.SampleDesc.Count = 1;
        description.Usage = D3D11_USAGE_DEFAULT;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> staged;
        if (FAILED(device_->CreateTexture2D(&description, nullptr, staged.GetAddressOf()))) {
            videoError_ = "the decoded-slice staging texture could not be created";
            return false;
        }
        staged_ = std::move(staged);
        stagedFormat_ = format;
        stagedWidth_ = width;
        stagedHeight_ = height;
    }
    // SbsUnpacker::unpack builds a TEXTURE2D view, which on the decoder's array texture would read
    // slice 0 rather than the frame that just decoded (measured: the H.264 decoder returns slice 19).
    // One GPU copy of the slice is the price of not touching that component in this task.
    context_->CopySubresourceRegion(staged_.Get(), 0, 0, 0, 0, frame.texture,
                                    static_cast<UINT>(frame.arraySlice), nullptr);
    return true;
}

bool ReceiverWorker::publishFrame(const DecodedFrame &frame, std::int64_t ptsMicroseconds)
{
    if (!unpackerReady_ || unpacker_ == nullptr) {
        videoError_ = "the SBS unpacker is not ready";
        return false;
    }

    // The confirmed wire layout (packed-sbs-v1): SBS on means the packed frame is 2W x H and the
    // displayed picture is W x H - the sender client's selected resolution. SBS off means the frame
    // is plain W x H and packed equals display. The coded texture may be taller than the packed
    // height (1080 codes as 1088), and that padding is a texture property: it is cropped here and
    // never adopted as packed height.
    const int codedWidth = frame.width;
    const int codedHeight = frame.height;
    const bool sbs = config_.packedAlpha;

    const int packedWidth =
        config_.announcedPackedWidth > 0 ? config_.announcedPackedWidth : codedWidth;
    const int packedHeight =
        config_.announcedPackedHeight > 0 ? config_.announcedPackedHeight : codedHeight;
    // Derived, never taken from an independent announcement: half the packed width for SBS, the
    // same width for opaque, and the packed height in both cases.
    const int derivedDisplayWidth = sbs ? packedWidth / 2 : packedWidth;
    const int derivedDisplayHeight = packedHeight;
    int displayWidth = config_.announcedDisplayWidth > 0 ? config_.announcedDisplayWidth
                                                         : derivedDisplayWidth;
    int displayHeight = config_.announcedDisplayHeight > 0 ? config_.announcedDisplayHeight
                                                           : derivedDisplayHeight;

    // Validate the announcement against that layout instead of trusting it. A peer that says
    // "packed 320x180, display 160x90" is describing 2W x 2H, which is not this wire format, and a
    // packed frame larger than the codec's encoder can emit describes a sender that never produced it.
    const std::string refusal = geometryRefusal(config_.codec, packedWidth, packedHeight, displayWidth,
                                                displayHeight, sbs);
    if (!refusal.empty()) {
        videoError_ = refusal;
        return false;
    }
    if (codedWidth < packedWidth || codedHeight < packedHeight) {
        videoError_ = "the coded frame " + std::to_string(codedWidth) + "x" +
                      std::to_string(codedHeight) + " is smaller than the packed geometry " +
                      std::to_string(packedWidth) + "x" + std::to_string(packedHeight);
        return false;
    }

    bool geometryChanged = displayWidth != displayWidth_ || displayHeight != displayHeight_;
    if (geometryChanged) {
        // SpoutDX fixes a sender's format at open, so a geometry change recreates the ring and the
        // sender rather than publishing a mismatched frame.
        std::vector<Microsoft::WRL::ComPtr<ID3D11Texture2D>> ring;
        ring.reserve(kRingSize);
        for (int index = 0; index < kRingSize; ++index) {
            auto texture = createBgraTexture(device_.Get(), displayWidth, displayHeight);
            if (texture == nullptr) {
                videoError_ = "the display-size ring could not be created";
                return false;
            }
            ring.push_back(std::move(texture));
        }
        ring_ = std::move(ring);
        ringIndex_ = 0;
    }
    packedWidth_ = packedWidth;
    packedHeight_ = packedHeight;
    displayWidth_ = displayWidth;
    displayHeight_ = displayHeight;
    codedWidth_ = codedWidth;
    codedHeight_ = codedHeight;

    UnpackGeometry geometry;
    geometry.layout = sbs ? UnpackLayout::SideBySide : UnpackLayout::Opaque;
    geometry.packedWidth = packedWidth;
    geometry.packedHeight = packedHeight;
    geometry.displayWidth = displayWidth;
    geometry.displayHeight = displayHeight;

    D3D11_TEXTURE2D_DESC stagedDesc{};
    staged_->GetDesc(&stagedDesc);
    if (!unpackGeometryFits(stagedDesc, geometry, depthFor(stagedFormat_))) {
        videoError_ = "the decoded frame does not fit the announced geometry";
        return false;
    }

    UnpackParams params;  // straight alpha, the packed-sbs-v1 default.
    // SBS: the colour half is the left half. Opaque: the whole frame is colour and the layout says
    // so; there is no split and no last column to lose.
    params.split = 0.5;
    ID3D11Texture2D *target = ring_[static_cast<std::size_t>(ringIndex_)].Get();
    if (!unpacker_->unpack(staged_.Get(), geometry, depthFor(stagedFormat_), params, target)) {
        videoError_ = "the SBS unpack failed: " + unpacker_->lastError();
        return false;
    }

    WorkerVideoFrame published;
    published.texture = target;
    published.width = displayWidth;
    published.height = displayHeight;
    published.packedWidth = packedWidth;
    published.packedHeight = packedHeight;
    published.ptsMicroseconds = ptsMicroseconds;
    if (sink_ != nullptr && sink_->submit(published)) {
        ++framesUnpacked_;
        // A texture is reused only after two further submissions: SendTexture returns before the
        // copy has necessarily completed.
        ringIndex_ = (ringIndex_ + 1) % kRingSize;
        return true;
    }
    return false;
}

bool ReceiverWorker::deliverAccessUnit(const WorkerAccessUnit &unit)
{
    if (unit.bytes.empty()) {
        videoError_ = "empty access unit";
        return false;
    }
    if (!prepareVideoPath(config_.announcedPackedWidth, config_.announcedPackedHeight)) {
        return false;
    }
    if (!decoder_->decode(unit.bytes.data(), unit.bytes.size(), unit.ptsMicroseconds)) {
        videoError_ = "the decoder rejected the access unit: " + decoder_->lastError();
        return false;
    }
    // A decoder may need more input before it produces output; ask until it stops answering.
    for (int attempt = 0; attempt < 4; ++attempt) {
        auto frame = decoder_->take();
        if (!frame.has_value()) {
            break;
        }
        if (frame->texture == nullptr) {
            continue;
        }
        if (!stageDecodedSlice(*frame)) {
            return false;
        }
        if (!publishFrame(*frame, unit.ptsMicroseconds)) {
            return false;
        }
        return true;
    }
    // No frame yet is not an error: the next access unit will produce it.
    return false;
}

bool ReceiverWorker::start(const WorkerConfig &config, std::string *error)
{
    if (device_ == nullptr && !initialize(error)) {
        return false;
    }
    config_ = config;
    startedAtMs_ = -1;
    firstFrameSeen_ = false;
    framesFetched_ = 0;
    framesSubmitted_ = 0;
    framesUnpacked_ = 0;
    ringIndex_ = 0;
    videoError_.clear();
    setState(WorkerState::Starting, "waiting for the first frame");
    return true;
}

void ReceiverWorker::stop()
{
    // The clear is the last thing a consumer should see: publish it before the sender is released,
    // so Streamlabs holds a transparent frame instead of the last avatar.
    if (sink_ != nullptr) {
        sink_->clear();
    }
    if (auto *spout = dynamic_cast<SpoutVideoSink *>(sink_.get())) {
        spout->close();  // releases the sender name
    }
    closeAudioPath();
    setState(WorkerState::Idle, {});
    startedAtMs_ = -1;
}

void ReceiverWorker::setAudio(const std::string &deviceId, int volume, bool mute)
{
    const bool deviceChanged = deviceId != config_.audioDeviceId;
    config_.audioDeviceId = deviceId;
    config_.volume = std::clamp(volume, 0, 100);
    config_.mute = mute;

    if (audioOutput_ == nullptr) {
        return;  // the path is not open yet; openAudioPath() applies the stored values
    }
    audioOutput_->setVolumePercent(static_cast<float>(config_.volume));
    audioOutput_->setMuted(config_.mute);
    if (deviceChanged && audioPathOpen_) {
        audioOutput_->close();
        if (!audioOutput_->open(config_.audioDeviceId)) {
            audioError_ = "the audio renderer could not reopen the selected device";
        }
    }
}

void ReceiverWorker::setAudioSource(std::unique_ptr<WorkerAudioSource> source)
{
    audioSource_ = std::move(source);
    audioSourceAttached_ = false;
    awaitingFec_ = false;
}

void ReceiverWorker::setAudioOutput(std::unique_ptr<WorkerAudioOutput> output)
{
    audioOutput_ = std::move(output);
}

void ReceiverWorker::attachAudioTrack(rtc::Track &track)
{
    auto source = std::make_unique<QueueAudioSource>();
    QueueAudioSource *queue = source.get();
    auto clock = std::make_shared<RtpTimestampClock>();

    // Audio has no NACK/PLI: the depacketizer alone turns RTP into Opus payloads. The video path's
    // RTCP receiving session exists for feedback the audio track does not send.
    track.setMediaHandler(std::make_shared<rtc::OpusRtpDepacketizer>());
    track.onFrame([queue, clock](rtc::binary data, rtc::FrameInfo info) {
        queue->push(reinterpret_cast<const std::uint8_t *>(data.data()), data.size(),
                    clock->advance(info.timestamp));
    });

    audioSource_ = std::move(source);
    audioSourceAttached_ = true;
    awaitingFec_ = false;
}

bool ReceiverWorker::openAudioPath(const WorkerConfig &config, std::string *error)
{
    closeAudioPath();
    config_ = config;
    audioError_.clear();

    const std::string sender = config_.senderName.empty() ? config_.streamId : config_.senderName;
    // Escaped UTF-8 (em dash): the capture window's title is shown in Streamlabs' source list, and a
    // literal would depend on the compiler's source charset.
    audioWindow_ = std::make_unique<ReceiverAudioWindow>(config_.card,
                                                         "Spout Put Receiver \xE2\x80\x94 " + sender);
    if (!audioWindow_->start()) {
        audioError_ = "the capture window could not be created";
        audioWindow_.reset();
        if (error != nullptr) {
            *error = audioError_;
        }
        return false;
    }

    if (audioOutput_ == nullptr) {
        audioOutput_ = makeRendererAudioOutput();
    }
    if (!audioOutput_->open(config_.audioDeviceId)) {
        audioError_ = "the audio renderer could not open the selected device";
        audioOutput_->close();
        audioWindow_->stop();
        audioWindow_.reset();
        if (error != nullptr) {
            *error = audioError_;
        }
        return false;
    }
    audioOutput_->setVolumePercent(static_cast<float>(config_.volume));
    audioOutput_->setMuted(config_.mute);

    // The test tone needs no decoder: it is generated in 10 ms blocks and submitted through the same
    // output, so gain and mute are exercised exactly as they are for decoded audio.
    if (!config_.testTone) {
        audioDecoder_ = std::make_unique<OpusDecoder>();
        if (!audioDecoder_->initialize(48000, 2)) {
            audioError_ = "the Opus decoder refused 48 kHz stereo: " + audioDecoder_->error();
            audioOutput_->close();
            audioWindow_->stop();
            audioWindow_.reset();
            audioDecoder_.reset();
            if (error != nullptr) {
                *error = audioError_;
            }
            return false;
        }
    }

    awaitingFec_ = false;
    tonePhaseFrames_ = 0;
    audioFramesSubmitted_ = 0;
    audioFecDecodes_ = 0;
    audioConcealedFrames_ = 0;
    audioPathOpen_ = true;
    return true;
}

void ReceiverWorker::closeAudioPath()
{
    if (audioOutput_ != nullptr) {
        audioOutput_->close();
    }
    audioDecoder_.reset();
    if (audioWindow_ != nullptr) {
        audioWindow_->stop();
        audioWindow_.reset();
    }
    if (audioSourceAttached_) {
        audioSource_.reset();  // a received track's queue dies with the path
        audioSourceAttached_ = false;
    }
    awaitingFec_ = false;
    audioPathOpen_ = false;
}

bool ReceiverWorker::pumpAudio()
{
    if (!audioPathOpen_) {
        return false;
    }
    if (config_.testTone) {
        return submitToneBlock();
    }

    WorkerAudioPacket packet;
    if (audioSource_ == nullptr || !audioSource_->next(packet)) {
        return false;
    }

    if (packet.lost || packet.opus.empty()) {
        // The lost frame is concealed with PLC and submitted, so the renderer keeps its 10 ms cadence.
        // libopus also carries FEC for this frame in the following packet, which is attempted once
        // there (awaitingFec_) because a stream whose encoder sets LBRR recovers the real audio.
        const int frames = audioDecoder_->concealLoss();
        if (frames < 0) {
            audioError_ = "the Opus decoder refused concealment: " + audioDecoder_->error();
            return false;
        }
        audioConcealedFrames_ += static_cast<std::uint64_t>(frames);
        awaitingFec_ = true;
        return submitDecodedAudio(frames);
    }

    bool submitted = false;
    if (awaitingFec_) {
        awaitingFec_ = false;
        // The FEC call decodes the *missing* frame carried by this packet's redundancy.
        const int recovered = audioDecoder_->decode(packet.opus.data(), packet.opus.size(), true);
        if (recovered < 0) {
            audioError_ = "the Opus decoder rejected a FEC packet: " + audioDecoder_->error();
            return false;
        }
        ++audioFecDecodes_;
        submitted = submitDecodedAudio(recovered) || submitted;
    }

    const int frames = audioDecoder_->decode(packet.opus.data(), packet.opus.size(), false);
    if (frames < 0) {
        audioError_ = "the Opus decoder rejected a packet: " + audioDecoder_->error();
        return false;
    }
    return submitDecodedAudio(frames) || submitted;
}

bool ReceiverWorker::submitDecodedAudio(int frames)
{
    if (frames <= 0) {
        return false;
    }
    if (audioOutput_ == nullptr) {
        audioError_ = "the audio output is not open";
        return false;
    }
    audioOutput_->submit(audioDecoder_->samples().data(), static_cast<std::size_t>(frames));
    audioFramesSubmitted_ += static_cast<std::uint64_t>(frames);
    return true;
}

bool ReceiverWorker::submitToneBlock()
{
    if (audioOutput_ == nullptr) {
        audioError_ = "the audio output is not open";
        return false;
    }
    // 10 ms at 48 kHz: the same block size the Opus path delivers, so the renderer sees one stream.
    constexpr int kBlockFrames = 480;
    constexpr double kTwoPi = 6.283185307179586;
    constexpr double kToneHz = 1000.0;
    constexpr double kAmplitude = 0.25;  // -12 dBFS
    float block[kBlockFrames * 2];
    for (int frame = 0; frame < kBlockFrames; ++frame) {
        const double phase = kTwoPi * kToneHz *
                             static_cast<double>(tonePhaseFrames_ + frame) / 48000.0;
        const float value = static_cast<float>(kAmplitude * std::sin(phase));
        const auto base = static_cast<std::size_t>(frame) * 2U;
        block[base] = value;
        block[base + 1U] = value;
    }
    tonePhaseFrames_ += kBlockFrames;
    audioOutput_->submit(block, kBlockFrames);
    audioFramesSubmitted_ += kBlockFrames;
    return true;
}

void *ReceiverWorker::audioWindowHandle() const
{
    return audioWindow_ != nullptr ? audioWindow_->hwnd() : nullptr;
}

void ReceiverWorker::setBuffer(int bufferMs)
{
    config_.bufferMs = std::clamp(bufferMs, 0, 250);
}

bool ReceiverWorker::pump(std::int64_t nowMs)
{
    if (state_ != WorkerState::Starting && state_ != WorkerState::Live) {
        return false;
    }
    if (startedAtMs_ < 0) {
        startedAtMs_ = nowMs;
    }

    // Audio advances on every tick, independently of whether a video frame was ready: a stream whose
    // video stalls must not lose its sound.
    pumpAudio();

    WorkerAccessUnit unit;
    const bool haveUnit = source_ != nullptr && source_->next(unit);
    if (haveUnit) {
        ++framesFetched_;
        const bool published = deliverAccessUnit(unit);
        if (published) {
            ++framesSubmitted_;
            if (!firstFrameSeen_) {
                firstFrameSeen_ = true;
                setState(WorkerState::Live, {});
            }
            return true;
        }
        if (!videoError_.empty() && decoder_ == nullptr) {
            setState(WorkerState::Failed, videoError_);
        }
        return false;
    }

    if (!firstFrameSeen_ && nowMs - startedAtMs_ >= kFirstFrameTimeoutMs) {
        setState(WorkerState::Failed,
                 "no first frame within " + std::to_string(kFirstFrameTimeoutMs) + " ms");
    }
    return false;
}

std::string ReceiverWorker::stateName() const
{
    switch (state_) {
        case WorkerState::Idle:
            return "stopped";
        case WorkerState::Starting:
            return "starting";
        case WorkerState::Live:
            return "live";
        case WorkerState::Failed:
            return "failed";
    }
    return "stopped";
}

ID3D11Texture2D *ReceiverWorker::ringTexture(int index) const
{
    if (index < 0 || index >= static_cast<int>(ring_.size())) {
        return nullptr;
    }
    return ring_[static_cast<std::size_t>(index)].Get();
}

WorkerStats ReceiverWorker::stats() const
{
    WorkerStats stats;
    stats.framesDecoded = framesUnpacked_;
    stats.bufferMs = config_.bufferMs;
    // The live output's own meter: after gain and mute, so a muted card reads as silence.
    stats.audioLevelRms = audioOutput_ != nullptr ? audioOutput_->levelRms() : 0.0;
    return stats;
}

void ReceiverWorker::setState(WorkerState state, std::string detail)
{
    state_ = state;
    stateDetail_ = std::move(detail);
}

std::string ReceiverWorker::geometryRefusal(VideoCodec codec, int packedWidth, int packedHeight,
                                            int displayWidth, int displayHeight, bool packedAlpha)
{
    if (packedAlpha) {
        if (packedWidth != 2 * displayWidth || packedHeight != displayHeight) {
            return "the announced SBS geometry is not 2W x H: packed " + std::to_string(packedWidth) +
                   "x" + std::to_string(packedHeight) + ", display " + std::to_string(displayWidth) +
                   "x" + std::to_string(displayHeight);
        }
    } else if (packedWidth != displayWidth || packedHeight != displayHeight) {
        return "the announced opaque geometry is not W x H: packed " + std::to_string(packedWidth) +
               "x" + std::to_string(packedHeight) + ", display " + std::to_string(displayWidth) + "x" +
               std::to_string(displayHeight);
    }

    // Measured limits of what an encoder can emit per axis: every H.264 level stops at 4096, while
    // HEVC and AV1 are class 5.1/6.x at 8192. A packed frame past the limit cannot exist on the
    // sending side, so the sender has to change something - say which, and how.
    const int maxAxis = codec == VideoCodec::H264 ? 4096 : 8192;
    if (packedWidth <= maxAxis && packedHeight <= maxAxis) {
        return {};
    }
    const std::string source = std::to_string(displayWidth) + "x" + std::to_string(displayHeight);
    return "the advertised " + std::string(packedAlpha ? "SBS" : "opaque") + " frame " +
           std::to_string(packedWidth) + "x" + std::to_string(packedHeight) + " (a " + source +
           " source) is beyond what " + videoCodecName(codec) + " can encode (" +
           std::to_string(maxAxis) + "x" + std::to_string(maxAxis) +
           "): ask the sender to lower its resolution, turn packing off, or switch to HEVC/AV1";
}

}  // namespace versus::receiver
