#include "versus/receiver/receiver_worker.h"

#include <d3d11_4.h>

#include <rtc/mediahandler.hpp>
#include <rtc/rtpdepacketizer.hpp>
#include <rtc/track.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <deque>
#include <mutex>
#include <utility>

#include <spdlog/spdlog.h>

#include "versus/receiver/audio_renderer.h"
#include "versus/receiver/opus_decoder.h"
#include "versus/receiver/receive_media_pipeline.h"
#include "versus/receiver/receiver_audio_window.h"
#include "versus/receiver/rtp_reorder.h"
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
        // Open once. SpoutReceiverSender::open() is not re-entrant - a second call while the sender
        // runs returns false - so opening per frame published Frame 1 and failed every frame after
        // (review 03#2). A real resolution change closes and reopens at the new size.
        if (opened_ && (frame.width != openWidth_ || frame.height != openHeight_)) {
            sender_.close();
            opened_ = false;
        }
        if (!opened_) {
            if (!sender_.open(name_, device_, frame.width, frame.height)) {
                if (!openFailureLogged_) {
                    openFailureLogged_ = true;
                    spdlog::error("[Spout] sender \"{}\" could not open at {}x{}", name_,
                                  frame.width, frame.height);
                }
                return false;
            }
            opened_ = true;
            openFailureLogged_ = false;
            openWidth_ = frame.width;
            openHeight_ = frame.height;
            spdlog::info("[Spout] sender \"{}\" opened at {}x{}", name_, frame.width, frame.height);
        }
        cleared_ = false;
        // The published picture is the colour half: the unpack already wrote display-size BGRA, so
        // the region is the whole texture.
        return sender_.send(frame.texture, 0, 0, frame.width, frame.height);
    }

    void clear() override
    {
        if (!opened_) {
            cleared_ = false;
            return;
        }
        // A clear only counts when the sender actually published zero frames (review t3 #3).
        cleared_ = sender_.clear(openWidth_, openHeight_);
    }

    void clearAsync() override
    {
        if (!opened_) {
            cleared_ = false;
            return;
        }
        // clearAsync only accepts the wipe; cleared() then reflects whether the sender accepted it.
        cleared_ = sender_.clearAsync(openWidth_, openHeight_);
    }

    [[nodiscard]] bool cleared() const override { return cleared_; }

    [[nodiscard]] bool fatalError(std::string *detail) const override
    {
        const SendRefusal refusal = sender_.lastSendRefusal();
        if (refusal == SendRefusal::NameRejected) {
            if (detail != nullptr) {
                *detail = "Spout sender name rejected (name collision for \"" + name_ + "\")";
            }
            return true;
        }
        if (refusal == SendRefusal::ForeignDevice) {
            if (detail != nullptr) {
                *detail = "Spout sender rejected a texture from a foreign D3D11 device";
            }
            return true;
        }
        if (refusal == SendRefusal::SendFailed) {
            if (detail != nullptr) {
                *detail = "the Spout sender \"" + name_ +
                          "\" never registered (SendTexture failed repeatedly)";
            }
            return true;
        }
        if (refusal == SendRefusal::NotRegistered) {
            if (detail != nullptr) {
                *detail = "the Spout sender \"" + name_ +
                          "\" never appeared in the Spout sender list";
            }
            return true;
        }
        return false;
    }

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
    // The open is retried every frame while it fails; one log line is enough.
    bool openFailureLogged_ = false;
};

// The production source: the worker's viewer session and its receive pipeline. One pipeline per
// track, and the RTCP session is installed before the pipeline's handler chain (attach preserves the
// previous handler and dispatches the tail first).
class SessionAccessUnitSource final : public WorkerAccessUnitSource {
  public:
    explicit SessionAccessUnitSource(std::shared_ptr<ReceiveMediaPipeline> pipeline)
        : pipeline_(std::move(pipeline))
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
        unit.keyframe = access->keyframe;
        return true;
    }

    bool nextAt(WorkerAccessUnit &unit, std::int64_t nowMs) override
    {
        if (!pipeline_) {
            return false;
        }
        auto access = pipeline_->popAccessUnitAt(nowMs);
        if (!access.has_value()) {
            return false;
        }
        unit.bytes = std::move(access->data);
        unit.ptsMicroseconds = static_cast<std::int64_t>(
            (static_cast<std::uint64_t>(access->timestamp) * 1000000ULL) / 90000ULL);
        unit.keyframe = access->keyframe;
        return true;
    }

  private:
    std::shared_ptr<ReceiveMediaPipeline> pipeline_;
};

// RTP timestamps are a 32-bit 48 kHz count that wraps every ~24.8 hours. Unwrap the deltas into one
// monotonic media clock, so a quiet stream never jumps back to zero. Reordered packets are the other
// trap: an earlier timestamp makes the unsigned difference enormous, so it must be recognised as
// out-of-order and must not move the clock (or `last_`, or the next in-order packet reads as a gap).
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
        const std::uint32_t forward = timestamp - last_;
        if (forward == 0) {
            return micro_;
        }
        if (forward >= 0x80000000U) {
            // Backward by more than half the timestamp space: a reordered packet, not a wrap. A real
            // wrap is a small forward delta (e.g. 0xFFFFFF00 -> 0x00000100), handled below.
            ++outOfOrder_;
            return micro_;
        }
        micro_ += static_cast<std::int64_t>((static_cast<std::uint64_t>(forward) * 1000000ULL) /
                                           48000ULL);
        last_ = timestamp;
        return micro_;
    }

    [[nodiscard]] std::uint64_t outOfOrder() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return outOfOrder_;
    }

  private:
    mutable std::mutex mutex_;
    bool have_ = false;
    std::uint32_t last_ = 0;
    std::int64_t micro_ = 0;
    std::uint64_t outOfOrder_ = 0;
};

// Duration of one Opus packet from its TOC byte, in microseconds at the 48 kHz the receiver decodes
// at; 0 when the bytes carry no parseable TOC (a non-Opus or empty payload), in which case the caller
// falls back to learning the packet length from consecutive timestamps. RFC 6716 section 3.1: the
// top five bits are the configuration (frame duration), the low two bits are the frame count code.
std::int64_t opusPacketDurationUs(const std::uint8_t *data, std::size_t size)
{
    if (data == nullptr || size == 0) {
        return 0;
    }
    const std::uint8_t toc = data[0];
    const int config = toc >> 3;
    const int code = toc & 0x03;
    int frameSamples = 0;
    if (config < 12) {  // SILK-only: NB/MB/WB groups, each 10, 20, 40 or 60 ms
        static constexpr int kMs[] = {10, 20, 40, 60};
        frameSamples = 48 * kMs[config % 4];
    } else if (config < 16) {  // Hybrid: 10 or 20 ms
        static constexpr int kMs[] = {10, 20};
        frameSamples = 48 * kMs[(config - 12) % 2];
    } else {  // CELT-only: 2.5, 5, 10 or 20 ms
        static constexpr int kSamples[] = {120, 240, 480, 960};
        frameSamples = kSamples[(config - 16) % 4];
    }
    int frameCount = 1;
    if (code == 1 || code == 2) {
        frameCount = 2;
    } else if (code == 3) {
        if (size < 2) {
            return 0;
        }
        frameCount = data[1] & 0x3F;
        if (frameCount == 0) {
            return 0;
        }
    }
    const int samples = frameSamples * frameCount;
    if (samples <= 0 || samples > 5760) {  // 120 ms is the longest legal Opus packet
        return 0;
    }
    return static_cast<std::int64_t>(samples) * 1000000LL / 48000LL;
}

