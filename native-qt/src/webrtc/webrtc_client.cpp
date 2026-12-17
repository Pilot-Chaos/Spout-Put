#include "versus/webrtc/webrtc_client.h"
#include "video_send_failure.h"
#include "versus/media_defaults.h"
#include "versus/audio/red_packet.h"
#include "capture_sr_reporter.h"
#include "video_recovery.h"
#include "video_pacer.h"

#include "versus/webrtc/round_trip_time_policy.h"

#include <rtc/common.hpp>
#include <rtc/configuration.hpp>
#include <rtc/rtc.hpp>
#include <rtc/av1rtppacketizer.hpp>
#include <rtc/h264rtppacketizer.hpp>
#include <rtc/h265rtppacketizer.hpp>
#include <rtc/nalunit.hpp>
#include <rtc/plihandler.hpp>
#include <rtc/rtppacketizationconfig.hpp>
#include <rtc/rtppacketizer.hpp>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <unordered_map>
#include <thread>
#include <utility>
#include <variant>

namespace versus::webrtc {
namespace {

constexpr uint8_t kVideoPayloadType = 96;
constexpr uint8_t kAlphaVideoPayloadType = 97;
constexpr uint8_t kAudioPayloadType = 111;
constexpr uint8_t kMultichannelPayloadType = 112;
constexpr uint8_t kPcmPayloadType = 109;
constexpr uint8_t kRedPayloadType = 63;
constexpr uint32_t kVideoClockRate = rtc::RtpPacketizer::VideoClockRate;
constexpr uint32_t kAudioClockRate = rtc::OpusRtpPacketizer::DefaultClockRate;
constexpr size_t kMaxVp9RtpPayload = 1150;

std::string newMediaIdentity() {
    std::random_device random;
    std::ostringstream text;
    text << "gamecapture-" << std::hex << random() << random() << random() << random();
    return text.str();
}

// Thin wrapper over libdatachannel's NACK responder so repair packets handed
// back to the transport are counted for video transport diagnostics. Only the
// repair send is counted, never a NACK that finds nothing to resend.
class VideoNackResponder final : public rtc::MediaHandler {
  public:
    explicit VideoNackResponder(std::shared_ptr<ReceiverFeedback> feedback)
        : inner_(std::make_shared<rtc::RtcpNackResponder>()),
          feedback_(std::move(feedback)) {}

    void incoming(rtc::message_vector &messages, const rtc::message_callback &send) override {
        const rtc::message_callback countingSend =
            [feedback = feedback_, send](rtc::message_ptr packet) {
                send(std::move(packet));
                if (feedback) feedback->videoRetransmitted();
            };
        inner_->incoming(messages, countingSend);
    }

    void outgoing(rtc::message_vector &messages, const rtc::message_callback &send) override {
        inner_->outgoing(messages, send);
    }

  private:
    std::shared_ptr<rtc::RtcpNackResponder> inner_;
    std::shared_ptr<ReceiverFeedback> feedback_;
};

rtc::binary toBinary(const std::vector<uint8_t> &data) {
    rtc::binary out;
    out.reserve(data.size());
    for (uint8_t byte : data) {
        out.push_back(static_cast<rtc::byte>(byte));
    }
    return out;
}

bool sendVp9FrameRtp(const std::shared_ptr<rtc::Track> &track,
                     uint16_t &sequenceNumber,
                     uint32_t timestamp,
                     uint32_t ssrc,
                     uint8_t payloadType,
                     const std::vector<uint8_t> &vp9Frame,
                     VideoSendFailure *failure = nullptr) {
    if (failure) *failure = VideoSendFailure::SendFailed;
    if (!track || vp9Frame.empty()) {
        return false;
    }

    size_t offset = 0;
    bool first = true;
    try {
        while (offset < vp9Frame.size()) {
            const size_t remaining = vp9Frame.size() - offset;
            const bool last = remaining <= kMaxVp9RtpPayload;
            const size_t chunkLength = last ? remaining : kMaxVp9RtpPayload;

            rtc::binary packet(12 + 1 + chunkLength);
            auto *payload = reinterpret_cast<uint8_t *>(packet.data());
            payload[0] = 0x80;
            payload[1] = static_cast<uint8_t>(last ? (0x80 | payloadType) : payloadType);
            payload[2] = static_cast<uint8_t>((sequenceNumber >> 8) & 0xFF);
            payload[3] = static_cast<uint8_t>(sequenceNumber & 0xFF);
            ++sequenceNumber;
            payload[4] = static_cast<uint8_t>((timestamp >> 24) & 0xFF);
            payload[5] = static_cast<uint8_t>((timestamp >> 16) & 0xFF);
            payload[6] = static_cast<uint8_t>((timestamp >> 8) & 0xFF);
            payload[7] = static_cast<uint8_t>(timestamp & 0xFF);
            payload[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFF);
            payload[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFF);
            payload[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFF);
            payload[11] = static_cast<uint8_t>(ssrc & 0xFF);

            uint8_t descriptor = 0;
            if (first) descriptor |= 0x08;
            if (last) descriptor |= 0x04;
            payload[12] = descriptor;

            std::memcpy(payload + 13, vp9Frame.data() + offset, chunkLength);
            track->send(packet);
            offset += chunkLength;
            first = false;
        }
    } catch (const std::exception &e) {
        spdlog::warn("[WebRTC] Failed to send VP9 RTP packet: {}", e.what());
        if (failure) *failure = classifyVideoSendException(e.what(), track->isOpen());
        return false;
    } catch (...) {
        spdlog::warn("[WebRTC] Failed to send VP9 RTP packet");
        return false;
    }
    return true;
}

// Test-seam helper: walks a media chain from its head through the public
// MediaHandler::next() and counts the SendPacer handlers in it.
std::size_t sendPacerCountInChain(const std::shared_ptr<rtc::Track> &track) {
    if (!track) return 0;
    std::size_t count = 0;
    auto handler = track->getMediaHandler();
    while (handler) {
        if (dynamic_cast<const SendPacer *>(handler.get()) != nullptr) ++count;
        handler = handler->next();
    }
    return count;
}

std::string selectH264ProfileLevelId(int width, int height, int fps, bool packedAlpha) {
    const int safeWidth = std::max(1, width);
    const int safeHeight = std::max(1, height);
    const int safeFps = std::max(1, fps);
    if (!packedAlpha) {
        // Keep ordinary publishing's existing SDP behavior unchanged.
        const int64_t pixels = static_cast<int64_t>(safeWidth) * static_cast<int64_t>(safeHeight);
        if (safeFps > 30 || pixels > (1280LL * 720LL)) return "42e02a";
        if (pixels > (640LL * 480LL)) return "42e01f";
        return "42e01e";
    }
    const int64_t columns = (static_cast<int64_t>(safeWidth) + 15) / 16;
    const int64_t rows = (static_cast<int64_t>(safeHeight) + 15) / 16;
    // H.264 Annex A, Table A-1. Keep Level 4.2 (42e02a) as the floor for packed
    // SBS streams so 720p30 SBS never drops below the legacy ceiling, and only
    // escalate when doubled coded dimensions exceed Level 4.2 (e.g. 3840x1080).
    static constexpr struct {
        int64_t maxFrameMbs;
        int64_t maxMbsPerSecond;
        const char *profileLevelId;
    } levels[] = {
        {8704, 522240, "42e02a"},
        {22080, 589824, "42e032"},
        {36864, 983040, "42e033"},
        {36864, 2073600, "42e034"},
        {139264, 4177920, "42e03c"},
        {139264, 8355840, "42e03d"},
        {139264, 16711680, "42e03e"}
    };
    for (const auto &level : levels) {
        if (columns * rows <= level.maxFrameMbs &&
            columns * rows <= level.maxMbsPerSecond / safeFps &&
            columns * columns <= 8 * level.maxFrameMbs &&
            rows * rows <= 8 * level.maxFrameMbs) {
            return level.profileLevelId;
        }
    }
    return "42e03e";
}

}  // namespace

const char *selectedIcePathName(SelectedIcePath path) {
    switch (path) {
        case SelectedIcePath::Host:
            return "HOST";
        case SelectedIcePath::Stun:
            return "STUN";
        case SelectedIcePath::TurnRelay:
            return "TURN/RELAY";
        case SelectedIcePath::Unknown:
        default:
            return "UNKNOWN";
    }
}

struct WebRtcClient::Impl : std::enable_shared_from_this<WebRtcClient::Impl> {
    struct RemoteCandidate {
        std::string candidate;
        std::string mid;
        int mlineIndex = 0;
        uint64_t generation = 0;
    };

    struct ConcurrencyTestHooks {
        std::function<void(uint64_t)> beforeVideoSend;
        std::function<void(uint64_t)> beforeCallbackAdmission;
        std::function<void(uint64_t)> afterTransportClose;
        std::function<void(uint64_t)> beforeStateCommit;
    };

    struct TransportState {
        const std::string mediaIdentity = newMediaIdentity();
        const std::shared_ptr<MediaClock> mediaClock = std::make_shared<MediaClock>();
        const std::shared_ptr<ReceiverFeedback> receiverFeedback = std::make_shared<ReceiverFeedback>();
        uint64_t generation = 0;
        IceMode mode = IceMode::All;
        PeerConfig::VideoCodec videoCodec = PeerConfig::VideoCodec::H264;
        bool alphaTrackEnabled = false;
        bool dataChannelEnabled = true;
        bool hasVideoSection = false;
        bool hasAudioSection = false;
        bool hasAlphaSection = false;
        int videoWidth = 1920;
        bool packedAlpha = false;
        int videoHeight = 1080;
        int videoFps = 60;

        std::shared_ptr<rtc::PeerConnection> pc;
        std::shared_ptr<rtc::Track> videoTrack;
        std::shared_ptr<rtc::Track> alphaVideoTrack;
        std::shared_ptr<rtc::Track> audioTrack;
        std::shared_ptr<rtc::RtpPacketizer> videoPacketizer;
        std::shared_ptr<rtc::RtpPacketizer> alphaVideoPacketizer;
        std::shared_ptr<rtc::RtpPacketizer> audioPacketizer;
        std::shared_ptr<rtc::RtpPacketizationConfig> videoRtpConfig;
        std::shared_ptr<rtc::RtpPacketizationConfig> alphaVideoRtpConfig;
        std::shared_ptr<rtc::RtpPacketizationConfig> audioRtpConfig;
        std::atomic<int64_t> lastRecoveryKeyframe{0};
        std::shared_ptr<VideoRecovery> videoRecovery;
        // Upstream's always-on smoothing pacer (packetized codecs only). Its own
        // member so the operator's opt-in SendPacer replaces it rather than
        // stacking a second queue behind it.
        std::shared_ptr<VideoPacer> upstreamVideoPacer;
        // One pacer per paced chain, or null when that chain is not paced. Audio
        // has no pacer field on purpose: it is never paced.
        std::shared_ptr<SendPacer> videoPacer;
        std::shared_ptr<SendPacer> alphaPacer;
        bool usePcm = false;
        bool useRed = false;
        bool useMultichannel = false;
        bool audioNegotiated = false;
        std::vector<uint8_t> previousAudioPayload;
        uint32_t previousAudioTimestamp = 0;

        std::mutex descriptionMutex;
        std::string localDescription;

        std::mutex remoteCandidateMutex;
        std::vector<RemoteCandidate> pendingRemoteCandidates;
        bool remoteDescriptionSet = false;

        std::mutex dataChannelMutex;
        std::shared_ptr<rtc::DataChannel> sendChannel;
        std::atomic<bool> dataChannelOpen{false};

        std::mutex videoSendMutex;
        std::mutex alphaVideoSendMutex;
        std::mutex audioSendMutex;
        std::atomic<bool> sentFirstKeyframe{false};
        std::atomic<bool> videoTrackOpen{false};
        std::atomic<bool> alphaVideoTrackOpen{false};
        std::atomic<bool> audioTrackOpen{false};
        uint32_t videoSsrc = 2222222;
        uint32_t alphaVideoSsrc = 4444444;
        uint32_t audioSsrc = 3333333;
        std::atomic<bool> published{false};
        std::atomic<bool> closed{false};
        std::shared_ptr<const ConcurrencyTestHooks> testHooks;
        std::atomic<bool> testHooksEnabled{false};

        ~TransportState() { close(); }