// The production audio source: frame payloads from the RTP depacketizer on the session's audio
// track, in arrival order. A timestamp jump larger than one packet becomes `lost` packets, which is
// how the decoder gets asked for concealment instead of the timeline silently shortening.
class QueueAudioSource final : public WorkerAudioSource {
  public:
    void push(const std::uint8_t *data, std::size_t size, std::int64_t ptsMicroseconds)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::int64_t declaredDurationUs = opusPacketDurationUs(data, size);
        if (lastPts_ >= 0 && ptsMicroseconds > lastPts_) {
            const std::int64_t delta = ptsMicroseconds - lastPts_;
            // The threshold must use the packet length known BEFORE this packet. Learning it from
            // this delta first (the old code) made `threshold = 1.5 * delta`, so no gap could ever be
            // detected and the length was permanently inflated to the largest gap seen. The packet
            // carries its own duration in the Opus TOC; timestamp deltas are only the fallback for a
            // payload without one, and only consecutive packets may teach it.
            const std::int64_t duration = frameDurationUs_ > 0 ? frameDurationUs_ : kDefaultFrameDurationUs;
            const std::int64_t threshold = duration + (duration / 2);
            if (delta > threshold) {
                std::int64_t missing = (delta / duration) - 1;
                if (missing > kMaxConcealedPerGap) {
                    missing = kMaxConcealedPerGap;
                }
                for (std::int64_t index = 0; index < missing; ++index) {
                    WorkerAudioPacket lost;
                    lost.lost = true;
                    lost.ptsMicroseconds = lastPts_ + ((index + 1) * duration);
                    queue_.push_back(std::move(lost));
                }
            } else if (declaredDurationUs <= 0) {
                frameDurationUs_ = delta;  // consecutive packets: this is the real packet length
            }
            lastPts_ = ptsMicroseconds;
        } else if (lastPts_ >= 0 && ptsMicroseconds < lastPts_) {
            // Out-of-order arrival: not a gap and not a new anchor, so the clock keeps its place and
            // the next in-order packet is still measured from the newest timestamp.
            ++outOfOrder_;
        } else {
            lastPts_ = ptsMicroseconds;
        }
        if (declaredDurationUs > 0) {
            frameDurationUs_ = declaredDurationUs;  // the stream's ptime, from the packet itself
        }
        WorkerAudioPacket packet;
        if (data != nullptr && size > 0) {
            packet.opus.assign(data, data + size);
        } else {
            packet.lost = true;
        }
        packet.ptsMicroseconds = ptsMicroseconds;
        constexpr std::size_t kMaxAudioPackets = 200;
        while (queue_.size() >= kMaxAudioPackets) {
            queue_.pop_front();
        }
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

    // Straight FIFO access for the worker's testing seam: the queue is the decoder's input, so a test
    // reads exactly what pumpAudio() would.
    void drain(std::vector<WorkerAudioPacket> &packets)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        packets.reserve(packets.size() + queue_.size());
        while (!queue_.empty()) {
            packets.push_back(std::move(queue_.front()));
            queue_.pop_front();
        }
    }

  private:
    static constexpr std::int64_t kMaxConcealedPerGap = 5;
    // Fallback ptime for a payload that carries no parseable Opus TOC. Real Opus packets declare
    // their own duration (10 ms is the VDO.Ninja sender's ptime, not an assumption the queue makes).
    static constexpr std::int64_t kDefaultFrameDurationUs = 10000;

    std::mutex mutex_;
    std::deque<WorkerAudioPacket> queue_;
    std::int64_t lastPts_ = -1;
    std::int64_t frameDurationUs_ = kDefaultFrameDurationUs;
    std::uint64_t outOfOrder_ = 0;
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
    void setMediaPositionSeconds(double seconds) override
    {
        renderer_.setMediaPositionSeconds(seconds);
    }
    [[nodiscard]] double levelRms() const override { return renderer_.levelRms(); }
    [[nodiscard]] std::uint64_t underruns() const override { return renderer_.underruns(); }
    [[nodiscard]] std::optional<int> avOffsetMs() const override
    {
        return renderer_.hasOffset() ? std::optional<int>(renderer_.offsetMs()) : std::nullopt;
    }
    void close() override { renderer_.close(); }

  private:
    AudioRenderer renderer_;
};

}  // namespace

std::unique_ptr<WorkerAudioOutput> makeRendererAudioOutput()
{
    return std::make_unique<RendererAudioOutput>();
}

bool TrackCallbackGate::enter()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) {
        return false;
    }
    ++inFlight_;
    return true;
}

void TrackCallbackGate::leave()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (inFlight_ > 0) {
        --inFlight_;
    }
    if (inFlight_ == 0) {
        idle_.notify_all();
    }
}

void TrackCallbackGate::closeAndWait()
{
    std::unique_lock<std::mutex> lock(mutex_);
    closed_ = true;
    idle_.wait(lock, [this] { return inFlight_ == 0; });
}

void TrackCallbackGate::reopen()
{
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = false;
}

ReceiverWorker::ReceiverWorker() = default;

ReceiverWorker::~ReceiverWorker()
{
    callbackAlive_.reset();
    shutdown();
}

bool ReceiverWorker::initialize(std::string *error)
{
    if (device_ != nullptr) {
        return true;
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    auto createWithFlags = [&](UINT flags) {
        return D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                                 static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                 device_.GetAddressOf(), nullptr, context_.GetAddressOf());
    };
    // VIDEO_SUPPORT is required by strict WDDM/AMD drivers for D3D11VA hardware decode and MF
    // DXGI device manager sharing; fall back to BGRA_SUPPORT if a device refuses the video flag.
    HRESULT created =
        createWithFlags(D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT);
    if (FAILED(created)) {
        spdlog::warn("[Worker] D3D11CreateDevice with VIDEO_SUPPORT failed hr=0x{:08x}; "
                     "retrying without VIDEO_SUPPORT",
                     static_cast<unsigned>(created));
        device_.Reset();
        context_.Reset();
        created = createWithFlags(D3D11_CREATE_DEVICE_BGRA_SUPPORT);
    }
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
    std::lock_guard<std::mutex> lock(trackMutex_);
    source_ = std::move(source);
}

VideoCodec ReceiverWorker::videoCodecForViewerCodec(ViewerCodec codec)
{
    switch (codec) {
        case ViewerCodec::H265:
            return VideoCodec::H265;
        case ViewerCodec::AV1:
            return VideoCodec::AV1;
        case ViewerCodec::H264:
        case ViewerCodec::None:
            break;
    }
    return VideoCodec::H264;
}

std::unique_ptr<WorkerFrameSink> ReceiverWorker::makeSpoutFrameSink(ID3D11Device *device,
                                                                      std::string name)
{
    auto sink = std::make_unique<SpoutVideoSink>(device);
    sink->setName(std::move(name));
    return sink;
}

void ReceiverWorker::refuseDecoderInputForTesting(int times)
{
    if (decoder_ != nullptr) {
        decoder_->refuseInputForTesting(times);
        return;
    }
    // Not started yet: make the next decoder refuse from its first packet, so a slot can start() and
    // observe the held state in the same run.
    pendingRefusalsForTesting_ = times;
}