        void close() noexcept {
            if (closed.exchange(true, std::memory_order_acq_rel)) return;
            if (upstreamVideoPacer) upstreamVideoPacer->stop();

            // Release the paced backlog before anything the release touches is
            // torn down. `drain` holds the pacer's mutex across the chain's
            // terminal send and disabling takes that same mutex, so once this
            // returns the queue has been drained and the pacer adds no further
            // delay. Disabled, `outgoing` forwards inline again -- the pre-existing
            // path through the chain -- which is the correct behaviour rather than
            // a leak. Disabling releases rather than discards: teardown strands
            // nothing.
            try {
                if (videoPacer) videoPacer->setEnabled(false);
                if (alphaPacer) alphaPacer->setEnabled(false);
            } catch (...) {
                spdlog::debug("[WebRTC] Pacer disable during transport close raised an exception");
            }

            try {
                if (videoTrack) videoTrack->resetCallbacks();
                if (alphaVideoTrack) alphaVideoTrack->resetCallbacks();
                if (audioTrack) audioTrack->resetCallbacks();
            } catch (...) {
                spdlog::debug("[WebRTC] Retired track callback reset raised an exception");
            }

            std::shared_ptr<rtc::DataChannel> channel;
            {
                std::lock_guard<std::mutex> lock(dataChannelMutex);
                channel = std::move(sendChannel);
                dataChannelOpen.store(false, std::memory_order_release);
            }
            if (channel) {
                try {
                    channel->resetCallbacks();
                    channel->close();
                } catch (...) {
                    spdlog::debug("[WebRTC] Retired data channel close raised an exception");
                }
            }

            auto targetPc = std::move(pc);
            if (targetPc) {
                try {
                    targetPc->resetCallbacks();
                    targetPc->close();
                } catch (...) {
                    spdlog::debug("[WebRTC] Retired PeerConnection close raised an exception");
                }
            }

            if (testHooksEnabled.load(std::memory_order_acquire)) {
                const auto hooks = std::atomic_load_explicit(&testHooks, std::memory_order_acquire);
                if (hooks && hooks->afterTransportClose) {
                    try {
                        hooks->afterTransportClose(generation);
                    } catch (...) {
                        spdlog::debug("[WebRTC] Transport close test hook raised an exception");
                    }
                }
            }
        }
    };

    // This mutex protects only the current bundle pointer. No libdatachannel
    // call is made while it is held. A copied bundle keeps a retiring
    // generation alive until the operation using it has returned.
    mutable std::mutex transportMutex;
    std::shared_ptr<TransportState> transport;
    // Declared after `transport` on purpose: members are destroyed in reverse
    // declaration order, so the pacing thread is joined before the transport
    // bundle whose chain callbacks and DTLS transport a drain can reach.
    std::shared_ptr<PacerScheduler> pacerScheduler_;
    // True when pacerScheduler_ was injected by the owner and is shared with
    // other clients, so this client must not stop it on shutdown.
    bool pacerSchedulerShared = false;
    // The pacing state a transport is built with, so a transport rebuilt by a
    // renegotiation inherits it. Written under operationMutex, read at
    // track-build time.
    std::atomic<bool> sendPacingEnabled_{false};
    std::atomic<int> sendPacingKbps_{0};
    // The queue's latency bound in milliseconds, inherited by every transport the
    // same way the rate is. Zero means the pacer's own default.
    std::atomic<int> sendPacingMaxQueueMs_{
        static_cast<int>(kSendPacingMaxQueueSeconds * 1000.0)};

    std::recursive_mutex operationMutex;
    std::atomic<uint64_t> nextGeneration{0};
    std::atomic<uint64_t> activeGeneration{0};
    // The connection state and the transport generation it describes are
    // published under transportMutex as one snapshot. A retired transport
    // callback must not pass a generation check and then overwrite the state
    // of a replacement transport.
    ConnectionState state = ConnectionState::Disconnected;
    uint64_t stateGeneration = 0;
    bool shutdownRequested = false;

    std::shared_ptr<const ConcurrencyTestHooks> testHooks;
    std::atomic<bool> testHooksEnabled{false};

    // Rebuilt PeerConnections retain the advertised SSRCs and renegotiate the
    // same browser transceivers. Manual VP9 RTP sequence state therefore
    // belongs to the logical sender, not to one transport generation.
    std::mutex vp9VideoSequenceMutex;
    std::mutex vp9AlphaSequenceMutex;
    uint16_t vp9VideoSequenceNumber = 0;
    uint16_t vp9AlphaSequenceNumber = 0;

    std::mutex configMutex;
    rtc::Configuration config;
    IceMode iceMode = IceMode::All;
    PeerConfig::VideoCodec configuredVideoCodec = PeerConfig::VideoCodec::H264;
    bool enableAlphaTrack = false;
    bool reserveAlphaTrack = false;
    bool enableDataChannel = true;
    bool videoSectionNegotiated = false;
    bool audioSectionNegotiated = false;
    bool alphaSectionNegotiated = false;
    int configuredVideoWidth = 1920;
    bool configuredPackedAlpha = false;
    int configuredVideoHeight = 1080;
    int configuredVideoFps = 60;
    int configuredAudioChannels = 2;
    bool configuredPcmAudio = false;
    bool configuredAudioRed = false;
    int configuredVideoBitrateKbps = 0, configuredHistoryMs = 1500, configuredPlayoutMs = 500;

    std::mutex callbackMutex;
    IceCandidateCallback iceCallback;
    StateCallback stateCallback;
    KeyframeRequestCallback keyframeCallback;
    DataMessageCallback dataMessageCallback;
    DataChannelStateCallback dataChannelStateCallback;

    // User callbacks are serialized so a callback may suppress callbacks and
    // shut down its own client without waiting on a second admitted callback.
    // The lifecycle mutex is held only for admission accounting, never while a
    // user callback executes.
    std::recursive_mutex callbackDispatchMutex;
    std::mutex callbackLifecycleMutex;
    std::condition_variable callbackLifecycleCv;
    bool callbacksSuppressed = true;
    size_t callbacksInFlight = 0;

    ~Impl() {
        // Belt and braces over the declaration order of `pacerScheduler_`: join
        // the pacing thread before any member is released.
        stopPacingScheduler();
    }

    // Stops and joins the pacing thread. Only the controlling thread calls this --
    // the paths that hold operationMutex -- because the scheduler's start() and
    // stop() must not run concurrently with each other, and because a tick in
    // flight holds a strong reference to a pacer that remove() would not take
    // away. It waits for the drain already running, never for an interval.
    void stopPacingScheduler() {
        if (pacerScheduler_ && !pacerSchedulerShared) pacerScheduler_->stop();
    }

    // Adopt the owner's shared scheduler, or fall back to a local one when the
    // owner passed none. A shared scheduler is never stopped here; its owner
    // stops it. Called under operationMutex from initialize().
    void setPacerScheduler(std::shared_ptr<PacerScheduler> scheduler) {
        if (scheduler) {
            if (pacerScheduler_ && !pacerSchedulerShared) pacerScheduler_->stop();
            pacerScheduler_ = std::move(scheduler);
            pacerSchedulerShared = true;
            return;
        }
        if (pacerSchedulerShared) {
            // Back to the local fallback on the next paced transport; the
            // shared scheduler belongs to its owner and is left untouched.
            pacerScheduler_.reset();
            pacerSchedulerShared = false;
        }
    }

    // Lazily creates the one pacing thread and registers a pacer with it. Called
    // under operationMutex, so start()/stop() have a single controlling thread.
    // Registration does not own the pacer: the scheduler holds a weak_ptr, and a
    // pacer that dies with its transport simply expires.
    void registerPacer(const std::shared_ptr<SendPacer> &pacer) {
        if (!pacerScheduler_) pacerScheduler_ = std::make_shared<PacerScheduler>();
        pacerScheduler_->add(pacer);
        pacerScheduler_->start();
    }

    // The one place deciding whether a chain may be paced, and the only place a
    // pacer is appended. The codec rule lives in sendPacingSupported (shared with
    // the UI). VP9 is refused there: it has no packetizer, so the chain would hand
    // a pacer whole frames. The codec is an argument so each call site names the
    // codec its chain was built for.
    std::shared_ptr<SendPacer> appendPacerIfEnabled(const std::shared_ptr<rtc::Track> &track,
                                                    PeerConfig::VideoCodec codec) {
        if (!track || !sendPacingSupported(codec)) return {};
        if (!sendPacingEnabled_.load(std::memory_order_acquire)) return {};

        // Appended last, never prepended: the callback handed to `outgoing` is the
        // terminal send, so a pacer elsewhere would strand released packets. RTCP is
        // unaffected; the SR reporter uses the chain's own send, bypassing the queue.
        auto pacer = std::make_shared<SendPacer>(
            static_cast<double>(sendPacingKbps_.load(std::memory_order_acquire)),
            static_cast<double>(sendPacingMaxQueueMs_.load(std::memory_order_acquire)));
        track->chainMediaHandler(pacer);
        registerPacer(pacer);
        return pacer;
    }

    static std::vector<const Impl *> &callbackStack() {
        static thread_local std::vector<const Impl *> stack;
        return stack;
    }

    struct CallbackLease {
        Impl &owner;
        std::unique_lock<std::recursive_mutex> dispatchLock;
        bool admitted = false;

        CallbackLease(Impl &ownerValue, uint64_t generation)
            : owner(ownerValue), dispatchLock(ownerValue.callbackDispatchMutex) {
            std::lock_guard<std::mutex> lock(owner.callbackLifecycleMutex);
            if (owner.callbacksSuppressed || !owner.isCurrentGeneration(generation)) return;
            ++owner.callbacksInFlight;
            callbackStack().push_back(&owner);
            admitted = true;
        }

        ~CallbackLease() {
            if (!admitted) return;
            auto &stack = callbackStack();
            if (!stack.empty() && stack.back() == &owner) {
                stack.pop_back();
            } else {
                const auto it = std::find(stack.begin(), stack.end(), &owner);
                if (it != stack.end()) stack.erase(it);
            }
            {
                std::lock_guard<std::mutex> lock(owner.callbackLifecycleMutex);
                --owner.callbacksInFlight;
            }
            owner.callbackLifecycleCv.notify_all();
        }

        explicit operator bool() const { return admitted; }
    };

    static rtc::Configuration makeRtcConfiguration(const std::vector<IceServerConfig> &iceServers,
                                                     IceMode mode) {
        rtc::Configuration rtcConfig;
        for (const auto &ice : iceServers) {
            rtc::IceServer server(ice.url);
            if (!ice.username.empty()) server.username = ice.username;
            if (!ice.credential.empty()) server.password = ice.credential;
            rtcConfig.iceServers.emplace_back(std::move(server));
        }
        if (mode == IceMode::Relay) rtcConfig.iceTransportPolicy = rtc::TransportPolicy::Relay;
        rtcConfig.disableAutoNegotiation = true;
        rtcConfig.forceMediaTransport = true;
        return rtcConfig;
    }

    std::shared_ptr<TransportState> transportSnapshot() const {
        std::lock_guard<std::mutex> lock(transportMutex);
        return transport;
    }

    bool isCurrentGeneration(uint64_t generation) const {
        return generation != 0 && activeGeneration.load(std::memory_order_acquire) == generation;
    }

    bool isCurrentTransport(const std::shared_ptr<TransportState> &candidate) const {
        if (!candidate) return false;
        std::lock_guard<std::mutex> lock(transportMutex);
        return transport == candidate &&
            activeGeneration.load(std::memory_order_relaxed) == candidate->generation;
    }

    std::shared_ptr<TransportState> swapTransport(
        std::shared_ptr<TransportState> replacement,
        ConnectionState replacementState) {
        std::shared_ptr<TransportState> retired;
        {
            std::lock_guard<std::mutex> lock(transportMutex);
            if (replacement) replacement->published.store(true, std::memory_order_release);
            retired = std::exchange(transport, std::move(replacement));
            const uint64_t generation = transport ? transport->generation : 0;
            activeGeneration.store(generation, std::memory_order_release);
            state = replacementState;
            stateGeneration = generation;
        }
        return retired;
    }

    bool publishConnectionState(
        const std::shared_ptr<TransportState> &candidate,
        ConnectionState replacementState) {
        if (!candidate) {
            return false;
        }
        std::lock_guard<std::mutex> lock(transportMutex);
        if (transport != candidate ||
            activeGeneration.load(std::memory_order_relaxed) !=
                candidate->generation) {
            return false;
        }
        state = replacementState;
        stateGeneration = candidate->generation;
        return true;
    }

    bool publishConnectionState(
        uint64_t generation,
        ConnectionState replacementState) {
        if (generation == 0) {
            return false;
        }
        std::lock_guard<std::mutex> lock(transportMutex);
        if (!transport || transport->generation != generation ||
            activeGeneration.load(std::memory_order_relaxed) != generation) {
            return false;
        }
        state = replacementState;
        stateGeneration = generation;
        return true;
    }

    ConnectionState connectionStateSnapshot() const {
        std::lock_guard<std::mutex> lock(transportMutex);
        const uint64_t generation =
            activeGeneration.load(std::memory_order_relaxed);
        if (stateGeneration != generation) {
            return transport
                ? ConnectionState::Disconnected
                : ConnectionState::Closed;
        }
        return state;
    }

    void suppressCallbacksAndWait() {
        size_t localDepth = 0;
        for (const Impl *entry : callbackStack()) {
            if (entry == this) ++localDepth;
        }
        std::unique_lock<std::mutex> lock(callbackLifecycleMutex);
        callbacksSuppressed = true;
        callbackLifecycleCv.wait(lock, [&]() { return callbacksInFlight <= localDepth; });
    }

    void resumeCallbacks() {
        std::lock_guard<std::mutex> lock(callbackLifecycleMutex);
        callbacksSuppressed = false;
    }

    template <typename Callback, typename... Args>
    void invokeCallback(uint64_t generation, Callback Impl::*member, Args &&...args) {
        Callback callback;
        {
            std::lock_guard<std::mutex> lock(callbackMutex);
            callback = this->*member;
        }
        if (!callback) return;

        if (testHooksEnabled.load(std::memory_order_acquire)) {
            const auto hooks = std::atomic_load_explicit(&testHooks, std::memory_order_acquire);
            if (hooks && hooks->beforeCallbackAdmission) {
                try {
                    hooks->beforeCallbackAdmission(generation);
                } catch (...) {
                    spdlog::debug("[WebRTC] Callback admission test hook raised an exception");
                }
            }
        }

        CallbackLease lease(*this, generation);
        if (!lease) return;
        callback(std::forward<Args>(args)...);
    }

    static void storeTestHooks(std::shared_ptr<const ConcurrencyTestHooks> &destination,
                               std::atomic<bool> &enabled,
                               const std::shared_ptr<const ConcurrencyTestHooks> &hooks) {
        if (hooks) {
            std::atomic_store_explicit(&destination, hooks, std::memory_order_release);
            enabled.store(true, std::memory_order_release);
            return;
        }
        enabled.store(false, std::memory_order_release);
        std::atomic_store_explicit(
            &destination, std::shared_ptr<const ConcurrencyTestHooks>{}, std::memory_order_release);
    }

    void setConcurrencyTestHooks(std::shared_ptr<const ConcurrencyTestHooks> hooks) {
        storeTestHooks(testHooks, testHooksEnabled, hooks);
        auto target = transportSnapshot();
        if (target) storeTestHooks(target->testHooks, target->testHooksEnabled, hooks);
    }

    void invokeBeforeStateCommitTestHook(uint64_t generation) const {
        if (!testHooksEnabled.load(std::memory_order_acquire)) {
            return;
        }
        const auto hooks = std::atomic_load_explicit(
            &testHooks,
            std::memory_order_acquire);
        if (!hooks || !hooks->beforeStateCommit) {
            return;
        }
        try {
            hooks->beforeStateCommit(generation);
        } catch (...) {
            spdlog::debug("[WebRTC] State commit test hook raised an exception");
        }
    }

    bool tryAddRemoteCandidate(const std::shared_ptr<TransportState> &target,
                               const RemoteCandidate &remote) {
        if (!target || !target->pc || remote.candidate.empty() ||
            remote.generation != target->generation || !isCurrentTransport(target)) {
            return false;
        }
        (void)remote.mlineIndex;
        target->pc->addRemoteCandidate(rtc::Candidate(remote.candidate, remote.mid));
        return true;
    }

    bool queueRemoteCandidate(const std::shared_ptr<TransportState> &target,
                              RemoteCandidate remote) {
        if (!target || remote.candidate.empty() || remote.generation != target->generation ||
            !isCurrentTransport(target)) {
            return false;
        }
        constexpr size_t kMaxPendingRemoteCandidates = 100;
        std::lock_guard<std::mutex> lock(target->remoteCandidateMutex);
        if (target->pendingRemoteCandidates.size() >= kMaxPendingRemoteCandidates) {
            target->pendingRemoteCandidates.erase(target->pendingRemoteCandidates.begin());
            spdlog::warn("[WebRTC] Pending remote ICE candidate queue full; dropping oldest candidate");
        }
        target->pendingRemoteCandidates.push_back(std::move(remote));
        spdlog::info("[WebRTC] Queued remote ICE candidate until remote description is set (pending={})",
                     target->pendingRemoteCandidates.size());
        return true;
    }

    void drainPendingRemoteCandidates(const std::shared_ptr<TransportState> &target) {
        std::vector<RemoteCandidate> pending;
        {
            std::lock_guard<std::mutex> lock(target->remoteCandidateMutex);
            pending.swap(target->pendingRemoteCandidates);
        }
        if (pending.empty()) return;

        size_t added = 0;
        for (const auto &remote : pending) {
            try {
                if (tryAddRemoteCandidate(target, remote)) ++added;
            } catch (const std::exception &e) {
                spdlog::warn("[WebRTC] Failed to add queued remote ICE candidate: {}", e.what());
            } catch (...) {
                spdlog::warn("[WebRTC] Failed to add queued remote ICE candidate");
            }
        }
        spdlog::info("[WebRTC] Drained queued remote ICE candidates: added={} dropped={}",
                     added,
                     pending.size() - added);
    }

    void bindDataChannel(const std::shared_ptr<TransportState> &target,
                         const std::shared_ptr<rtc::DataChannel> &channel,
                         const char *origin) {
        if (!target || !channel) return;
        {
            std::lock_guard<std::mutex> lock(target->dataChannelMutex);
            target->sendChannel = channel;
            target->dataChannelOpen.store(false, std::memory_order_release);
        }

        spdlog::info("[WebRTC] DataChannel '{}' attached (origin={})", channel->label(), origin);
        std::weak_ptr<Impl> weakSelf = weak_from_this();
        std::weak_ptr<TransportState> weakTarget = target;
        std::weak_ptr<rtc::DataChannel> weakChannel = channel;
        const uint64_t generation = target->generation;

        channel->onOpen([weakSelf, weakTarget, weakChannel, generation]() {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            auto opened = weakChannel.lock();
            if (!self || !state || !opened || !self->isCurrentTransport(state)) return;
            {
                std::lock_guard<std::mutex> lock(state->dataChannelMutex);
                if (state->sendChannel != opened || !self->isCurrentTransport(state)) return;
                state->dataChannelOpen.store(true, std::memory_order_release);
            }
            spdlog::info("[WebRTC] DataChannel open: {}", opened->label());
            self->invokeCallback(generation, &Impl::dataChannelStateCallback, true, generation);
        });

        channel->onClosed([weakSelf, weakTarget, weakChannel, generation]() {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            auto closed = weakChannel.lock();
            if (!self || !state || !self->isCurrentTransport(state)) return;
            bool closedCurrentChannel = false;
            {
                std::lock_guard<std::mutex> lock(state->dataChannelMutex);
                if (closed && state->sendChannel == closed) {
                    state->dataChannelOpen.store(false, std::memory_order_release);
                    closedCurrentChannel = true;
                }
            }
            if (closed) spdlog::info("[WebRTC] DataChannel closed: {}", closed->label());
            if (closedCurrentChannel) {
                self->invokeCallback(generation, &Impl::dataChannelStateCallback, false, generation);
            }
        });

        channel->onError([weakSelf, weakTarget](const std::string &error) {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            if (self && state && self->isCurrentTransport(state)) {
                spdlog::warn("[WebRTC] DataChannel error: {}", error);
            }
        });

        channel->onMessage([weakSelf, weakTarget, weakChannel, generation](rtc::message_variant data) {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            auto inbound = weakChannel.lock();
            if (!self || !state || !inbound || !self->isCurrentTransport(state)) return;
            {
                std::lock_guard<std::mutex> lock(state->dataChannelMutex);
                if (state->sendChannel != inbound || !self->isCurrentTransport(state)) return;
            }
            if (std::holds_alternative<std::string>(data)) {
                self->invokeCallback(generation,
                                     &Impl::dataMessageCallback,
                                     std::get<std::string>(data),
                                     generation);
                return;
            }
            const auto &binary = std::get<rtc::binary>(data);
            if (binary.empty()) return;
            std::string payload;
            payload.reserve(binary.size());
            for (rtc::byte byte : binary) {
                payload.push_back(static_cast<char>(std::to_integer<unsigned char>(byte)));
            }
            self->invokeCallback(generation, &Impl::dataMessageCallback, payload, generation);
        });

        if (channel->isOpen()) target->dataChannelOpen.store(true, std::memory_order_release);
    }