void ReceiverWorker::setDecoderForTesting(std::unique_ptr<VideoDecoder> decoder, int packedWidth,
                                          int packedHeight)
{
    decoder_ = std::move(decoder);
    // prepareVideoPath() returns early once the decoder and unpacker are in place, so the
    // unpacker it would have created has to be built here, on the worker's own device.
    if (device_ != nullptr && unpacker_ == nullptr) {
        unpacker_ = std::make_unique<SbsUnpacker>();
        unpackerReady_ = unpacker_->init(device_.Get());
        if (!unpackerReady_) {
            unpacker_.reset();  // a failed init is not usable; prepareVideoPath() builds a fresh one
        }
    }
    preparedPackedWidth_ = packedWidth;
    preparedPackedHeight_ = packedHeight;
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
    if (decoder_ != nullptr && unpackerReady_) {
        // Decoder and unpacker are both ready: the size arguments are only the initial pool hint. A
        // later announcement or a mid-stream resolution change changes the decoded visible size the
        // unpacker uses, not the decoder, so keep the decoder and its reference frames (a rebuild
        // here would lose them without asking the sender for a keyframe). A new session drops the
        // decoder in restartVideoSession()/closeVideoPath().
        return true;
    }

    if (decoder_ == nullptr) {
        const VideoCodec codec = videoCodec();
        DecoderBackend chosenBackend = DecoderBackend::Auto;
        std::string decoderReason;
        // Auto selects Media Foundation then FFmpeg, and also falls back to FFmpeg once when the
        // selected backend's init() fails (review t1 H4). Zero dims mean "unknown" and are passed
        // through: the announcement only exists once a publisher described itself, so the normal
        // unannounced path has no size hint until the first frame decodes.
        decoder_ = makeInitializedDecoder(device_.Get(), codec, packedWidth, packedHeight,
                                          DecoderBackend::Auto, &decoderReason, &chosenBackend);
        decoderBackend_ = chosenBackend;
        if (decoder_ == nullptr) {
            videoError_ = std::string("no hardware decoder for ") + videoCodecName(codec) + ": " +
                          decoderReason;
            return false;
        }
        // One line per card start: which hardware decoder the selection actually chose, and why. The
        // diagnostics JSON carries the same backend; this line is what proves it from the card log.
        spdlog::info("[Decode] codec={} backend={} reason={}", videoCodecName(codec),
                     decoderBackendName(chosenBackend), decoderReason);
        if (pendingRefusalsForTesting_ > 0) {
            decoder_->refuseInputForTesting(pendingRefusalsForTesting_);
        }
    }

    if (!unpacker_) {
        unpacker_ = std::make_unique<SbsUnpacker>();
        if (!unpacker_->init(device_.Get())) {
            videoError_ = "the SBS unpacker refused the worker device: " + unpacker_->lastError();
            unpackerReady_ = false;
            // A failed init leaves the object unusable and non-null; the next attempt must build a
            // fresh one instead of skipping init and declaring it ready (review t3 #4).
            unpacker_.reset();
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
    // Wait out any track callback that is still installing its receive path before the session and
    // pipeline it reads are torn down; the gate also refuses late callbacks from the old session.
    callbackGate_->closeAndWait();
    if (auto *spout = dynamic_cast<SpoutVideoSink *>(sink_.get())) {
        spout->close();
    }
    if (session_) {
        session_->stop();
    }
    session_.reset();
    {
        std::lock_guard<std::mutex> lock(trackMutex_);
        pipeline_.reset();
        source_.reset();
    }
    // A dead stream's announcement must not describe the next one (review t1 M1).
    config_.packedAlpha = cardSendsSbs_;
    config_.announcedPackedWidth = 0;
    config_.announcedPackedHeight = 0;
    config_.announcedDisplayWidth = 0;
    config_.announcedDisplayHeight = 0;
    lastAppliedAlphaRevision_ = 0;
    decoder_.reset();
    unpacker_.reset();
    unpackerReady_ = false;
    staged_.Reset();
    stagedFormat_ = DXGI_FORMAT_UNKNOWN;
    stagedWidth_ = 0;
    stagedHeight_ = 0;
    preparedPackedWidth_ = 0;
    preparedPackedHeight_ = 0;
    fatalVideoError_ = false;
    decodeErrorLogged_ = false;
    videoPathOpen_ = false;
    lastVideoFrameMs_ = -1;
    stallStarted_ = false;
    stallWiped_ = false;
    reconnectAttempts_ = 0;
    nextReconnectAtMs_ = -1;
    lastDecodeMs_.reset();
    lastRttPollMs_ = -1;
    lastLoggedRttMs_ = -1;
    lastLoggedRecoveryMs_ = -1;
    lastMeasuredRttMs_.reset();
    lastNetStatsLogMs_ = -1;
    lastLoggedRtxRestored_ = 0;
    lastLoggedNacks_ = 0;
    lastLoggedFramesLost_ = 0;
    lastLoggedLateDrops_ = 0;
    lastLoggedKeyframes_ = 0;
    preKeyframeUnitsSkipped_ = 0;
}

namespace {

ViewerConfig viewerConfigFrom(const WorkerConfig &config)
{
    ViewerConfig viewer;
    viewer.streamId = config.streamId;
    viewer.room = config.room;
    viewer.password = config.password;
    viewer.salt = config.salt;
    viewer.wss = config.wss;
    viewer.passwordDisabled = config.passwordDisabled;
    if (!config.allowedVideoCodecs.empty()) {
        viewer.allowedVideoCodecs = config.allowedVideoCodecs;
    } else {
        std::vector<std::string> probed;
        auto checkCodec = [&](VideoCodec codec, const char *name) {
            const DecoderCapabilities caps = probeDecoders(codec);
            if (caps.mfAvailable || caps.ffmpegAvailable) {
                probed.emplace_back(name);
            }
        };
        checkCodec(VideoCodec::H264, "H264");
        checkCodec(VideoCodec::H265, "H265");
        checkCodec(VideoCodec::AV1, "AV1");
        if (!probed.empty()) {
            viewer.allowedVideoCodecs = std::move(probed);
        }
    }
    return viewer;
}

}  // namespace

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
    callbackGate_->closeAndWait();
    config_ = config;
    cardSendsSbs_ = config.packedAlpha;
    // The card's explicit "sender packs SBS" declaration starts an unannounced packed stream as
    // packed. A publisher's packed-sbs-v1 announcement, once acknowledged, overrides it; nothing here
    // guesses a layout from geometry.
    setUnpackParams(config_.splitFraction, config_.limitedRange, config_.alphaGain,
                    config_.alphaLift);
    // A new session has not acknowledged anything yet; adopting an old announcement would apply a
    // layout the publisher never described for this stream.
    lastAppliedAlphaRevision_ = 0;

    // The sender is created lazily at the first frame's geometry: SpoutDX fixes a sender's format at
    // open time, and the display size only arrives with the decoded frame (or the announcement).
    if (sink_ == nullptr) {
        // No injected sink: the worker publishes through SpoutDX itself.
        auto spout = std::make_unique<SpoutVideoSink>(device_.Get());
        spout->setName(config.senderName);
        sink_ = std::move(spout);
    }

    ViewerConfig viewer = viewerConfigFrom(config);
    session_ = std::make_shared<ViewerSession>(signaling_.get(), viewer);
    wireSessionCallbacks();

    std::string startError;
    if (!session_->start(&startError)) {
        return failOpen(startError.empty() ? "the viewer session did not start" : startError);
    }
    videoPathOpen_ = true;
    return true;
}

void ReceiverWorker::wireSessionCallbacks()
{
    if (session_ == nullptr) {
        return;
    }
    callbackGate_->reopen();
    const std::weak_ptr<bool> weakAlive = callbackAlive_;
    const std::weak_ptr<TrackCallbackGate> weakGate = callbackGate_;
    const std::weak_ptr<ViewerSession> weakSession = session_;
    // A received track creates exactly one receive path, chosen from the codec the SDP offer actually
    // negotiated. Pre-picking H.264 before the offer (review 03#3) routed HEVC and AV1 into an H.264
    // pipeline and decoder, which produced nothing at all. The gate and weak tokens keep a callback
    // from a stopped/destroyed session from installing its pipeline after teardown (review t1 H2).
    session_->setOnVideoTrack([this, weakAlive, weakGate, weakSession] {
        const auto gate = weakGate.lock();
        const auto alive = weakAlive.lock();
        if (!gate || !alive || !gate->enter()) {
            return;
        }
        struct Leave {
            std::shared_ptr<TrackCallbackGate> gate;
            ~Leave() { gate->leave(); }
        } leave{gate};
        const auto session = weakSession.lock();
        if (!session) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(trackMutex_);
            if (session.get() != session_.get()) {
                return;  // a previous session's callback, not the one this worker is running
            }
        }
        auto track = session->videoTrack();
        if (!track) {
            return;
        }
        const ViewerCodec negotiated = session->codec();
        const VideoCodec negotiatedVideo = videoCodecForViewerCodec(negotiated);
        const auto receiveCodec = receiveCodecFor(negotiated);
        if (!receiveCodec.has_value()) {
            return;
        }
        int bufferMs = 0;
        {
            std::lock_guard<std::mutex> lock(trackMutex_);
            bufferMs = config_.bufferMs;
        }
        auto pipeline = std::make_shared<ReceiveMediaPipeline>(*receiveCodec, 48);
        pipeline->setBufferMs(bufferMs);
        pipeline->setRecoveryFloorEnabled(true);
        if (const auto rtt = session->roundTripTimeMs()) {
            pipeline->setRttMs(*rtt);
        }
        const int mediaPt = session->videoPayloadType();
        const int rtxPt = session->videoRtxPayloadType();
        if (mediaPt > 0 && mediaPt <= 127 && rtxPt > 0 && rtxPt <= 127) {
            pipeline->setRtxPayloadType(static_cast<std::uint8_t>(rtxPt),
                                        static_cast<std::uint8_t>(mediaPt));
        }
        // RTCP first, then the pipeline: attach chains the previous handler behind its own and
        // dispatches the tail first, so the RTCP session has to be that tail.
        installViewerReceivePath(*track, [pipeline, track](rtc::Track &) { pipeline->attach(track); });
        auto source = std::make_shared<SessionAccessUnitSource>(pipeline);
        std::lock_guard<std::mutex> lock(trackMutex_);
        config_.codec = negotiatedVideo;
        pipeline_ = std::move(pipeline);
        source_ = std::move(source);
    });

    // The audio half of the same receive path: the session answers the offer's opus/48000/2 m-line
    // recvonly and surfaces the track here, so the worker depacketizes it with
    // rtc::OpusRtpDepacketizer (03#3 audio). Installed before start(), because the track arrives with
    // the answer; the immediate check covers a session that already had it.
    session_->setOnAudioTrack([this, weakAlive, weakGate, weakSession] {
        const auto gate = weakGate.lock();
        const auto alive = weakAlive.lock();
        if (!gate || !alive || !gate->enter()) {
            return;
        }
        struct Leave {
            std::shared_ptr<TrackCallbackGate> gate;
            ~Leave() { gate->leave(); }
        } leave{gate};
        const auto session = weakSession.lock();
        if (!session) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(trackMutex_);
            if (session.get() != session_.get()) {
                return;
            }
        }
        auto track = session->audioTrack();
        if (track) {
            attachAudioTrack(track);
        }
    });
    if (auto audioTrack = session_->audioTrack()) {
        attachAudioTrack(audioTrack);
    }
}