    bool ensureVideoTrack(const std::shared_ptr<TransportState> &target) {
        if (!target || !target->pc || !isCurrentOrUnpublished(target)) return false;
        PeerConfig::VideoCodec codec;
        {
            std::lock_guard<std::mutex> lock(target->videoSendMutex);
            if (target->videoTrack) return true;
            codec = target->videoCodec;
        }

        rtc::Description::Video video("video", rtc::Description::Direction::SendOnly);
        switch (codec) {
            case PeerConfig::VideoCodec::H265:
                video.addH265Codec(kVideoPayloadType);
                break;
            case PeerConfig::VideoCodec::AV1:
                video.addAV1Codec(kVideoPayloadType);
                break;
            case PeerConfig::VideoCodec::VP9:
                video.addVP9Codec(kVideoPayloadType);
                break;
            case PeerConfig::VideoCodec::H264:
            default: {
                const std::string levelId = selectH264ProfileLevelId(
                    target->videoWidth, target->videoHeight, target->videoFps, target->packedAlpha);
                video.addH264Codec(kVideoPayloadType,
                    "profile-level-id=" + levelId + ";packetization-mode=1;level-asymmetry-allowed=1");
                break;
            }
        }
        video.addSSRC(target->videoSsrc, target->mediaIdentity, target->mediaIdentity, "video");
        if (configuredVideoBitrateKbps > 0) {
            if (configuredPlayoutMs > 0) video.addAttribute("extmap:4 http://www.webrtc.org/experiments/rtp-hdrext/playout-delay");
            video.addRtxCodec(98, kVideoPayloadType, kVideoClockRate);
            video.addSSRC(5555555, target->mediaIdentity, target->mediaIdentity, "video");
            video.addAttribute("ssrc-group:FID " + std::to_string(target->videoSsrc) + " 5555555");
        }
        auto track = target->pc->addTrack(video);
        if (!track) return false;

        std::weak_ptr<Impl> weakSelf = weak_from_this();
        std::weak_ptr<TransportState> weakTarget = target;
        const uint64_t generation = target->generation;
        track->onOpen([weakSelf, weakTarget]() {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            if (!self || !state || !self->isCurrentTransport(state)) return;
            state->videoTrackOpen.store(true, std::memory_order_release);
        });
        track->onClosed([weakSelf, weakTarget]() {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            if (!self || !state || !self->isCurrentTransport(state)) return;
            state->videoTrackOpen.store(false, std::memory_order_release);
        });

        auto rtpConfig = std::make_shared<rtc::RtpPacketizationConfig>(
            target->videoSsrc, target->mediaIdentity, kVideoPayloadType, kVideoClockRate);
        std::shared_ptr<rtc::RtpPacketizer> packetizer;
        switch (codec) {
            case PeerConfig::VideoCodec::H265:
                packetizer = std::make_shared<rtc::H265RtpPacketizer>(
                    rtc::NalUnit::Separator::StartSequence, rtpConfig, defaults::RtpVideoFragmentBytes);
                break;
            case PeerConfig::VideoCodec::AV1:
                packetizer = std::make_shared<rtc::AV1RtpPacketizer>(
                    rtc::AV1RtpPacketizer::Packetization::TemporalUnit, rtpConfig, defaults::RtpVideoFragmentBytes);
                break;
            case PeerConfig::VideoCodec::VP9:
                break;
            case PeerConfig::VideoCodec::H264:
            default:
                packetizer = std::make_shared<rtc::H264RtpPacketizer>(
                    rtc::NalUnit::Separator::StartSequence, rtpConfig, defaults::RtpVideoFragmentBytes);
                break;
        }
        if (packetizer) {
            auto reporter = std::make_shared<CaptureSrReporter>(rtpConfig, target->mediaClock, target->receiverFeedback, true);
            auto nack = std::make_shared<VideoNackResponder>(target->receiverFeedback);
            auto pli = std::make_shared<rtc::PliHandler>([weakSelf, weakTarget, generation]() {
                auto self = weakSelf.lock();
                auto state = weakTarget.lock();
                if (!self || !state || !self->isCurrentTransport(state)) return;
                if (state->videoRecovery) {
                    if (!state->videoRecovery->usesPli()) return;
                    const auto now = mediaTime100ns();
                    auto previous = state->lastRecoveryKeyframe.load();
                    if (now-previous < 2500000 || !state->lastRecoveryKeyframe.compare_exchange_strong(previous, now)) return;
                }
                self->invokeCallback(generation, &Impl::keyframeCallback, generation);
            });
            packetizer->addToChain(reporter);
            if (configuredVideoBitrateKbps > 0) {
                target->videoRecovery = std::make_shared<VideoRecovery>(target->videoSsrc, 5555555, configuredHistoryMs, configuredVideoBitrateKbps, target->mediaClock, target->mediaIdentity);
                packetizer->addToChain(target->videoRecovery);
            } else packetizer->addToChain(nack);
            packetizer->addToChain(pli);
            // Upstream's smoothing is the default. When the operator has enabled
            // our send pacer, appendPacerIfEnabled owns the chain tail instead --
            // two queues in one chain would only add latency.
            const bool ourPacerWillOwn =
                sendPacingSupported(codec) && sendPacingEnabled_.load(std::memory_order_acquire);
            // Diagnostic: GAME_CAPTURE_DISABLE_VIDEO_PACER=1 keeps upstream's smoothing
            // pacer out of the chain so its share of the latency can be measured in
            // isolation. The operator's opt-in SendPacer is unaffected, and this is read
            // once because an environment variable cannot change while the app runs.
            static const bool pacerDisabledByEnv = []() {
                const char *value = std::getenv("GAME_CAPTURE_DISABLE_VIDEO_PACER");
                return value != nullptr && *value != '\0' && std::string(value) != "0";
            }();
            if (pacerDisabledByEnv) {
                spdlog::info("[WebRTC] Video pacer disabled by GAME_CAPTURE_DISABLE_VIDEO_PACER");
            }
            if (configuredVideoBitrateKbps > 0 && !ourPacerWillOwn && !pacerDisabledByEnv) {
                target->upstreamVideoPacer = std::make_shared<VideoPacer>(configuredVideoBitrateKbps);
                packetizer->addToChain(target->upstreamVideoPacer);
            }
            track->setMediaHandler(packetizer);
        } else if (codec == PeerConfig::VideoCodec::VP9) {
            // Manual VP9 already supplies complete RTP packets. Cache those
            // packets directly so receiver NACKs can recover a missing fragment
            // without discarding the entire independently decodable frame.
            auto reporter = std::make_shared<CaptureSrReporter>(rtpConfig, target->mediaClock, target->receiverFeedback, true);
            reporter->addToChain(std::make_shared<VideoNackResponder>(target->receiverFeedback));
            reporter->addToChain(std::make_shared<rtc::PliHandler>([weakSelf, weakTarget, generation]() {
                auto self = weakSelf.lock();
                auto state = weakTarget.lock();
                if (self && state && self->isCurrentTransport(state))
                    self->invokeCallback(generation, &Impl::keyframeCallback, generation);
            }));
            track->setMediaHandler(reporter);
        }
        // After the chain is complete, and only for a codec that has a
        // packetizer. See appendPacerIfEnabled for why the position matters.
        auto pacer = appendPacerIfEnabled(track, codec);
        const bool open = track->isOpen();
        {
            std::lock_guard<std::mutex> lock(target->videoSendMutex);
            target->videoTrack = std::move(track);
            target->videoRtpConfig = std::move(rtpConfig);
            target->videoPacketizer = std::move(packetizer);
            target->videoPacer = std::move(pacer);
        }
        target->hasVideoSection = true;
        target->videoTrackOpen.store(open, std::memory_order_release);
        return true;
    }

    bool ensureAlphaVideoTrack(const std::shared_ptr<TransportState> &target, bool active = true) {
        if (!target || !target->pc || !isCurrentOrUnpublished(target)) return false;
        {
            std::lock_guard<std::mutex> lock(target->alphaVideoSendMutex);
            if (!target->alphaTrackEnabled) return false;
            if (target->alphaVideoTrack) return true;
        }

        rtc::Description::Video alpha("video-alpha", active
            ? rtc::Description::Direction::SendOnly : rtc::Description::Direction::Inactive);
        alpha.addVP9Codec(kAlphaVideoPayloadType);
        alpha.addSSRC(target->alphaVideoSsrc, target->mediaIdentity, target->mediaIdentity, "video-alpha");
        auto track = target->pc->addTrack(alpha);
        if (!track) return false;

        std::weak_ptr<Impl> weakSelf = weak_from_this();
        std::weak_ptr<TransportState> weakTarget = target;
        track->onOpen([weakSelf, weakTarget]() {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            if (!self || !state || !self->isCurrentTransport(state)) return;
            state->alphaVideoTrackOpen.store(true, std::memory_order_release);
        });
        track->onClosed([weakSelf, weakTarget]() {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            if (!self || !state || !self->isCurrentTransport(state)) return;
            state->alphaVideoTrackOpen.store(false, std::memory_order_release);
        });
        auto rtpConfig = std::make_shared<rtc::RtpPacketizationConfig>(
            target->alphaVideoSsrc, target->mediaIdentity, kAlphaVideoPayloadType, kVideoClockRate);
        auto reporter = std::make_shared<CaptureSrReporter>(rtpConfig, target->mediaClock, target->receiverFeedback);
        reporter->addToChain(std::make_shared<VideoNackResponder>(target->receiverFeedback));
        track->setMediaHandler(reporter);
        // Alpha is built as a VP9 chain above -- the description advertises VP9
        // and sendAlphaVideo hand-builds its RTP -- so the codec gate declines to
        // pace it and alphaPacer stays null. The codec is passed in rather than
        // assumed so that a future packetized alpha codec is paced from here
        // without a second place to change.
        auto pacer = appendPacerIfEnabled(track, PeerConfig::VideoCodec::VP9);
        const bool open = track->isOpen();
        {
            std::lock_guard<std::mutex> lock(target->alphaVideoSendMutex);
            target->alphaVideoTrack = std::move(track);
            target->alphaVideoRtpConfig = std::move(rtpConfig);
            target->alphaVideoPacketizer.reset();
            target->alphaPacer = std::move(pacer);
        }
        target->hasAlphaSection = true;
        target->alphaVideoTrackOpen.store(open, std::memory_order_release);
        return true;
    }

    bool ensureAudioTrack(const std::shared_ptr<TransportState> &target) {
        if (!target || !target->pc || !isCurrentOrUnpublished(target)) return false;
        {
            std::lock_guard<std::mutex> lock(target->audioSendMutex);
            if (target->audioTrack) return true;
        }

        rtc::Description::Audio audio("audio", rtc::Description::Direction::SendOnly);
        if (configuredAudioChannels == 6) {
            audio.addAudioCodec(kMultichannelPayloadType, "multiopus/48000/6",
                "minptime=10;num_streams=4;coupled_streams=2;channel_mapping=0,4,1,2,3,5");
        }
        if (configuredPcmAudio) {
            audio.addAudioCodec(kPcmPayloadType, configuredAudioChannels == 1 ? "L16/48000/1" : "L16/32000/2");
        } else if (configuredAudioRed) {
            audio.addAudioCodec(kRedPayloadType, "red/48000/2", "111/111");
        }
        // This is a send-only track. maxaveragebitrate/stereo describe receive
        // preferences, not our encoder settings. Keep opus/48000/2 even for mono
        // per RFC 7587; sprop-stereo describes the audio we intend to send.
        audio.addOpusCodec(kAudioPayloadType,
                           std::string("minptime=10;sprop-stereo=") +
                               (configuredAudioChannels == 1 ? "0" : "1"));
        audio.addSSRC(target->audioSsrc, target->mediaIdentity, target->mediaIdentity, "audio");
        auto track = target->pc->addTrack(audio);
        if (!track) return false;

        std::weak_ptr<Impl> weakSelf = weak_from_this();
        std::weak_ptr<TransportState> weakTarget = target;
        track->onOpen([weakSelf, weakTarget]() {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            if (!self || !state || !self->isCurrentTransport(state)) return;
            state->audioTrackOpen.store(true, std::memory_order_release);
        });
        track->onClosed([weakSelf, weakTarget]() {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            if (!self || !state || !self->isCurrentTransport(state)) return;
            state->audioTrackOpen.store(false, std::memory_order_release);
        });
        auto rtpConfig = std::make_shared<rtc::RtpPacketizationConfig>(
            target->audioSsrc, target->mediaIdentity, kAudioPayloadType, kAudioClockRate);
        auto packetizer = std::make_shared<rtc::OpusRtpPacketizer>(rtpConfig);
        packetizer->addToChain(std::make_shared<CaptureSrReporter>(rtpConfig, target->mediaClock, target->receiverFeedback));
        packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>());
        track->setMediaHandler(packetizer);
        const bool open = track->isOpen();
        {
            std::lock_guard<std::mutex> lock(target->audioSendMutex);
            target->audioTrack = std::move(track);
            target->audioRtpConfig = std::move(rtpConfig);
            target->audioPacketizer = std::move(packetizer);
        }
        target->hasAudioSection = true;
        target->audioTrackOpen.store(open, std::memory_order_release);
        return true;
    }

    bool setupBootstrapTransport(const std::shared_ptr<TransportState> &target) {
        if (!target || !target->pc || !isCurrentOrUnpublished(target)) return false;
        auto channel = target->pc->createDataChannel("sendChannel");
        if (!channel) return false;
        bindDataChannel(target, channel, "local");
        return true;
    }

    bool isCurrentOrUnpublished(const std::shared_ptr<TransportState> &candidate) const {
        if (!candidate) return false;
        return !candidate->published.load(std::memory_order_acquire) || isCurrentTransport(candidate);
    }

    static std::pair<ConnectionState, const char *> mapConnectionState(
        rtc::PeerConnection::State value) {
        switch (value) {
            case rtc::PeerConnection::State::Connecting:
                return {ConnectionState::Connecting, "connecting"};
            case rtc::PeerConnection::State::Connected:
                return {ConnectionState::Connected, "connected"};
            case rtc::PeerConnection::State::Failed:
                return {ConnectionState::Failed, "failed"};
            case rtc::PeerConnection::State::Closed:
                return {ConnectionState::Closed, "closed"};
            case rtc::PeerConnection::State::New:
            case rtc::PeerConnection::State::Disconnected:
            default:
                return {ConnectionState::Disconnected, "disconnected"};
        }
    }

    void bindPeerCallbacks(const std::shared_ptr<TransportState> &target) {
        std::weak_ptr<Impl> weakSelf = weak_from_this();
        std::weak_ptr<TransportState> weakTarget = target;
        const uint64_t generation = target->generation;
        const IceMode mode = target->mode;

        target->pc->onStateChange([weakSelf, weakTarget, generation](rtc::PeerConnection::State rawState) {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            if (!self || !state || !self->isCurrentTransport(state)) return;
            const auto [mapped, name] = mapConnectionState(rawState);
            spdlog::info("[WebRTC] PeerConnection state: {}", name);
            self->invokeBeforeStateCommitTestHook(generation);
            if (!self->publishConnectionState(state, mapped)) return;
            self->invokeCallback(generation, &Impl::stateCallback, mapped, generation);
        });

        target->pc->onLocalCandidate([weakSelf, weakTarget, generation, mode](rtc::Candidate candidate) {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            if (!self || !state || !self->isCurrentTransport(state)) return;

            if (!candidateAllowedForMode(candidate.candidate(), mode)) return;
            self->invokeCallback(generation,
                                 &Impl::iceCallback,
                                 candidate.candidate(),
                                 candidate.mid(),
                                 0,
                                 generation);
        });

        target->pc->onLocalDescription([weakSelf, weakTarget](rtc::Description description) {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            if (!self || !state || !self->isCurrentTransport(state)) return;
            std::lock_guard<std::mutex> lock(state->descriptionMutex);
            if (!self->isCurrentTransport(state)) return;
            state->localDescription = std::string(description);
        });

        target->pc->onDataChannel([weakSelf, weakTarget](std::shared_ptr<rtc::DataChannel> channel) {
            auto self = weakSelf.lock();
            auto state = weakTarget.lock();
            if (!self || !state || !channel || !self->isCurrentTransport(state)) return;
            self->bindDataChannel(state, channel, "remote");
        });
    }