bool ReceiverWorker::restartVideoSession(std::string *error)
{
    if (signaling_ == nullptr) {
        if (error != nullptr) {
            *error = "no signalling port is available";
        }
        return false;
    }
    // No track callback from the old session may run while its session/pipeline is replaced.
    callbackGate_->closeAndWait();
    if (session_ != nullptr) {
        session_->stop();
        session_.reset();
    }
    {
        std::lock_guard<std::mutex> lock(trackMutex_);
        source_.reset();
        pipeline_.reset();
    }
    // A new offer may negotiate a different codec or geometry, and prepareVideoPath() returns early
    // when the decoder already exists at the old size. Dropping the decoder and unpacker is what makes
    // the next first frame build the path for the new stream.
    decoder_.reset();
    unpacker_.reset();
    unpackerReady_ = false;
    preparedPackedWidth_ = 0;
    preparedPackedHeight_ = 0;
    videoError_.clear();
    fatalVideoError_ = false;
    decodeErrorLogged_ = false;
    lastRttPollMs_ = -1;
    lastLoggedRttMs_ = -1;
    lastLoggedRecoveryMs_ = -1;
    lastMeasuredRttMs_.reset();
    lastNetStatsLogMs_ = -1;
    lastLoggedRtxRestored_ = 0;
    lastLoggedNacks_ = 0;
    lastLoggedFramesLost_ = 0;
    lastLoggedLateDrops_ = 0;
    lastLoggedKeyframes_ = 0;
    preKeyframeUnitsSkipped_ = 0;
    // The replacement stream starts from the card's own declaration, not from the dead stream's
    // acknowledged announcement or its geometry (review t1 M1).
    config_.packedAlpha = cardSendsSbs_;
    config_.announcedPackedWidth = 0;
    config_.announcedPackedHeight = 0;
    config_.announcedDisplayWidth = 0;
    config_.announcedDisplayHeight = 0;
    lastAppliedAlphaRevision_ = 0;

    session_ = std::make_shared<ViewerSession>(signaling_.get(), viewerConfigFrom(config_));
    wireSessionCallbacks();
    if (!session_->start(error)) {
        callbackGate_->closeAndWait();
        session_->stop();
        session_.reset();
        return false;
    }
    return true;
}

void ReceiverWorker::serviceVideoStall(std::int64_t nowMs)
{
    if (state_ != WorkerState::Live || !videoPathOpen_ || lastVideoFrameMs_ < 0) {
        return;
    }
    const std::int64_t silentMs = nowMs - lastVideoFrameMs_;
    if (silentMs < kVideoSilenceMs) {
        return;
    }
    std::shared_ptr<ReceiveMediaPipeline> pipeline;
    {
        std::lock_guard<std::mutex> lock(trackMutex_);
        pipeline = pipeline_;
    }
    if (pipeline != nullptr) {
        const std::int64_t lastRtp = pipeline->lastRtpArrivalMs();
        if (lastRtp > 0 && nowMs >= lastRtp &&
            (nowMs - lastRtp) < kVideoSilenceMs &&
            silentMs < kVideoRecoverySilenceMs) {
            pipeline->requestKeyframe();
            return;
        }
    }
    if (!stallStarted_) {
        stallStarted_ = true;
        nextReconnectAtMs_ = nowMs;
        spdlog::warn("[Reconnect] no video for {} ms; starting reconnect attempts", silentMs);
    }
    if (silentMs >= kVideoHoldMs) {
        if (!stallWiped_) {
            stallWiped_ = true;
            // Hold the last frame for kVideoHoldMs, then publish a transparent frame. The clear holds
            // for one second and the last zero frame remains in the shared texture, so OBS fades to
            // nothing instead of freezing the avatar forever.
            if (sink_ != nullptr) {
                sink_->clearAsync();
            }
            spdlog::warn("[Reconnect] no video for {} ms; wiped the Spout frame", silentMs);
        }
    }
    if (reconnectAttempts_ >= kReconnectAttempts) {
        setState(WorkerState::Failed,
                 "sender stopped responding: " + std::to_string(kReconnectAttempts) +
                     " reconnect attempts failed; card deactivated");
        return;
    }
    if (nowMs < nextReconnectAtMs_) {
        return;
    }
    ++reconnectAttempts_;
    ++viewerReconnectAttempts_;
    const int nextDelayMs = reconnectDelayMsForAttempt(reconnectAttempts_);
    nextReconnectAtMs_ = nowMs + nextDelayMs;
    stateDetail_ = "attempt " + std::to_string(reconnectAttempts_) + "/" +
                   std::to_string(kReconnectAttempts);
    std::string error;
    if (!restartVideoSession(&error)) {
        spdlog::warn("[Reconnect] attempt {}/{} failed: {}", reconnectAttempts_,
                     kReconnectAttempts, error);
    } else {
        spdlog::info("[Reconnect] viewer session restarted (attempt {}/{}, next retry in {}s)",
                     reconnectAttempts_,
                     kReconnectAttempts,
                     nextDelayMs / 1000);
    }
}