    std::shared_ptr<TransportState> buildTransport(const rtc::Configuration &rtcConfig,
                                                   IceMode mode,
                                                   bool initialVideo,
                                                   bool initialAudio,
                                                   bool initialAlpha) {
        auto target = std::make_shared<TransportState>();
        const auto hooks = std::atomic_load_explicit(&testHooks, std::memory_order_acquire);
        storeTestHooks(target->testHooks, target->testHooksEnabled, hooks);
        target->generation = nextGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
        target->mode = mode;
        target->videoCodec = configuredVideoCodec;
        target->dataChannelEnabled = enableDataChannel;
        target->videoWidth = configuredVideoWidth;
        target->packedAlpha = configuredPackedAlpha;
        target->videoHeight = configuredVideoHeight;
        target->videoFps = configuredVideoFps;

        const bool buildVideo = initialVideo || videoSectionNegotiated;
        const bool buildAudio = initialAudio || audioSectionNegotiated;
        const bool buildAlpha = initialAlpha || reserveAlphaTrack || alphaSectionNegotiated;
        target->alphaTrackEnabled = enableAlphaTrack || buildAlpha;

        try {
            target->pc = std::make_shared<rtc::PeerConnection>(rtcConfig);
            bindPeerCallbacks(target);
            // libdatachannel emits tracks in insertion order and application
            // last. This order is therefore an invariant across generations.
            if (buildVideo && !ensureVideoTrack(target)) return {};
            if (buildAudio && !ensureAudioTrack(target)) return {};
            if (buildVideo && buildAlpha && !ensureAlphaVideoTrack(target, initialAlpha)) return {};
            if (target->dataChannelEnabled && !setupBootstrapTransport(target)) return {};
            return target;
        } catch (const std::exception &e) {
            spdlog::warn("[WebRTC] Failed to build transport generation {}: {}",
                         target->generation,
                         e.what());
        } catch (...) {
            spdlog::warn("[WebRTC] Failed to build transport generation {}", target->generation);
        }
        return {};
    }
};

WebRtcClient::WebRtcClient() : impl_(std::make_shared<Impl>()) {}
WebRtcClient::~WebRtcClient() { shutdown(); }

bool WebRtcClient::initialize(const PeerConfig &config,
                              std::shared_ptr<PacerScheduler> pacerScheduler) {
    // Relay mode cannot work without at least one TURN server. Authoritative
    // Auto/Relay registry validation happens before the client is created.
    if (config.iceMode == IceMode::Relay && !config.allowRelayDiscovery) {
        const bool hasTurnServer = std::any_of(
            config.iceServers.begin(),
            config.iceServers.end(),
            [](const IceServerConfig &server) {
                return server.url.rfind("turn:", 0) == 0 ||
                    server.url.rfind("turns:", 0) == 0;
            });
        if (!hasTurnServer) {
            spdlog::warn(
                "[WebRTC] Rejected ICE configuration mode=relay reason=no-turn-servers");
            return false;
        }
    }

    rtc::Configuration rtcConfig;
    try {
        rtcConfig = Impl::makeRtcConfiguration(config.iceServers, config.iceMode);
    } catch (const std::exception &error) {
        spdlog::warn("[WebRTC] Rejected ICE configuration mode={} reason=rtc-config-error detail={}",
                     iceModeName(config.iceMode),
                     error.what());
        return false;
    } catch (...) {
        spdlog::warn("[WebRTC] Rejected ICE configuration mode={} reason=rtc-config-error",
                     iceModeName(config.iceMode));
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->configMutex);
        impl_->iceMode = config.iceMode;
        impl_->config = rtcConfig;
    }

    impl_->suppressCallbacksAndWait();
    std::shared_ptr<Impl::TransportState> replacement;
    std::shared_ptr<Impl::TransportState> retired;
    {
        std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
        impl_->shutdownRequested = false;
        // initialize() is authoritative for the pacing configuration; the atomics
        // also carry the current state to every transport built later.
        impl_->sendPacingEnabled_.store(config.enableSendPacing, std::memory_order_release);
        impl_->sendPacingKbps_.store(config.sendPacingKbps, std::memory_order_release);
        // Defaulted here, at the read, so this atomic is never left holding the
        // non-positive value a caller may pass to mean "no preference". It would
        // otherwise be handed to the pacers as the bound and floored by
        // SendPacer's own default, leaving the stored value and the live bound
        // disagreeing for the life of the transport.
        impl_->sendPacingMaxQueueMs_.store(
            config.sendPacingMaxQueueMs > 0
                ? config.sendPacingMaxQueueMs
                : static_cast<int>(kSendPacingMaxQueueSeconds * 1000.0),
            std::memory_order_release);
        impl_->setPacerScheduler(std::move(pacerScheduler));
        impl_->configuredVideoCodec = config.videoCodec;
        impl_->enableAlphaTrack = config.enableAlphaTrack;
        impl_->reserveAlphaTrack = config.reserveAlphaTrack;
        impl_->enableDataChannel = config.enableDataChannel;
        impl_->videoSectionNegotiated = false;
        impl_->audioSectionNegotiated = false;
        impl_->alphaSectionNegotiated = false;
        impl_->configuredVideoWidth = std::max(1, config.videoWidth);
        impl_->configuredPackedAlpha = config.packedAlpha;
        impl_->configuredVideoHeight = std::max(1, config.videoHeight);
        impl_->configuredVideoFps = std::max(1, config.videoFps);
        impl_->configuredAudioChannels = config.audioChannels == 6 ? 6 : config.audioChannels == 1 ? 1 : 2;
        impl_->configuredPcmAudio = config.pcmAudio && config.audioChannels != 6;
        impl_->configuredAudioRed = config.audioRed && !config.pcmAudio && config.audioChannels != 6;
        impl_->configuredVideoBitrateKbps = std::clamp(config.videoBitrateKbps, 0, 100000);
        impl_->configuredHistoryMs = std::clamp(config.recoveryHistoryMs, 250, 3000);
        // Playout delay is what this sender asks the RECEIVER to buffer before it
        // displays a frame, so it lands directly on the glass as latency. Upstream
        // v0.2.65 advertises 500 ms (see PeerConfig::playoutDelayMs) and nothing in
        // the app overrides it. GAME_CAPTURE_PLAYOUT_DELAY_MS exists so that figure
        // can be A/B measured without a rebuild; 0 stops advertising the extension.
        int playoutDelayMs = config.playoutDelayMs;
        if (const char *playoutEnv = std::getenv("GAME_CAPTURE_PLAYOUT_DELAY_MS")) {
            try {
                playoutDelayMs = std::stoi(playoutEnv);
            } catch (...) {
                spdlog::warn("[WebRTC] Ignoring GAME_CAPTURE_PLAYOUT_DELAY_MS='{}' (not an integer)",
                             playoutEnv);
            }
        }
        impl_->configuredPlayoutMs = std::clamp(playoutDelayMs, 0, 1000);
        spdlog::info("[WebRTC] Playout delay requested of the receiver: {} ms ({}extension advertised)",
                     impl_->configuredPlayoutMs,
                     impl_->configuredPlayoutMs > 0 ? "" : "no ");
        replacement = impl_->buildTransport(
            rtcConfig, config.iceMode, config.initialVideo, config.initialAudio, config.initialAlpha);
        if (replacement) {
            impl_->videoSectionNegotiated = replacement->hasVideoSection;
            impl_->audioSectionNegotiated = replacement->hasAudioSection;
            impl_->alphaSectionNegotiated = replacement->hasAlphaSection;
        }
        retired = impl_->swapTransport(
            replacement,
            ConnectionState::Disconnected);
    }
    retired.reset();
    if (replacement) {
        impl_->resumeCallbacks();
    }
    return static_cast<bool>(replacement);
}

void WebRtcClient::shutdown() {
    impl_->suppressCallbacksAndWait();
    std::shared_ptr<Impl::TransportState> retired;
    {
        std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
        impl_->shutdownRequested = true;
        // Stop and join the pacing thread before the transport its drains run
        // through is released. The tick's snapshot holds a strong reference to a
        // pacer, so dropping the transport pointer would not by itself stop a
        // drain already in flight.
        impl_->stopPacingScheduler();
        retired = impl_->swapTransport({}, ConnectionState::Closed);
    }
    // A send or callback that already captured this generation keeps it alive;
    // the final holder closes it after returning from libdatachannel.
    retired.reset();
}

bool WebRtcClient::resetPeerConnection(bool initialVideo, bool initialAudio, bool initialAlpha) {
    // User callbacks may call reset recursively. A reset from another thread
    // waits for an already-admitted callback to finish, while a callback still
    // parked before admission observes the replacement generation and drops.
    // This removes the need for app callbacks to hold the peer operation mutex.
    std::lock_guard<std::recursive_mutex> callbackDispatchLock(
        impl_->callbackDispatchMutex);
    rtc::Configuration rtcConfig;
    IceMode mode = IceMode::All;
    {
        std::lock_guard<std::mutex> lock(impl_->configMutex);
        rtcConfig = impl_->config;
        mode = impl_->iceMode;
    }

    std::shared_ptr<Impl::TransportState> replacement;
    std::shared_ptr<Impl::TransportState> retired;
    {
        std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
        if (impl_->shutdownRequested) return false;
        replacement = impl_->buildTransport(rtcConfig, mode, initialVideo, initialAudio, initialAlpha);
        if (replacement) {
            impl_->videoSectionNegotiated =
                impl_->videoSectionNegotiated || replacement->hasVideoSection;
            impl_->audioSectionNegotiated =
                impl_->audioSectionNegotiated || replacement->hasAudioSection;
            impl_->alphaSectionNegotiated =
                impl_->alphaSectionNegotiated || replacement->hasAlphaSection;
        }
        retired = impl_->swapTransport(
            replacement,
            ConnectionState::Disconnected);
    }
    retired.reset();
    return static_cast<bool>(replacement);
}

void WebRtcClient::setVideoCodec(PeerConfig::VideoCodec codec, bool enableAlphaTrack) {
    std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
    impl_->configuredVideoCodec = codec;
    impl_->enableAlphaTrack = enableAlphaTrack;
}