bool ReceiverWorker::stageDecodedSlice(const DecodedFrame &frame, int sourceX, int sourceY,
                                       int width, int height)
{
    if (width <= 0 || height <= 0) {
        videoError_ = "the decoder reported an empty visible picture";
        return false;
    }
    const DXGI_FORMAT format = frame.format;
    const bool fourTwoZero = format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010;
    if (fourTwoZero && (((sourceX & 1) != 0) || ((sourceY & 1) != 0))) {
        // A 4:2:0 chroma block spans two rows and two columns, so an odd crop origin cannot be copied
        // without resampling. Refuse it by name instead of issuing an unaligned copy.
        videoError_ = "the decoder's 4:2:0 crop origin " + std::to_string(sourceX) + "," +
                      std::to_string(sourceY) + " is not chroma-aligned";
        fatalVideoError_ = true;
        return false;
    }
    // NV12 and P010 require an even width and height. Stage an odd visible picture at the next even
    // size; the unpacker reads only the visible rectangle.
    const int stagedWidth = fourTwoZero ? ((width + 1) & ~1) : width;
    const int stagedHeight = fourTwoZero ? ((height + 1) & ~1) : height;
    if (staged_ == nullptr || stagedFormat_ != format || stagedWidth_ != stagedWidth ||
        stagedHeight_ != stagedHeight) {
        D3D11_TEXTURE2D_DESC description{};
        description.Width = static_cast<UINT>(stagedWidth);
        description.Height = static_cast<UINT>(stagedHeight);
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
        stagedWidth_ = stagedWidth;
        stagedHeight_ = stagedHeight;
    }
    // Copy just the visible picture rectangle, starting at the decoder's crop origin. The unpacker
    // pins a TEXTURE2DARRAY view to the decoded slice itself; this copy exists to apply a non-centred
    // conformance crop and to give non-SRV decoder textures a viewable 2D texture. A 4:2:0 copy
    // rounds the rectangle up to cover the even destination while staying inside the decoded texture.
    const int copyWidth = fourTwoZero ? std::min(stagedWidth, frame.width - sourceX) : width;
    const int copyHeight = fourTwoZero ? std::min(stagedHeight, frame.height - sourceY) : height;
    const D3D11_BOX sourceBox{static_cast<UINT>(sourceX), static_cast<UINT>(sourceY), 0,
                              static_cast<UINT>(sourceX + copyWidth),
                              static_cast<UINT>(sourceY + copyHeight), 1};
    context_->CopySubresourceRegion(staged_.Get(), 0, 0, 0, 0, frame.texture,
                                    static_cast<UINT>(frame.arraySlice), &sourceBox);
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
    // is plain W x H and packed equals display. The decoded picture is authoritative for the packed
    // geometry: a sender can change resolution without re-announcing, so preferring the announced
    // sizes over the decoded ones either crops the picture or fails the card (review t3 R1). The
    // coded texture may be taller than the visible picture (1080 codes as 1088) and the picture may
    // sit at cropLeft/cropTop; both are texture properties, never packed geometry.
    const int codedWidth = frame.width;
    const int codedHeight = frame.height;
    const int visibleWidth = frame.visibleWidth > 0 ? frame.visibleWidth : codedWidth;
    const int visibleHeight = frame.visibleHeight > 0 ? frame.visibleHeight : codedHeight;
    const int cropLeft = frame.cropLeft > 0 ? frame.cropLeft : 0;
    const int cropTop = frame.cropTop > 0 ? frame.cropTop : 0;
    const bool sbs = config_.packedAlpha;

    // The publisher's announcement is still validated for its own internal consistency (a peer that
    // says "packed 320x180, display 160x90" describes 2W x 2H, which is not this wire format). It is
    // not allowed to override what the decoder actually produced.
    if (config_.announcedPackedWidth > 0 && config_.announcedPackedHeight > 0 &&
        config_.announcedDisplayWidth > 0 && config_.announcedDisplayHeight > 0) {
        const std::string announcementRefusal =
            geometryRefusal(videoCodec(), config_.announcedPackedWidth, config_.announcedPackedHeight,
                            config_.announcedDisplayWidth, config_.announcedDisplayHeight, sbs);
        if (!announcementRefusal.empty()) {
            videoError_ = announcementRefusal;
            fatalVideoError_ = true;
            return false;
        }
    }
    if (cropLeft + visibleWidth > codedWidth || cropTop + visibleHeight > codedHeight) {
        videoError_ = "the decoded visible picture " + std::to_string(visibleWidth) + "x" +
                      std::to_string(visibleHeight) + " at " + std::to_string(cropLeft) + "," +
                      std::to_string(cropTop) + " does not fit the coded frame " +
                      std::to_string(codedWidth) + "x" + std::to_string(codedHeight);
        fatalVideoError_ = true;
        return false;
    }

    const int packedWidth = visibleWidth;
    const int packedHeight = visibleHeight;
    // Derived, never taken from an independent announcement: half the packed width for SBS, the
    // same width for opaque, and the packed height in both cases.
    const int displayWidth = sbs ? packedWidth / 2 : packedWidth;
    const int displayHeight = packedHeight;

    // The decoded geometry still has to obey the layout contract and the codec's encoder limit.
    const std::string refusal = geometryRefusal(videoCodec(), packedWidth, packedHeight, displayWidth,
                                                displayHeight, sbs);
    if (!refusal.empty()) {
        videoError_ = refusal;
        fatalVideoError_ = true;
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
        if (unpacker_ != nullptr) {
            unpacker_->clearViewCache();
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

    D3D11_TEXTURE2D_DESC sourceDesc{};
    frame.texture->GetDesc(&sourceDesc);
    if (frame.arraySlice < 0 ||
        static_cast<UINT>(frame.arraySlice) >= sourceDesc.ArraySize) {
        // Falling through to the staging copy would issue an out-of-range CopySubresourceRegion and
        // then publish whatever stale memory the staging texture held.
        videoError_ = "the decoder reported texture slice " + std::to_string(frame.arraySlice) +
                      " outside a " + std::to_string(sourceDesc.ArraySize) + "-slice texture";
        fatalVideoError_ = true;
        return false;
    }
    // A picture that starts at a non-zero crop origin has to be shifted before the unpacker reads
    // from (0,0); a texture without SHADER_RESOURCE bind has to be copied for the TEXTURE2DARRAY view.
    const bool hasCropOrigin = cropLeft > 0 || cropTop > 0;
    const bool directSlice = !hasCropOrigin &&
                             (sourceDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;

    ID3D11Texture2D *inputTexture = frame.texture;
    UINT inputSlice = static_cast<UINT>(frame.arraySlice);
    DXGI_FORMAT inputFormat = sourceDesc.Format;
    if (!directSlice) {
        if (!stageDecodedSlice(frame, cropLeft, cropTop, visibleWidth, visibleHeight)) {
            return false;
        }
        D3D11_TEXTURE2D_DESC stagedDesc{};
        staged_->GetDesc(&stagedDesc);
        sourceDesc = stagedDesc;
        inputTexture = staged_.Get();
        inputSlice = 0;
        inputFormat = stagedFormat_;
    }

    UnpackGeometry geometry;
    geometry.layout = sbs ? UnpackLayout::SideBySide : UnpackLayout::Opaque;
    geometry.packedWidth = packedWidth;
    geometry.packedHeight = packedHeight;
    geometry.displayWidth = displayWidth;
    geometry.displayHeight = displayHeight;

    if (!unpackGeometryFits(sourceDesc, geometry, depthFor(inputFormat), inputSlice)) {
        videoError_ = "the decoded frame does not fit the confirmed geometry";
        fatalVideoError_ = true;
        return false;
    }

    // The card's unpack controls, live: an atomic load per frame is cheaper than a lock and the
    // values only change when the operator moves a control.
    UnpackParams params;
    params.split = unpackSplit_.load();
    params.limitedRange = unpackLimitedRange_.load();
    params.gain = unpackGain_.load();
    params.lift = unpackLift_.load();
    // SBS: the colour half is the left half. Opaque: the whole frame is colour and the layout says
    // so; there is no split and no last column to lose.
    ID3D11Texture2D *target = ring_[static_cast<std::size_t>(ringIndex_)].Get();
    if (!unpacker_->unpack(inputTexture, inputSlice, geometry, depthFor(inputFormat), params,
                           target)) {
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
    if (sink_ != nullptr) {
        if (sink_->submit(published)) {
            ++framesUnpacked_;
            if (directSlice) {
                ++directSliceFrames_;
            } else {
                ++stagedSliceFrames_;
            }
            // A texture is reused only after two further submissions: SendTexture returns before the
            // copy has necessarily completed.
            ringIndex_ = (ringIndex_ + 1) % kRingSize;
            return true;
        }
        std::string sinkError;
        if (sink_->fatalError(&sinkError)) {
            if (!fatalVideoError_) {
                // The sender thread sees the Spout failure first; this is where the card log gets the
                // reason the card is about to fail.
                spdlog::error("[Spout] {}", sinkError);
            }
            videoError_ = sinkError;
            fatalVideoError_ = true;
        }
    }
    return false;
}

bool ReceiverWorker::deliverAccessUnit(const WorkerAccessUnit &unit)
{
    return deliverAccessUnitFrames(unit) > 0;
}

int ReceiverWorker::deliverAccessUnitFrames(const WorkerAccessUnit &unit)
{
    if (unit.bytes.empty()) {
        videoError_ = "empty access unit";
        return 0;
    }
    if (!prepareVideoPath(config_.announcedPackedWidth, config_.announcedPackedHeight)) {
        return 0;
    }
    // Measure the actual time spent inside the decoder's decode()/take() calls for this access
    // unit. Time outside those calls (crop, unpack, publish) is not decode cost.
    std::int64_t decodeUs = 0;
    const auto decodeStart = std::chrono::steady_clock::now();
    const bool accepted =
        decoder_->decode(unit.bytes.data(), unit.bytes.size(), unit.ptsMicroseconds);
    decodeUs += std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - decodeStart)
                    .count();
    if (!accepted) {
        lastDecodeMs_ = static_cast<double>(decodeUs) / 1000.0;
        videoError_ = "the decoder rejected the access unit: " + decoder_->lastError();
        if (!decodeErrorLogged_) {
            spdlog::warn("[Decode] {}", videoError_);
            decodeErrorLogged_ = true;
        }
        return 0;
    }
    // One accepted access unit; the drain below may publish more than one frame from it.
    ++framesAccepted_;
    // Drain all available decoded frames (up to a bounded cap) so buffered frames do not lag
    // behind or appear as phantom drops, forwarding each frame's own decoded PTS.
    int publishedCount = 0;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const auto takeStart = std::chrono::steady_clock::now();
        auto frame = decoder_->take();
        decodeUs += std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - takeStart)
                        .count();
        if (!frame.has_value()) {
            const std::string takeError = decoder_->lastError();
            if (!takeError.empty()) {
                videoError_ = "the decoder failed to produce a frame: " + takeError;
                if (!decodeErrorLogged_) {
                    spdlog::warn("[Decode] {}", videoError_);
                    decodeErrorLogged_ = true;
                }
            }
            break;
        }
        if (frame->texture == nullptr) {
            continue;
        }
        const std::int64_t pts = frame->ptsUs != 0 ? frame->ptsUs : unit.ptsMicroseconds;
        if (!publishFrame(*frame, pts)) {
            lastDecodeMs_ = static_cast<double>(decodeUs) / 1000.0;
            return publishedCount;
        }
        ++publishedCount;
    }
    if (publishedCount > 0) {
        videoError_.clear();
        decodeErrorLogged_ = false;
    }
    lastDecodeMs_ = static_cast<double>(decodeUs) / 1000.0;
    return publishedCount;
}

bool ReceiverWorker::start(const WorkerConfig &config, std::string *error)
{
    if (device_ == nullptr && !initialize(error)) {
        return false;
    }
    config_ = config;
    setUnpackParams(config_.splitFraction, config_.limitedRange, config_.alphaGain,
                    config_.alphaLift);
    startedAtMs_ = -1;
    firstFrameSeen_ = false;
    lastVideoFrameMs_ = -1;
    stallStarted_ = false;
    stallWiped_ = false;
    reconnectAttempts_ = 0;
    viewerReconnectAttempts_ = 0;
    lastDecodeMs_.reset();
    nextReconnectAtMs_ = -1;
    framesFetched_ = 0;
    framesAccepted_ = 0;
    framesSubmitted_ = 0;
    framesUnpacked_ = 0;
    directSliceFrames_ = 0;
    stagedSliceFrames_ = 0;
    ringIndex_ = 0;
    videoError_.clear();
    fatalVideoError_ = false;
    decodeErrorLogged_ = false;
    lastRttPollMs_ = -1;
    lastLoggedRttMs_ = -1;
    lastLoggedRecoveryMs_ = -1;
    lastMeasuredRttMs_.reset();
    lastNetStatsLogMs_ = -1;
    lastLoggedRtxRestored_ = 0;
    lastLoggedNacks_ = 0;
    lastLoggedFramesLost_ = 0;
    lastLoggedLateDrops_ = 0;
    lastLoggedKeyframes_ = 0;
    preKeyframeUnitsSkipped_ = 0;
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
    lastVideoFrameMs_ = -1;
    stallStarted_ = false;
    stallWiped_ = false;
    reconnectAttempts_ = 0;
    viewerReconnectAttempts_ = 0;
    lastDecodeMs_.reset();
    nextReconnectAtMs_ = -1;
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
            return;  // nothing to apply to; the next successful open applies the stored values
        }
        // The new endpoint starts its own stream, so the card's gain and mute must be re-applied
        // after the reopen or a device switch is silently a volume reset (review 03#19).
        audioOutput_->setVolumePercent(static_cast<float>(config_.volume));
        audioOutput_->setMuted(config_.mute);
    }
}

void ReceiverWorker::setAudioSource(std::unique_ptr<WorkerAudioSource> source)
{
    std::lock_guard<std::mutex> lock(trackMutex_);
    audioSource_ = std::move(source);
    audioQueue_.reset();
    rtpClock_.reset();
    audioTrack_.reset();
    audioSourceAttached_ = false;
    awaitingFec_ = false;
}

void ReceiverWorker::setAudioOutput(std::unique_ptr<WorkerAudioOutput> output)
{
    audioOutput_ = std::move(output);
}

bool ReceiverWorker::attachAudioTrack(const std::shared_ptr<rtc::Track> &track)
{
    if (!track) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(trackMutex_);
        const auto current = audioTrack_.lock();
        if (audioSourceAttached_ && current.get() == track.get()) {
            return false;  // same track, already attached; keep the live queue
        }
    }
    auto queue = std::make_shared<QueueAudioSource>();
    auto clock = std::make_shared<RtpTimestampClock>();

    // Audio has no NACK/PLI: the depacketizer alone turns RTP into Opus payloads. The video path's
    // RTCP receiving session exists for feedback the audio track does not send.
    track->setMediaHandler(std::make_shared<rtc::OpusRtpDepacketizer>());
    // The handler owns its queue and clock by value, so a track outliving the worker cannot dangle.
    track->onFrame([queue, clock](rtc::binary data, rtc::FrameInfo info) {
        queue->push(reinterpret_cast<const std::uint8_t *>(data.data()), data.size(),
                    clock->advance(info.timestamp));
    });

    std::lock_guard<std::mutex> lock(trackMutex_);
    // A sender stop/start (a new offer on the same worker) delivers a new track: replacing the queue
    // is the point, or the card plays a dead track's silence until it is restarted.
    audioQueue_ = queue;
    rtpClock_ = clock;
    audioSource_ = std::move(queue);
    audioTrack_ = track;
    audioSourceAttached_ = true;
    awaitingFec_ = false;
    return true;
}

void ReceiverWorker::pushAudioRtpForTesting(std::uint32_t rtpTimestamp, const std::uint8_t *data,
                                            std::size_t size)
{
    std::shared_ptr<void> queueHolder;
    std::shared_ptr<void> clockHolder;
    {
        std::lock_guard<std::mutex> lock(trackMutex_);
        if (!audioQueue_) {
            audioQueue_ = std::make_shared<QueueAudioSource>();
            rtpClock_ = std::make_shared<RtpTimestampClock>();
            if (!audioSource_) {
                audioSource_ = std::static_pointer_cast<WorkerAudioSource>(audioQueue_);
            }
        }
        queueHolder = audioQueue_;
        clockHolder = rtpClock_;
    }
    auto *queue = static_cast<QueueAudioSource *>(queueHolder.get());
    auto *clock = static_cast<RtpTimestampClock *>(clockHolder.get());
    queue->push(data, size, clock->advance(rtpTimestamp));
}

std::vector<WorkerAudioPacket> ReceiverWorker::drainAudioPacketsForTesting()
{
    std::vector<WorkerAudioPacket> packets;
    std::shared_ptr<void> queueHolder;
    {
        std::lock_guard<std::mutex> lock(trackMutex_);
        queueHolder = audioQueue_;
    }
    if (queueHolder) {
        static_cast<QueueAudioSource *>(queueHolder.get())->drain(packets);
    }
    return packets;
}

bool ReceiverWorker::openAudioPath(const WorkerConfig &config, std::string *error)
{
    // Keep a session-attached RTP queue: it is the live feed, not state of the old path.
    closeAudioPathInternal(false);
    // Update only audio/identity settings so a negotiated video codec or packedAlpha flag set by
    // openVideoPath()/onVideoTrack() is never clobbered back to defaults.
    config_.audioDeviceId = config.audioDeviceId;
    config_.volume = std::clamp(config.volume, 0, 100);
    config_.mute = config.mute;
    config_.testTone = config.testTone;
    config_.card = config.card;
    if (!config.senderName.empty()) {
        config_.senderName = config.senderName;
    }
    if (!config.streamId.empty()) {
        config_.streamId = config.streamId;
    }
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
    closeAudioPathInternal(true);
}