void WebRtcClient::configureAudioFromDescription(const std::string &sdp) {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return;
    // Read only the accepted audio section, honoring receiver preference.
    // Never send an experimental payload based only on what we offered.
    std::istringstream input(sdp);
    std::string line;
    bool inAudio = false, accepted = false;
    std::vector<int> formats;
    std::unordered_map<int, std::string> mappings, parameters;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("m=", 0) == 0) {
            if (inAudio) break;
            inAudio = line.rfind("m=audio ", 0) == 0;
            if (inAudio) {
                std::istringstream media(line);
                std::string kind, port, protocol;
                media >> kind >> port >> protocol;
                accepted = port != "0";
                int pt;
                while (media >> pt) formats.push_back(pt);
            }
        } else if (inAudio && (line.rfind("a=rtpmap:", 0) == 0 || line.rfind("a=fmtp:", 0) == 0)) {
            const bool mapping = line.rfind("a=rtpmap:", 0) == 0;
            std::istringstream attribute(line.substr(mapping ? 9 : 7));
            int pt;
            std::string value;
            if (attribute >> pt >> value) {
                if (!mapping) {
                    std::string rest;
                    std::getline(attribute, rest);
                    value += rest;
                    value.erase(std::remove_if(value.begin(), value.end(), [](unsigned char c) {
                        return std::isspace(c);
                    }), value.end());
                }
                if (mapping) {
                    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
                        return static_cast<char>(std::tolower(c));
                    });
                    if (std::count(value.begin(), value.end(), '/') == 1) value += "/1";
                }
                (mapping ? mappings : parameters)[pt] = value;
            }
        }
    }
    bool pcm = false, red = false, multichannel = false, negotiated = false;
    int selectedPayload = kAudioPayloadType;
    // VDO.Ninja's PCM URL can insert L16 into Firefox's answer even though
    // Firefox has no L16 WebRTC decoder. Select the also-negotiated Opus payload
    // for this receiver instead of trusting that injected format preference.
    const bool firefoxReceiver = sdp.find("\no=mozilla") != std::string::npos;
    if (accepted) for (const int pt : formats) {
        // VDO.Ninja stereo=4 rewrites the ordinary Opus answer at PT 111.
        // Native receivers can select the explicitly offered multiopus PT 112.
        if (impl_->configuredAudioChannels == 6 &&
            (pt == kMultichannelPayloadType || pt == kAudioPayloadType) &&
            mappings[pt] == "multiopus/48000/6") {
            const std::string fmtp = ";" + parameters[pt] + ";";
            if (fmtp.find(";num_streams=4;") != std::string::npos &&
                fmtp.find(";coupled_streams=2;") != std::string::npos &&
                fmtp.find(";channel_mapping=0,4,1,2,3,5;") != std::string::npos) {
                multichannel = negotiated = true;
                selectedPayload = pt;
                break;
            }
        }
        if (pt == kPcmPayloadType && impl_->configuredPcmAudio && !firefoxReceiver &&
            mappings[pt] == (impl_->configuredAudioChannels == 1 ? "l16/48000/1" : "l16/32000/2")) {
            pcm = negotiated = true;
            break;
        }
        if (pt == kRedPayloadType && impl_->configuredAudioRed &&
            mappings[pt] == "red/48000/2" && parameters[pt] == "111/111" &&
            mappings[kAudioPayloadType] == "opus/48000/2") {
            red = negotiated = true;
            break;
        }
        if (pt == kAudioPayloadType && mappings[pt] == "opus/48000/2") {
            negotiated = true;
            break;
        }
    }
    std::lock_guard<std::mutex> audioLock(target->audioSendMutex);
    target->usePcm = pcm;
    target->useRed = red;
    target->useMultichannel = multichannel;
    target->audioNegotiated = negotiated;
    target->previousAudioPayload.clear();
    if (target->audioRtpConfig) {
        target->audioRtpConfig->payloadType = pcm ? kPcmPayloadType : red ? kRedPayloadType : selectedPayload;
        target->audioRtpConfig->clockRate = pcm && impl_->configuredAudioChannels == 2 ? 32000 : 48000;
    }
    if (inAudio) spdlog::info("[WebRTC] Audio negotiated: {}{}", negotiated ? (pcm ? "PCM" : multichannel ? "multiopus (6 channels)" : "Opus") : "disabled",
                             red ? " + RED" : "");

}

bool WebRtcClient::setRemoteDescription(const std::string &sdp, const std::string &type) {
    std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
    auto target = impl_->transportSnapshot();
    if (!target || !target->pc || !impl_->isCurrentTransport(target)) return false;
    const auto descType = type == "answer"
        ? rtc::Description::Type::Answer
        : rtc::Description::Type::Offer;
    try {
        target->pc->setRemoteDescription(rtc::Description(sdp, descType));
    } catch (const std::exception &e) {
        spdlog::warn("[WebRTC] Failed to set remote {} description: {}", type, e.what());
        return false;
    } catch (...) {
        spdlog::warn("[WebRTC] Failed to set remote {} description", type);
        return false;
    }
    if (!impl_->isCurrentTransport(target)) return false;
    if (type == "answer") {
        configureAudioFromDescription(sdp);
        if (target->videoRecovery) {
            target->videoRecovery->negotiate(sdp);
            std::lock_guard lock(target->videoSendMutex);
            if (target->videoRtpConfig && target->videoRecovery->usesPlayoutDelay() && impl_->configuredPlayoutMs > 0) {
                target->videoRtpConfig->playoutDelayId = 4;
                target->videoRtpConfig->playoutDelayMin = uint16_t((impl_->configuredPlayoutMs+9)/10);
                target->videoRtpConfig->playoutDelayMax = uint16_t(std::max(500, impl_->configuredPlayoutMs+250)/10);
                // The extension is only stamped on RTP once the answer negotiates it, so
                // this line separates "we asked the viewer to buffer" from "the viewer
                // actually buffered it" - the question that decides whether the delay is
                // visible on the glass.
                spdlog::info("[WebRTC] Receiver negotiated playout-delay; stamping min={}ms max={}ms",
                             impl_->configuredPlayoutMs,
                             std::max(500, impl_->configuredPlayoutMs + 250));
            } else if (target->videoRecovery && impl_->configuredPlayoutMs > 0) {
                spdlog::info("[WebRTC] Receiver did NOT negotiate playout-delay; no receiver "
                             "buffering was requested");
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(target->remoteCandidateMutex);
        target->remoteDescriptionSet = true;
    }
    impl_->drainPendingRemoteCandidates(target);
    return true;
}

std::string WebRtcClient::createOffer() {
    std::lock_guard<std::recursive_mutex> callbackDispatchLock(
        impl_->callbackDispatchMutex);
    std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
    auto target = impl_->transportSnapshot();
    if (!target || !target->pc || !impl_->isCurrentTransport(target)) return {};
    {
        std::lock_guard<std::mutex> lock(target->remoteCandidateMutex);
        target->pendingRemoteCandidates.clear();
        target->remoteDescriptionSet = false;
    }
    {
        std::lock_guard<std::mutex> lock(target->descriptionMutex);
        target->localDescription.clear();
    }
    try {
        target->pc->setLocalDescription(rtc::Description::Type::Offer);
    } catch (const std::exception &e) {
        spdlog::warn("[WebRTC] Failed to create local offer: {}", e.what());
        return {};
    } catch (...) {
        spdlog::warn("[WebRTC] Failed to create local offer");
        return {};
    }

    const auto started = std::chrono::steady_clock::now();
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(target->descriptionMutex);
            if (!target->localDescription.empty()) break;
        }
        if (!impl_->isCurrentTransport(target)) return {};
        if (std::chrono::steady_clock::now() - started > std::chrono::seconds(2)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!impl_->isCurrentTransport(target)) return {};

    std::string sdp;
    {
        std::lock_guard<std::mutex> lock(target->descriptionMutex);
        sdp = target->localDescription;
    }
    if (sdp.empty()) {
        auto description = target->pc->localDescription();
        if (description) sdp = std::string(*description);
    }
    return sdp.empty() ? std::string{} : filterSessionDescriptionForMode(sdp, target->mode);
}

ReceiverFeedbackStatus WebRtcClient::receiverFeedback() const {
    auto target = impl_->transportSnapshot();
    auto status = target ? target->receiverFeedback->status() : ReceiverFeedbackStatus{};
    if (target) {
        if (target->videoRecovery) {
            status.videoPlayoutMs = target->videoRecovery->usesPlayoutDelay() ? impl_->configuredPlayoutMs : 0;
            status.videoNack = target->videoRecovery->usesNack();
            status.videoPli = target->videoRecovery->usesPli();
            status.videoRtx = target->videoRecovery->usesRtx();
            status.retransmitted = target->videoRecovery->retransmitted();
            status.repairMisses = target->videoRecovery->missed();
        }
        std::lock_guard lock(target->audioSendMutex); status.audioRed = target->useRed;
    }
    return status;
}

VideoTransportStats WebRtcClient::videoTransportStats() const {
    auto target = impl_->transportSnapshot();
    if (!target || !target->receiverFeedback) return {};
    return target->receiverFeedback->videoStats();
}

bool WebRtcClient::iceGatheringComplete() const {
    std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
    auto target = impl_->transportSnapshot();
    return target && target->pc &&
        target->pc->gatheringState() == rtc::PeerConnection::GatheringState::Complete;
}

std::string WebRtcClient::localDescriptionWithCandidates() const {
    std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
    auto target = impl_->transportSnapshot();
    if (!target || !target->pc) return {};
    const auto description = target->pc->localDescription();
    return description ? filterSessionDescriptionForMode(std::string(*description), target->mode) : std::string{};
}

std::string WebRtcClient::createAnswer(const std::string &offer) {
    std::lock_guard<std::recursive_mutex> callbackDispatchLock(
        impl_->callbackDispatchMutex);
    std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
    auto target = impl_->transportSnapshot();
    if (!target || !target->pc || !impl_->isCurrentTransport(target)) return {};
    {
        std::lock_guard<std::mutex> lock(target->descriptionMutex);
        target->localDescription.clear();
    }
    try {
        target->pc->setRemoteDescription(rtc::Description(offer, rtc::Description::Type::Offer));
    } catch (const std::exception &e) {
        spdlog::warn("[WebRTC] Failed to set remote offer description: {}", e.what());
        return {};
    } catch (...) {
        return {};
    }
    if (!impl_->isCurrentTransport(target)) return {};
    {
        std::lock_guard<std::mutex> lock(target->remoteCandidateMutex);
        target->remoteDescriptionSet = true;
    }
    impl_->drainPendingRemoteCandidates(target);
    try {
        target->pc->setLocalDescription(rtc::Description::Type::Answer);
    } catch (const std::exception &e) {
        spdlog::warn("[WebRTC] Failed to create local answer: {}", e.what());
        return {};
    } catch (...) {
        return {};
    }

    const auto started = std::chrono::steady_clock::now();
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(target->descriptionMutex);
            if (!target->localDescription.empty()) break;
        }
        if (!impl_->isCurrentTransport(target)) return {};
        if (std::chrono::steady_clock::now() - started > std::chrono::seconds(5)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!impl_->isCurrentTransport(target)) return {};
    std::lock_guard<std::mutex> lock(target->descriptionMutex);
    configureAudioFromDescription(target->localDescription);
    return target->localDescription;
}

bool WebRtcClient::addRemoteCandidate(const std::string &candidate,
                                      const std::string &mid,
                                      int mlineIndex) {
    std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
    auto target = impl_->transportSnapshot();
    if (!target || !target->pc || !impl_->isCurrentTransport(target)) return false;
    Impl::RemoteCandidate remote{candidate, mid, mlineIndex, target->generation};
    bool descriptionReady = false;
    {
        std::lock_guard<std::mutex> lock(target->remoteCandidateMutex);
        descriptionReady = target->remoteDescriptionSet;
    }
    if (!descriptionReady) return impl_->queueRemoteCandidate(target, std::move(remote));
    try {
        return impl_->tryAddRemoteCandidate(target, remote);
    } catch (const std::exception &e) {
        spdlog::warn("[WebRTC] Failed to add remote ICE candidate: {}", e.what());
    } catch (...) {
        spdlog::warn("[WebRTC] Failed to add remote ICE candidate");
    }
    return false;
}

void WebRtcClient::prepareForShutdown() { impl_->suppressCallbacksAndWait(); }

void WebRtcClient::setIceCandidateCallback(IceCandidateCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->callbackMutex);
    impl_->iceCallback = std::move(cb);
}

void WebRtcClient::setStateCallback(StateCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->callbackMutex);
    impl_->stateCallback = std::move(cb);
}

void WebRtcClient::setKeyframeRequestCallback(KeyframeRequestCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->callbackMutex);
    impl_->keyframeCallback = std::move(cb);
}

void WebRtcClient::setDataMessageCallback(DataMessageCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->callbackMutex);
    impl_->dataMessageCallback = std::move(cb);
}

void WebRtcClient::setDataChannelStateCallback(DataChannelStateCallback cb) {
    std::lock_guard<std::mutex> lock(impl_->callbackMutex);
    impl_->dataChannelStateCallback = std::move(cb);
}

void WebRtcClient::setConcurrencyTestHooks(
    std::function<void(uint64_t)> beforeVideoSend,
    std::function<void(uint64_t)> beforeCallbackAdmission,
    std::function<void(uint64_t)> afterTransportClose,
    std::function<void(uint64_t)> beforeStateCommit) {
    if (!beforeVideoSend && !beforeCallbackAdmission && !afterTransportClose &&
        !beforeStateCommit) {
        impl_->setConcurrencyTestHooks({});
        return;
    }

    auto hooks = std::make_shared<Impl::ConcurrencyTestHooks>();
    hooks->beforeVideoSend = std::move(beforeVideoSend);
    hooks->beforeCallbackAdmission = std::move(beforeCallbackAdmission);
    hooks->afterTransportClose = std::move(afterTransportClose);
    hooks->beforeStateCommit = std::move(beforeStateCommit);
    impl_->setConcurrencyTestHooks(std::move(hooks));
}