void ReceiverWorker::closeAudioPathInternal(bool dropAttachedSource)
{
    if (audioOutput_ != nullptr) {
        audioOutput_->close();
    }
    audioDecoder_.reset();
    if (audioWindow_ != nullptr) {
        audioWindow_->stop();
        audioWindow_.reset();
    }
    {
        std::lock_guard<std::mutex> lock(trackMutex_);
        if (dropAttachedSource && audioSourceAttached_) {
            audioSource_.reset();  // a received track's queue dies with the path
            audioQueue_.reset();
            rtpClock_.reset();
            audioTrack_.reset();
            audioSourceAttached_ = false;
        }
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

    // One pump tick must be able to hand the renderer everything that arrived since the last one. The
    // old code popped a single Opus packet per tick, and a 10 ms sleep on Windows is ~15.6 ms without
    // timeBeginPeriod, so 100 packets/s could never be consumed at ~64 ticks/s - audio fell behind by
    // construction, and a blocking Spout send() made it worse (review 03#13). The bound keeps a
    // pathological burst from monopolising the tick.
    constexpr int kAudioPacketsPerPump = 64;
    bool submitted = false;
    std::shared_ptr<WorkerAudioSource> audioSource;
    {
        std::lock_guard<std::mutex> lock(trackMutex_);
        audioSource = audioSource_;
    }
    // End media time of a block that decoded `frames` frames starting at `startUs`.
    const auto blockEndSeconds = [](std::int64_t startUs, int frames) {
        return (static_cast<double>(startUs) +
                static_cast<double>(frames) * 1000000.0 / 48000.0) /
               1000000.0;
    };
    for (int burst = 0; burst < kAudioPacketsPerPump; ++burst) {
        WorkerAudioPacket packet;
        const bool havePacket = audioSource != nullptr && audioSource->next(packet);
        if (!havePacket) {
            // Tail of the stream, or a stall: no packet can carry in-band FEC for the held gap, so this
            // is the one place PLC is used. One frame, then the renderer runs on silence.
            if (awaitingFec_.load() && audioDecoder_ != nullptr) {
                awaitingFec_ = false;
                const int frames = audioDecoder_->concealLoss();
                if (frames < 0) {
                    audioError_ = "the Opus decoder refused concealment: " + audioDecoder_->error();
                    return false;
                }
                audioConcealedFrames_ += static_cast<std::uint64_t>(frames);
                return submitDecodedAudio(frames,
                                          blockEndSeconds(awaitingFecPtsUs_.load(), frames)) ||
                       submitted;
            }
            break;
        }

        if (packet.lost || packet.opus.empty()) {
            // Opus in-band FEC recovers only the single immediately preceding frame. On a burst of
            // N >= 2 consecutive lost packets, emit PLC for the earlier held loss before holding
            // the newest loss for FEC, so the audio timeline is not shortened by (N - 1) frames.
            if (awaitingFec_.load() && audioDecoder_ != nullptr) {
                const int frames = audioDecoder_->concealLoss();
                if (frames < 0) {
                    audioError_ = "the Opus decoder refused concealment: " + audioDecoder_->error();
                    return false;
                }
                audioConcealedFrames_ += static_cast<std::uint64_t>(frames);
                submitted =
                    submitDecodedAudio(frames, blockEndSeconds(awaitingFecPtsUs_.load(), frames)) ||
                    submitted;
            }
            awaitingFecPtsUs_ = packet.ptsMicroseconds;
            awaitingFec_ = true;
            continue;
        }

        if (awaitingFec_.load()) {
            awaitingFec_ = false;
            // One frame for the gap: the FEC call reconstructs the missing frame this packet's
            // redundancy describes, which ends where this packet starts.
            const int recovered = audioDecoder_->decode(packet.opus.data(), packet.opus.size(), true);
            if (recovered < 0) {
                audioError_ = "the Opus decoder rejected a FEC packet: " + audioDecoder_->error();
                return false;
            }
            ++audioFecDecodes_;
            submitted =
                submitDecodedAudio(recovered, static_cast<double>(packet.ptsMicroseconds) / 1000000.0) ||
                submitted;
        }

        const int frames = audioDecoder_->decode(packet.opus.data(), packet.opus.size(), false);
        if (frames < 0) {
            audioError_ = "the Opus decoder rejected a packet: " + audioDecoder_->error();
            return false;
        }
        submitted =
            submitDecodedAudio(frames, blockEndSeconds(packet.ptsMicroseconds, frames)) || submitted;
    }
    return submitted;
}

bool ReceiverWorker::submitDecodedAudio(int frames, double mediaEndSeconds)
{
    if (frames <= 0) {
        return false;
    }
    if (audioOutput_ == nullptr) {
        audioError_ = "the audio output is not open";
        return false;
    }
    audioOutput_->submit(audioDecoder_->samples().data(), static_cast<std::size_t>(frames));
    audioOutput_->setMediaPositionSeconds(mediaEndSeconds);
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
    std::shared_ptr<ReceiveMediaPipeline> pipeline;
    const int clamped = std::clamp(bufferMs, 0, 250);
    {
        std::lock_guard<std::mutex> lock(trackMutex_);
        config_.bufferMs = clamped;
        pipeline = pipeline_;
    }
    // Runtime updates must reach the live pipeline, not just the config the next start would read.
    if (pipeline != nullptr) {
        pipeline->setBufferMs(clamped);
    }
}
void ReceiverWorker::setUnpackParams(double splitFraction, bool limitedRange, double alphaGain,
                                    double alphaLift)
{
    // Clamped like the supervisor does, so a message that slipped past the decoder cannot push the
    // shader outside the band it was designed for.
    unpackSplit_.store(std::clamp(splitFraction, 0.40, 0.60));
    unpackLimitedRange_.store(limitedRange);
    unpackGain_.store(std::clamp(alphaGain, 0.0, 4.0));
    unpackLift_.store(std::clamp(alphaLift, -1.0, 1.0));
}

bool ReceiverWorker::audioTrackAttached() const
{
    std::lock_guard<std::mutex> lock(trackMutex_);
    return audioSourceAttached_;
}

VideoCodec ReceiverWorker::videoCodec() const
{
    std::lock_guard<std::mutex> lock(trackMutex_);
    return config_.codec;
}

int ReceiverWorker::effectiveBufferMs() const
{
    std::shared_ptr<ReceiveMediaPipeline> pipeline;
    int configured = 0;
    {
        std::lock_guard<std::mutex> lock(trackMutex_);
        pipeline = pipeline_;
        configured = config_.bufferMs;
    }
    return pipeline != nullptr ? pipeline->bufferMs() : configured;
}

int ReceiverWorker::recommendedPumpWaitMs(std::int64_t nowMs) const
{
    std::shared_ptr<ReceiveMediaPipeline> pipeline;
    {
        std::lock_guard<std::mutex> lock(trackMutex_);
        pipeline = pipeline_;
    }
    if (!pipeline) {
        return 10;
    }
    const double frameMs = pipeline->estimatedFrameIntervalMs();
    const int idleWait = std::clamp(static_cast<int>(std::floor(frameMs / 4.0)), 2, 10);
    if (const auto dueDelay = pipeline->nextReleaseDelayMs(nowMs)) {
        if (*dueDelay <= 0) {
            return 0;
        }
        return std::clamp(static_cast<int>(*dueDelay), 1, idleWait);
    }
    return idleWait;
}

void ReceiverWorker::applyPackedAlphaAnnouncement()
{
    if (session_ == nullptr) {
        return;
    }
    if (!session_->alphaAcknowledged()) {
        // A same-session re-offer replaces the peer and clears its acknowledgement. The layout the
        // old peer announced must not describe the replacement stream; a new accepted announcement
        // carries a newer session revision and will be applied on a later tick.
        if (lastAppliedAlphaRevision_ != 0) {
            config_.packedAlpha = cardSendsSbs_;
            config_.announcedPackedWidth = 0;
            config_.announcedPackedHeight = 0;
            config_.announcedDisplayWidth = 0;
            config_.announcedDisplayHeight = 0;
            lastAppliedAlphaRevision_ = 0;
        }
        return;
    }
    const std::uint64_t revision = session_->alphaAnnouncementRevision();
    if (revision == 0 || revision == lastAppliedAlphaRevision_) {
        return;
    }
    const PackedAlphaLayout layout = packedAlphaLayoutFrom(session_->alphaMeta());
    config_.packedAlpha = layout.packed;
    config_.announcedPackedWidth = layout.packedWidth;
    config_.announcedPackedHeight = layout.packedHeight;
    config_.announcedDisplayWidth = layout.displayWidth;
    config_.announcedDisplayHeight = layout.displayHeight;
    lastAppliedAlphaRevision_ = revision;
}

bool ReceiverWorker::pump(std::int64_t nowMs)
{
    if (state_ != WorkerState::Starting && state_ != WorkerState::Live) {
        return false;
    }
    if (startedAtMs_ < 0) {
        startedAtMs_ = nowMs;
    }
    // The window rolls on every tick, not only on a published frame: a second with no frames is a
    // genuine zero rate, and a stream that goes quiet must not keep reporting its last one forever.
    latchStatsWindow(nowMs);

    // Audio advances on every tick, independently of whether a video frame was ready: a stream whose
    // video stalls must not lose its sound.
    pumpAudio();
    // Audio has no jitter buffer of its own: every packet is rendered as it arrives, so the counters
    // that explain a click are the decoder's conceal/FEC counts and the sink's underruns. Cheap to
    // log, and the card log is the only place a field report can show them.
    if (audioPathOpen_ && audioOutput_ != nullptr && nowMs - lastAudioLogMs_ >= 2000) {
        const std::uint64_t underruns = audioOutput_->underruns();
        if (audioFramesSubmitted_ > 0 || audioFecDecodes_ > 0 ||
            audioConcealedFrames_ > 0 || underruns > 0) {
            lastAudioLogMs_ = nowMs;
            spdlog::info("[Audio] frames={} fec={} concealed={} underruns={} rms={:.3f}",
                         audioFramesSubmitted_, audioFecDecodes_, audioConcealedFrames_,
                         underruns, audioOutput_->levelRms());
        }
    }
    // The publisher's packed-sbs-v1 announcement is adopted whenever its session revision changes,
    // before the next frame decides a layout: an unacknowledged stream keeps the card's declaration
    // instead of guessing SBS, and a same-session re-offer drops the old peer's layout.
    applyPackedAlphaAnnouncement();

    std::shared_ptr<WorkerAccessUnitSource> source;
    std::shared_ptr<ReceiveMediaPipeline> pipeline;
    {
        std::lock_guard<std::mutex> lock(trackMutex_);
        source = source_;
        pipeline = pipeline_;
    }
    if (session_ != nullptr && pipeline != nullptr &&
        (lastRttPollMs_ < 0 || nowMs - lastRttPollMs_ >= 1000)) {
        lastRttPollMs_ = nowMs;
        if (const auto rtt = session_->roundTripTimeMs()) {
            lastMeasuredRttMs_ = *rtt;
            pipeline->setRttMs(*rtt);
            const int recoveryMs = pipeline->effectiveRecoveryWindowMs();
            if (lastLoggedRecoveryMs_ < 0 || std::abs(recoveryMs - lastLoggedRecoveryMs_) >= 50) {
                spdlog::info("[Net] RTT={} ms -> NACK recovery window={} ms (playout buffer={} ms)",
                             *rtt, recoveryMs, pipeline->bufferMs());
                lastLoggedRttMs_ = *rtt;
                lastLoggedRecoveryMs_ = recoveryMs;
            }
        }
    }
    if (pipeline != nullptr && firstFrameSeen_ &&
        (lastNetStatsLogMs_ < 0 || nowMs - lastNetStatsLogMs_ >= 10000)) {
        lastNetStatsLogMs_ = nowMs;
        const std::uint64_t rtx = pipeline->rtxPacketsRestored();
        const std::uint64_t nacks = pipeline->nackPacketsSent();
        const std::uint64_t lost = pipeline->framesLost();
        const std::uint64_t late = pipeline->lateDropped();
        const std::uint64_t plis = pipeline->keyframeRequests();
        if (rtx > lastLoggedRtxRestored_ || nacks > lastLoggedNacks_ ||
            lost > lastLoggedFramesLost_ || late > lastLoggedLateDrops_ ||
            plis > lastLoggedKeyframes_) {
            spdlog::info("[Net] video rtx_restored={} (+{}) nacks={} (+{}) frames_lost={} (+{}) "
                         "late_drops={} (+{}) plis={} (+{}) rtt={}ms buf={}ms",
                         rtx, rtx - lastLoggedRtxRestored_,
                         nacks, nacks - lastLoggedNacks_,
                         lost, lost - lastLoggedFramesLost_,
                         late, late - lastLoggedLateDrops_,
                         plis, plis - lastLoggedKeyframes_,
                         lastMeasuredRttMs_.value_or(-1),
                         pipeline->bufferMs());
            lastLoggedRtxRestored_ = rtx;
            lastLoggedNacks_ = nacks;
            lastLoggedFramesLost_ = lost;
            lastLoggedLateDrops_ = late;
            lastLoggedKeyframes_ = plis;
        }
    }
    WorkerAccessUnit unit;
    const bool haveUnit = source != nullptr && source->nextAt(unit, nowMs);
    if (haveUnit) {
        if (!firstFrameSeen_ && !unit.keyframe) {
            ++preKeyframeUnitsSkipped_;
            if (preKeyframeUnitsSkipped_ == 1) {
                spdlog::info("[Decode] Waiting for first complete keyframe before decoding");
            }
            if (pipeline != nullptr) {
                pipeline->requestKeyframe();
            }
            if (nowMs - startedAtMs_ >= kFirstFrameTimeoutMs) {
                if (videoError_.empty()) {
                    videoError_ = "no complete keyframe received; check packet loss or RTT";
                }
                std::string detail =
                    "no first frame within " + std::to_string(kFirstFrameTimeoutMs) +
                    " ms (" + videoError_ + ")";
                spdlog::error("[Decode] {}", detail);
                setState(WorkerState::Failed, std::move(detail));
            }
            return false;
        }
        ++framesFetched_;
        statsWindowBytes_ += unit.bytes.size();
        const int published = deliverAccessUnitFrames(unit);
        if (published > 0) {
            framesSubmitted_ += static_cast<std::uint64_t>(published);
            statsWindowFrames_ += static_cast<std::uint64_t>(published);
            if (!firstFrameSeen_) {
                firstFrameSeen_ = true;
                setState(WorkerState::Live, {});
            }
            if (stallStarted_ || stallWiped_ || reconnectAttempts_ > 0) {
                spdlog::info("[Reconnect] video recovered after {} attempt(s)", reconnectAttempts_);
                stallStarted_ = false;
                stallWiped_ = false;
                reconnectAttempts_ = 0;
                nextReconnectAtMs_ = -1;
                stateDetail_.clear();
            }
            lastVideoFrameMs_ = nowMs;
            if (fatalVideoError_ && !videoError_.empty()) {
                setState(WorkerState::Failed, videoError_);
                return false;
            }
            return true;
        }
        if (!videoError_.empty() && (decoder_ == nullptr || fatalVideoError_)) {
            setState(WorkerState::Failed, videoError_);
        }
        serviceVideoStall(nowMs);
        return false;
    }

    // A rejected offer (no supported codec, a PeerConnection/setRemoteDescription failure, a refused
    // codec answer) is a named session failure; surface its own reason now instead of waiting out the
    // first-frame timeout and reporting an anonymous "no first frame" (t2 M3). Once a frame has been
    // published the card is live media: a transient signalling error must not tear it down, and the
    // stall/reconnect path owns recovering a dead stream.
    if (!firstFrameSeen_ && session_ != nullptr && session_->state() == ViewerState::Failed) {
        const std::string detail = session_->lastError();
        setState(WorkerState::Failed, detail.empty() ? "the viewer session failed" : detail);
        return false;
    }

    if (!firstFrameSeen_ && nowMs - startedAtMs_ >= kFirstFrameTimeoutMs) {
        std::string detail =
            "no first frame within " + std::to_string(kFirstFrameTimeoutMs) + " ms";
        if (!videoError_.empty()) {
            detail += " (" + videoError_ + ")";
        } else if (preKeyframeUnitsSkipped_ > 0) {
            detail += " (no complete keyframe received; check packet loss or RTT)";
        }
        spdlog::error("[Decode] {}", detail);
        setState(WorkerState::Failed, std::move(detail));
    }
    serviceVideoStall(nowMs);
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
            return stallStarted_ ? "reconnecting" : "live";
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

// Roll the one-second window: what was published and fetched inside it becomes the reported rate. A
// caller that never advances the clock (a test driving pump(fixed)) simply keeps the last latch.
void ReceiverWorker::latchStatsWindow(std::int64_t nowMs)
{
    if (statsWindowStartMs_ < 0) {
        statsWindowStartMs_ = nowMs;
        return;
    }
    const std::int64_t elapsedMs = nowMs - statsWindowStartMs_;
    if (elapsedMs < 1000) {
        return;
    }
    const double seconds = static_cast<double>(elapsedMs) / 1000.0;
    statsFps_ = static_cast<double>(statsWindowFrames_) / seconds;
    // Bits per second over the window, in the units the card shows.
    statsBitrateKbps_ =
        static_cast<int>((static_cast<double>(statsWindowBytes_) * 8.0) / seconds / 1000.0);
    statsWindowFrames_ = 0;
    statsWindowBytes_ = 0;
    statsWindowStartMs_ = nowMs;
}

WorkerStats ReceiverWorker::stats() const
{
    WorkerStats stats;
    stats.framesDecoded = framesUnpacked_;
    // Access units that reached the decoder but were not accepted by it. A unit the decoder retains
    // after an AVERROR(EAGAIN) refusal is counted accepted: decode() returns true while it is held, so
    // no separate retained-input subtraction belongs here. Counting access units keeps numerator and
    // denominator in the same unit: one unit can publish more than one frame, so subtracting published
    // frames mixed units and could mask a real drop.
    // The rates come from the one-second window latchStatsWindow() rolls on every tick.
    const std::uint64_t reachedDecoder = framesFetched_ > framesAccepted_ ? framesFetched_ - framesAccepted_ : 0;
    stats.fps = statsFps_;
    stats.bitrateKbps = statsBitrateKbps_;
    stats.framesDropped = reachedDecoder;
    VideoCodec currentCodec = VideoCodec::H264;
    {
        std::lock_guard<std::mutex> lock(trackMutex_);
        stats.bufferMs = config_.bufferMs;
        currentCodec = config_.codec;
    }
    // The live output's own meter: after gain and mute, so a muted card reads as silence.
    stats.audioLevelRms = audioOutput_ != nullptr ? audioOutput_->levelRms() : 0.0;
    // Facts the worker already holds: the negotiated codec, the selected decoder, and the geometry
    // from the last delivered frame. Empty/zero until the video path has opened, which the diagnostics
    // present as unknown instead of a guess.
    stats.codec = videoCodecName(currentCodec);
    stats.decoderBackend = decoderBackend_ == DecoderBackend::Auto
                               ? std::string()
                               : std::string(decoderBackendName(decoderBackend_));
    stats.codedWidth = codedWidth_;
    stats.codedHeight = codedHeight_;
    stats.displayWidth = displayWidth_;
    stats.displayHeight = displayHeight_;
    stats.decodeMs = lastDecodeMs_;
    stats.avOffsetMs = std::nullopt;
    if (audioOutput_ != nullptr) {
        const std::optional<int> offset = audioOutput_->avOffsetMs();
        if (offset.has_value()) {
            stats.avOffsetMs = static_cast<double>(*offset);
        }
    }
    stats.rttMs = lastMeasuredRttMs_;
    stats.viewerReconnectAttempts = viewerReconnectAttempts_;
    return stats;
}

void ReceiverWorker::setState(WorkerState state, std::string detail)
{
    state_ = state;
    stateDetail_ = std::move(detail);
}

PackedAlphaLayout packedAlphaLayoutFrom(const PackedAlphaMeta &meta)
{
    PackedAlphaLayout layout;
    // The carrier is the wire contract for packing ("2w": colour left, mask right). The layout name
    // is accepted too, so a publisher that only fills one of the two still describes itself.
    layout.packed = meta.carrier == "2w" || meta.layout == "sbs-h";
    layout.packedWidth = meta.packedW;
    layout.packedHeight = meta.packedH;
    layout.displayWidth = meta.displayW;
    layout.displayHeight = meta.displayH;
    return layout;
}

std::string ReceiverWorker::geometryRefusal(VideoCodec codec, int packedWidth, int packedHeight,
                                            int displayWidth, int displayHeight, bool packedAlpha)
{
    if (packedWidth <= 0 || packedHeight <= 0 || displayWidth <= 0 || displayHeight <= 0) {
        return "the announced geometry must be positive: packed " + std::to_string(packedWidth) +
               "x" + std::to_string(packedHeight) + ", display " + std::to_string(displayWidth) +
               "x" + std::to_string(displayHeight);
    }
    if (packedAlpha) {
        // Widen before doubling: the announcement is wire input, and 2 * displayWidth overflows int
        // for a hostile or corrupted value near INT_MAX (review t3 #6).
        if (static_cast<std::int64_t>(packedWidth) != 2 * static_cast<std::int64_t>(displayWidth) ||
            packedHeight != displayHeight) {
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