void WebRtcClient::invokeDataMessageCallbackForTesting(
    const std::string &message,
    uint64_t transportGeneration) {
    if (!impl_) {
        return;
    }
    impl_->invokeCallback(
        transportGeneration,
        &Impl::dataMessageCallback,
        message,
        transportGeneration);
}

void WebRtcClient::invokeIceCandidateCallbackForTesting(
    const std::string &candidate,
    const std::string &mid,
    int mlineIndex,
    uint64_t transportGeneration) {
    if (!impl_) {
        return;
    }
    impl_->invokeCallback(
        transportGeneration,
        &Impl::iceCallback,
        candidate,
        mid,
        mlineIndex,
        transportGeneration);
}

void WebRtcClient::invokeStateCallbackForTesting(
    ConnectionState state,
    uint64_t transportGeneration) {
    if (!impl_) {
        return;
    }
    impl_->invokeBeforeStateCommitTestHook(transportGeneration);
    (void)impl_->publishConnectionState(transportGeneration, state);
    impl_->invokeCallback(
        transportGeneration,
        &Impl::stateCallback,
        state,
        transportGeneration);
}

void WebRtcClient::invokeDataChannelStateCallbackForTesting(
    bool open,
    uint64_t transportGeneration) {
    if (!impl_) {
        return;
    }
    impl_->invokeCallback(
        transportGeneration,
        &Impl::dataChannelStateCallback,
        open,
        transportGeneration);
}

std::size_t WebRtcClient::callbacksInFlightForTesting() const {
    if (!impl_) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(impl_->callbackLifecycleMutex);
    return impl_->callbacksInFlight;
}

std::pair<uint16_t, uint16_t> WebRtcClient::vp9SequenceNumbersForTesting() const {
    std::scoped_lock lock(impl_->vp9VideoSequenceMutex, impl_->vp9AlphaSequenceMutex);
    return {impl_->vp9VideoSequenceNumber, impl_->vp9AlphaSequenceNumber};
}

MediaPlanChange WebRtcClient::ensureMediaTracks(bool enableVideo,
                                                bool enableAudio,
                                                bool enableAlpha) {
    MediaPlanChange change;
    std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
    if (impl_->shutdownRequested) return change;
    auto target = impl_->transportSnapshot();
    if (!target || !target->pc || !impl_->isCurrentTransport(target)) return change;

    if (enableVideo) {
        bool hasVideo = false;
        {
            std::lock_guard<std::mutex> lock(target->videoSendMutex);
            hasVideo = static_cast<bool>(target->videoTrack);
            if (!hasVideo) target->videoCodec = impl_->configuredVideoCodec;
        }
        if (!hasVideo && impl_->ensureVideoTrack(target)) {
            change.changed = true;
            change.videoAdded = true;
            impl_->videoSectionNegotiated = true;
        }
    }
    if (enableAudio) {
        bool hasAudio = false;
        {
            std::lock_guard<std::mutex> lock(target->audioSendMutex);
            hasAudio = static_cast<bool>(target->audioTrack);
        }
        if (!hasAudio && impl_->ensureAudioTrack(target)) {
            change.changed = true;
            change.audioAdded = true;
            impl_->audioSectionNegotiated = true;
        }
    }
    if (enableVideo && enableAlpha && impl_->enableAlphaTrack) {
        bool hasAlpha = false;
        {
            std::lock_guard<std::mutex> lock(target->alphaVideoSendMutex);
            target->alphaTrackEnabled = true;
            hasAlpha = static_cast<bool>(target->alphaVideoTrack);
        }
        if (!hasAlpha && impl_->ensureAlphaVideoTrack(target)) {
            change.changed = true;
            change.alphaAdded = true;
            impl_->alphaSectionNegotiated = true;
        }
    }
    {
        std::lock_guard<std::mutex> lock(target->alphaVideoSendMutex);
        if (target->alphaVideoTrack) {
            const auto direction = enableVideo && enableAlpha && impl_->enableAlphaTrack
                ? rtc::Description::Direction::SendOnly : rtc::Description::Direction::Inactive;
            auto description = target->alphaVideoTrack->description();
            if (description.direction() != direction) {
                description.setDirection(direction);
                target->alphaVideoTrack->setDescription(std::move(description));
                change.changed = true;
                change.alphaDirectionChanged = true;
            }
        }
    }
    return change;
}

const char *videoSendFailureName(VideoSendFailure reason) {
    switch (reason) {
        case VideoSendFailure::None: return "none";
        case VideoSendFailure::TransportUnavailable: return "transport_unavailable";
        case VideoSendFailure::EmptyPacket: return "empty_packet";
        case VideoSendFailure::TrackUnavailable: return "track_unavailable";
        case VideoSendFailure::PacketizerUnavailable: return "packetizer_unavailable";
        case VideoSendFailure::PacerFailed: return "pacer_failed";
        case VideoSendFailure::SendFailed: return "send_failed";
        case VideoSendFailure::TrackClosedDuringSend: return "track_closed_during_send";
        case VideoSendFailure::Count: break;
    }
    return "unknown";
}

bool WebRtcClient::sendVideo(const EncodedVideoPacket &packet, VideoSendFailure *failure) {
    if (failure) *failure = VideoSendFailure::None;
    const auto fail = [failure](VideoSendFailure reason) {
        if (failure) *failure = reason;
        return false;
    };
    auto target = impl_->transportSnapshot();
    if (!target) return fail(VideoSendFailure::TransportUnavailable);
    if (packet.data.empty()) return fail(VideoSendFailure::EmptyPacket);
    if (!impl_->isCurrentTransport(target)) return fail(VideoSendFailure::TransportUnavailable);
    std::lock_guard<std::mutex> sendLock(target->videoSendMutex);
    if (!target->videoTrack || !target->videoTrack->isOpen()) {
        return fail(VideoSendFailure::TrackUnavailable);
    }
    if (!impl_->isCurrentTransport(target)) return fail(VideoSendFailure::TransportUnavailable);
    if (target->testHooksEnabled.load(std::memory_order_acquire)) {
        const auto hooks =
            std::atomic_load_explicit(&target->testHooks, std::memory_order_acquire);
        if (hooks && hooks->beforeVideoSend) {
            try {
                hooks->beforeVideoSend(target->generation);
            } catch (...) {
                spdlog::debug("[WebRTC] Video send test hook raised an exception");
            }
        }
    }
    if (!target->sentFirstKeyframe.exchange(true)) {
        spdlog::info("[WebRTC] Starting video transmission, isKeyframe={}", packet.isKeyframe);
    }
    const uint32_t timestamp = mediaRtpTimestamp(packet.pts, kVideoClockRate);
    if (target->videoCodec == PeerConfig::VideoCodec::VP9) {
        std::lock_guard<std::mutex> sequenceLock(impl_->vp9VideoSequenceMutex);
        auto reason = VideoSendFailure::SendFailed;
        const bool sent = sendVp9FrameRtp(target->videoTrack,
                                          impl_->vp9VideoSequenceNumber,
                                          timestamp,
                                          target->videoSsrc,
                                          kVideoPayloadType,
                                          packet.data,
                                          &reason);
        return sent ? true : fail(reason);
    }
    if (!target->videoRtpConfig) return fail(VideoSendFailure::PacketizerUnavailable);
    if (target->upstreamVideoPacer && target->upstreamVideoPacer->failed()) {
        return fail(VideoSendFailure::PacerFailed);
    }
    target->videoRtpConfig->timestamp = timestamp;
    try {
        target->videoTrack->send(toBinary(packet.data));
        return true;
    } catch (const std::exception &e) {
        spdlog::warn("[WebRTC] Failed to send video packet: {}", e.what());
        return fail(classifyVideoSendException(e.what(), target->videoTrack->isOpen()));
    } catch (...) {
        spdlog::warn("[WebRTC] Failed to send video packet");
    }
    return fail(VideoSendFailure::SendFailed);
}

bool WebRtcClient::sendAlphaVideo(const EncodedVideoPacket &packet) {
    auto target = impl_->transportSnapshot();
    if (!target || packet.data.empty() || !impl_->isCurrentTransport(target)) return false;
    std::lock_guard<std::mutex> sendLock(target->alphaVideoSendMutex);
    if (!target->alphaVideoTrack || !target->alphaVideoTrack->isOpen() ||
        !impl_->isCurrentTransport(target)) {
        return false;
    }
    const uint32_t timestamp = mediaRtpTimestamp(packet.pts, kVideoClockRate);
    std::lock_guard<std::mutex> sequenceLock(impl_->vp9AlphaSequenceMutex);
    return sendVp9FrameRtp(target->alphaVideoTrack,
                           impl_->vp9AlphaSequenceNumber,
                           timestamp,
                           target->alphaVideoSsrc,
                           kAlphaVideoPayloadType,
                           packet.data);
}

bool WebRtcClient::sendAudio(const EncodedAudioPacket &packet, size_t *payloadBytesSent) {
    if (payloadBytesSent) *payloadBytesSent = 0;
    auto target = impl_->transportSnapshot();
    if (!target || packet.data.empty() || !impl_->isCurrentTransport(target)) return false;
    std::lock_guard<std::mutex> sendLock(target->audioSendMutex);
    if (!target->audioTrack || !target->audioTrack->isOpen() || !target->audioRtpConfig ||
        !impl_->isCurrentTransport(target)) {
        return false;
    }
    if (!target->audioNegotiated || packet.pcm != target->usePcm) return true;
    if ((packet.channels == 6) != target->useMultichannel) return true;
    target->audioRtpConfig->timestamp = mediaRtpTimestamp(packet.pts, packet.sampleRate);
    try {
        auto data = target->useRed ? audio::makeRedPacket(packet.data, target->previousAudioPayload,
            target->audioRtpConfig->timestamp - target->previousAudioTimestamp, kAudioPayloadType) : packet.data;
        target->audioTrack->send(toBinary(data));
        if (payloadBytesSent) *payloadBytesSent = data.size();
        if (target->useRed) {
            target->previousAudioPayload = packet.data;
            target->previousAudioTimestamp = target->audioRtpConfig->timestamp;
        }
        return true;
    } catch (const std::exception &e) {
        spdlog::warn("[WebRTC] Failed to send audio packet: {}", e.what());
    } catch (...) {
        spdlog::warn("[WebRTC] Failed to send audio packet");
    }
    return false;
}

bool WebRtcClient::sendDataMessage(const std::string &message) {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return false;
    std::shared_ptr<rtc::DataChannel> channel;
    {
        std::lock_guard<std::mutex> lock(target->dataChannelMutex);
        channel = target->sendChannel;
    }
    if (!channel || !channel->isOpen() || !impl_->isCurrentTransport(target)) return false;
    try {
        return channel->send(message);
    } catch (const std::exception &e) {
        spdlog::warn("[WebRTC] Failed to send data message: {}", e.what());
    } catch (...) {
        spdlog::warn("[WebRTC] Failed to send data message");
    }
    return false;
}

bool WebRtcClient::isDataChannelOpen() const {
    auto target = impl_->transportSnapshot();
    return target && impl_->isCurrentTransport(target) && target->dataChannelOpen.load();
}

ConnectionState WebRtcClient::connectionState() const {
    return impl_->connectionStateSnapshot();
}

uint64_t WebRtcClient::transportGeneration() const {
    return impl_->activeGeneration.load(std::memory_order_acquire);
}

bool WebRtcClient::hasActiveVideoTrack() const {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return false;
    std::shared_ptr<rtc::Track> track;
    {
        std::lock_guard<std::mutex> lock(target->videoSendMutex);
        track = target->videoTrack;
    }
    const bool open = track && track->isOpen();
    target->videoTrackOpen.store(open);
    return open;
}

bool WebRtcClient::hasActiveAlphaVideoTrack() const {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return false;
    std::shared_ptr<rtc::Track> track;
    {
        std::lock_guard<std::mutex> lock(target->alphaVideoSendMutex);
        track = target->alphaVideoTrack;
    }
    const bool open = track && track->isOpen();
    target->alphaVideoTrackOpen.store(open);
    return open;
}

bool WebRtcClient::hasActiveAudioTrack() const {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return false;
    std::shared_ptr<rtc::Track> track;
    {
        std::lock_guard<std::mutex> lock(target->audioSendMutex);
        track = target->audioTrack;
    }
    const bool open = track && track->isOpen();
    target->audioTrackOpen.store(open);
    return open;
}

bool WebRtcClient::hasConfiguredVideoTrack() const {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return false;
    std::lock_guard<std::mutex> lock(target->videoSendMutex);
    return static_cast<bool>(target->videoTrack);
}

bool WebRtcClient::hasConfiguredAudioTrack() const {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return false;
    std::lock_guard<std::mutex> lock(target->audioSendMutex);
    return static_cast<bool>(target->audioTrack);
}

bool WebRtcClient::hasConfiguredAlphaVideoTrack() const {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return false;
    std::lock_guard<std::mutex> lock(target->alphaVideoSendMutex);
    return static_cast<bool>(target->alphaVideoTrack);
}

void WebRtcClient::setSendPacingEnabled(bool enabled, int kbps, int queueMs) {
    std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
    if (kbps > 0) impl_->sendPacingKbps_.store(kbps, std::memory_order_release);
    if (queueMs > 0) impl_->sendPacingMaxQueueMs_.store(queueMs, std::memory_order_release);
    impl_->sendPacingEnabled_.store(enabled, std::memory_order_release);

    // Only the current transport has pacers. A retired transport's pacers were
    // disabled by its close(), and a transport built later reads the atomics set
    // above, so there is nothing else to walk.
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return;

    std::shared_ptr<SendPacer> video;
    {
        // Enabling must install, not just flip a flag: a transport built while
        // pacing was off has no pacer, so without this sendPacingEnabled() would say
        // true while nothing is paced until renegotiation. Install through
        // appendPacerIfEnabled so append-last and the codec gate stay in one place
        // (a VP9 chain installs nothing). videoSendMutex is the chain lock:
        // sendVideo walks under it and chainMediaHandler mutates the chain unlocked.
        std::lock_guard<std::mutex> lock(target->videoSendMutex);
        if (enabled && !target->videoPacer && target->videoTrack) {
            target->videoPacer =
                impl_->appendPacerIfEnabled(target->videoTrack, target->videoCodec);
        }
        video = target->videoPacer;
    }
    std::shared_ptr<SendPacer> alpha;
    {
        std::lock_guard<std::mutex> lock(target->alphaVideoSendMutex);
        alpha = target->alphaPacer;
    }

    const double rate =
        static_cast<double>(impl_->sendPacingKbps_.load(std::memory_order_acquire));
    const double queueBoundMs =
        static_cast<double>(impl_->sendPacingMaxQueueMs_.load(std::memory_order_acquire));
    for (const auto &pacer : {video, alpha}) {
        if (!pacer) continue;
        pacer->setKbps(rate);
        pacer->setMaxQueueMs(queueBoundMs);
        // A disable releases the queue inside setEnabled. An enable finds it
        // empty already: nothing is stranded either way.
        pacer->setEnabled(enabled);
    }

    if (enabled && impl_->pacerScheduler_ && (video || alpha)) {
        impl_->pacerScheduler_->start();
    }
}

bool WebRtcClient::sendPacingEnabled() const {
    return impl_->sendPacingEnabled_.load(std::memory_order_acquire);
}

bool WebRtcClient::sendPacingActive() const {
    // The effective state, as opposed to the stored intent sendPacingEnabled()
    // reports. It is true only when this transport really carries an enabled
    // pacer, so a VP9 transport -- where the codec gate declines to install --
    // reports intent true and this false rather than claiming pacing it does not do.
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return false;
    {
        std::lock_guard<std::mutex> lock(target->videoSendMutex);
        if (target->videoPacer && target->videoPacer->enabled()) return true;
    }
    {
        std::lock_guard<std::mutex> lock(target->alphaVideoSendMutex);
        if (target->alphaPacer && target->alphaPacer->enabled()) return true;
    }
    return false;
}

int WebRtcClient::sendPacingKbps() const {
    // The stored rate: appendPacerIfEnabled constructs each pacer from it and
    // setSendPacingEnabled hands it to setKbps, so it is what the pacers are
    // nominally configured with. It is NOT proof of what a pacer is running at --
    // a change that stopped handing the rate over would leave this reporting the
    // new figure while every pacer kept the old one. Callers that must know the
    // live figure read the pacer itself: sendPacingEffectiveKbps().
    //
    // A zero argument to setSendPacingEnabled is ignored there (it means "keep the
    // current rate"), which is exactly why a caller that pushes a rate needs a way
    // to read it back.
    return impl_->sendPacingKbps_.load(std::memory_order_acquire);
}

int WebRtcClient::sendPacingEffectiveKbps() const {
    // Read from the pacer, never from sendPacingKbps_. The stored rate and the
    // rate a pacer is running at are two different numbers, and the whole point of
    // this accessor is to be able to tell them apart in the field: a rate wrong by
    // the 8000x kbps/bytes-per-second confusion would leave the stored figure
    // looking right while actually-paced traffic ran 8000x slower.
    //
    // The video pacer is this client's paced chain for a video send; the alpha
    // pacer, when a packetized alpha codec ever exists, is paced from the same
    // rate. Sending is refused on any codec sendPacingSupported rejects, so the
    // video pacer's rate is the rate the outgoing video is paced at.
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return 0;
    std::lock_guard<std::mutex> lock(target->videoSendMutex);
    if (!target->videoPacer) return 0;
    const double kbps = target->videoPacer->kbps();
    // The pacer's kbps is derived from its bytes-per-second figure, and the kbps
    // floor divides evenly by 8, so the round trip is exact for every rate the
    // client configures. lround keeps a fractional rate from silently truncating.
    return static_cast<int>(std::lround(kbps));
}

int WebRtcClient::sendPacingEffectiveQueueMs() const {
    // Read from the pacer, for the same reason the rate above is: the stored
    // setting and the bound actually in force are different quantities, and only
    // the pacer can tell them apart. The pacer reports the milliseconds the
    // operator set, shipped at construction and on every update.
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return 0;
    std::lock_guard<std::mutex> lock(target->videoSendMutex);
    if (!target->videoPacer) return 0;
    return static_cast<int>(std::lround(target->videoPacer->maxQueueMs()));
}

SendPacerStats WebRtcClient::sendPacingStats() const {
    // The counters are cumulative for the life of each pacer, so this reports the
    // pacers of the current transport only: a retired generation's pacer is
    // destroyed with its transport. See send_pacer.h for what each counter means
    // -- in particular sendFailures counts failed send attempts, not failed
    // outgoing calls, and so is not the same quantity as the app's
    // videoSendFailures_.
    SendPacerStats total;
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return total;

    std::shared_ptr<SendPacer> video;
    std::shared_ptr<SendPacer> alpha;
    {
        std::lock_guard<std::mutex> lock(target->videoSendMutex);
        video = target->videoPacer;
    }
    {
        std::lock_guard<std::mutex> lock(target->alphaVideoSendMutex);
        alpha = target->alphaPacer;
    }

    const auto accumulate = [&total](const std::shared_ptr<SendPacer> &pacer) {
        if (!pacer) return;
        const SendPacerStats stats = pacer->stats();
        total.queuedPackets += stats.queuedPackets;
        total.queuedBytes += stats.queuedBytes;
        total.releasedPackets += stats.releasedPackets;
        total.overflowPackets += stats.overflowPackets;
        total.sendFailures += stats.sendFailures;
    };
    accumulate(video);
    accumulate(alpha);
    return total;
}

bool WebRtcClient::videoPacerEnabledForTesting() const {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return false;
    std::lock_guard<std::mutex> lock(target->videoSendMutex);
    return target->videoPacer && target->videoPacer->enabled();
}

std::shared_ptr<SendPacer> WebRtcClient::videoPacerForTesting() const {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return {};
    std::lock_guard<std::mutex> lock(target->videoSendMutex);
    return target->videoPacer;
}

std::vector<std::shared_ptr<SendPacer>> WebRtcClient::pacersForTesting() const {
    std::vector<std::shared_ptr<SendPacer>> pacers;
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return pacers;
    {
        std::lock_guard<std::mutex> lock(target->videoSendMutex);
        if (target->videoPacer) pacers.push_back(target->videoPacer);
    }
    {
        std::lock_guard<std::mutex> lock(target->alphaVideoSendMutex);
        if (target->alphaPacer) pacers.push_back(target->alphaPacer);
    }
    return pacers;
}

std::size_t WebRtcClient::pacerCountForTesting() const {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return 0;
    std::size_t count = 0;
    {
        std::lock_guard<std::mutex> lock(target->videoSendMutex);
        if (target->videoPacer) ++count;
    }
    {
        std::lock_guard<std::mutex> lock(target->alphaVideoSendMutex);
        if (target->alphaPacer) ++count;
    }
    return count;
}

bool WebRtcClient::videoChainEndsWithPacerForTesting() const {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return false;

    std::shared_ptr<rtc::Track> track;
    std::shared_ptr<SendPacer> pacer;
    {
        std::lock_guard<std::mutex> lock(target->videoSendMutex);
        track = target->videoTrack;
        pacer = target->videoPacer;
    }
    if (!track || !pacer) return false;

    auto head = track->getMediaHandler();
    if (!head) return false;
    // last() walks next() from the head, so a tail match proves this pacer is
    // reachable from the chain's first handler rather than merely constructed
    // beside it; the head check and the count prove the pacer was appended to the
    // chain exactly once instead of replacing it or being added twice.
    return head->last().get() == pacer.get() && head.get() != pacer.get() &&
        sendPacerCountInChain(track) == 1;
}

bool WebRtcClient::audioChainContainsPacerForTesting() const {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return false;
    std::shared_ptr<rtc::Track> track;
    {
        std::lock_guard<std::mutex> lock(target->audioSendMutex);
        track = target->audioTrack;
    }
    return sendPacerCountInChain(track) != 0;
}

bool WebRtcClient::alphaChainContainsPacerForTesting() const {
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return false;
    std::shared_ptr<rtc::Track> track;
    {
        std::lock_guard<std::mutex> lock(target->alphaVideoSendMutex);
        track = target->alphaVideoTrack;
    }
    return sendPacerCountInChain(track) != 0;
}

WebRtcClient::AudioNegotiation WebRtcClient::audioNegotiationForTesting() const {
    AudioNegotiation result;
    auto target = impl_->transportSnapshot();
    if (!target || !impl_->isCurrentTransport(target)) return result;
    std::lock_guard<std::mutex> lock(target->audioSendMutex);
    result.negotiated = target->audioNegotiated;
    result.multichannel = target->useMultichannel;
    if (target->audioRtpConfig) result.payloadType = target->audioRtpConfig->payloadType;
    return result;
}

void WebRtcClient::pauseSendPacingForTesting() {
    std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
    impl_->stopPacingScheduler();
}

std::shared_ptr<PacerScheduler> WebRtcClient::pacerSchedulerForTesting() const {
    std::lock_guard<std::recursive_mutex> operationLock(impl_->operationMutex);
    return impl_->pacerScheduler_;
}

SelectedIcePath WebRtcClient::selectedIcePath() const {
    auto target = impl_->transportSnapshot();
    if (!target || !target->pc || !impl_->isCurrentTransport(target)) {
        return SelectedIcePath::Unknown;
    }

    rtc::Candidate local;
    rtc::Candidate remote;
    try {
        if (!target->pc->getSelectedCandidatePair(&local, &remote)) {
            return SelectedIcePath::Unknown;
        }
    } catch (...) {
        return SelectedIcePath::Unknown;
    }

    const auto localType = local.type();
    const auto remoteType = remote.type();
    if (localType == rtc::Candidate::Type::Relayed ||
        remoteType == rtc::Candidate::Type::Relayed) {
        return SelectedIcePath::TurnRelay;
    }
    if (localType == rtc::Candidate::Type::ServerReflexive ||
        localType == rtc::Candidate::Type::PeerReflexive ||
        remoteType == rtc::Candidate::Type::ServerReflexive ||
        remoteType == rtc::Candidate::Type::PeerReflexive) {
        return SelectedIcePath::Stun;
    }
    if (localType == rtc::Candidate::Type::Host &&
        remoteType == rtc::Candidate::Type::Host) {
        return SelectedIcePath::Host;
    }
    return SelectedIcePath::Unknown;
}

std::optional<int> WebRtcClient::roundTripTimeMs() const {
    auto target = impl_->transportSnapshot();
    if (!target || !target->pc || !impl_->isCurrentTransport(target)) {
        return std::nullopt;
    }

    try {
        const auto rtt = target->pc->rtt();
        if (!rtt) {
            return std::nullopt;
        }
        return measuredRoundTripTimeMs(static_cast<int>(rtt->count()));
    } catch (...) {
        return std::nullopt;
    }
}

}  // namespace versus::webrtc
