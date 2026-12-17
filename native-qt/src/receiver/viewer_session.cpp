#include "versus/receiver/viewer_session.h"

#include <rtc/datachannel.hpp>
#include <rtc/description.hpp>
#include <rtc/peerconnection.hpp>
#include <rtc/rtcpreceivingsession.hpp>
#include <rtc/track.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "versus/signaling/vdo_signaling.h"

namespace versus::receiver {

namespace {

// Incremented whenever an asynchronous callback reaches the session's state. Exposed for tests so a
// destroyed session can be proven inert: with a raw-this capture the callback enters and the counter
// moves; with the weak_ptr guard it never gets here (review 02#9).
std::atomic<int> g_callbackEntries{0};

// Peers created and not yet closed. A stop() that races handleOffer() must leave none behind: the
// offer's own path closes the peer it built, or the session counts a zombie (review 02#5).
std::atomic<int> g_livePeers{0};

// The handshake host a link that names no wss= gets. The sender defaults the same endpoint
// (native-qt/src/main.cpp:578); a receive link without `wss=` means "the app default", not "no
// server". This is the one place the empty wss is substituted: passed through, the empty URL reached
// rtc::WebSocket::open(), which throws, and the escaping throw terminated the worker (CRASH-1,
// exception code 0xC0000409).
constexpr const char *kDefaultHandshakeServer = "wss://wss.vdo.ninja:443";

std::string lowerCopy(std::string_view text)
{
    std::string lowered(text);
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lowered;
}

// VDO.Ninja offers audio codecs the receiver cannot decode yet, and libdatachannel's answer echoes
// them. RED (RFC 2198) has no depacketizer: the audio depacketizer strips only the RTP header and
// hands the payload to libopus, so a publisher that sees RED sends RED blocks libopus decodes as an
// Opus packet - loud, chopped noise. multiopus/48000/6 has no multistream decoder: the worker creates
// a single-stream 2-channel decoder, and a six-channel sender would select PT 112 and go silent.
// Answer the supported codecs only; when either decoder lands, delete the matching entry here and
// route that payload type into it.
std::string withoutUnsupportedAudioPayloads(std::string_view sdp)
{
    const std::string_view crlf = "\r\n";
    const std::string_view separator =
        sdp.find(crlf) != std::string_view::npos ? crlf : std::string_view("\n");

    std::vector<std::string> lines;
    std::size_t position = 0;
    while (position <= sdp.size()) {
        const std::size_t end = sdp.find(separator, position);
        const std::size_t length =
            end == std::string_view::npos ? sdp.size() - position : end - position;
        lines.emplace_back(sdp.substr(position, length));
        if (end == std::string_view::npos) {
            break;
        }
        position = end + separator.size();
    }
    const bool endedWithSeparator =
        sdp.size() >= separator.size() && sdp.substr(sdp.size() - separator.size()) == separator;
    if (endedWithSeparator && !lines.empty()) {
        lines.pop_back();  // the element after a trailing separator is not a line
    }

    // The payload types the answer declares as red/... in its audio section.
    std::vector<int> redPayloads;
    bool inAudio = false;
    for (const std::string &line : lines) {
        if (line.rfind("m=", 0) == 0) {
            inAudio = line.rfind("m=audio ", 0) == 0;
            continue;
        }
        if (!inAudio || line.rfind("a=rtpmap:", 0) != 0) {
            continue;
        }
        const std::size_t space = line.find(' ');
        if (space == std::string::npos) {
            continue;
        }
        const std::string encoding = lowerCopy(line.substr(space + 1));
        if (encoding.rfind("red/", 0) != 0 && encoding.rfind("multiopus/", 0) != 0) {
            continue;
        }
        try {
            redPayloads.push_back(std::stoi(line.substr(9, space - 9)));  // after "a=rtpmap:"
        } catch (const std::exception &error_) {
            // A malformed payload type is not ours to reject; leave its lines alone.
            (void)error_;
        }
    }
    if (redPayloads.empty()) {
        return std::string(sdp);
    }

    const auto isRed = [&redPayloads](int payloadType) {
        return std::find(redPayloads.begin(), redPayloads.end(), payloadType) != redPayloads.end();
    };
    const auto attributeBelongsToRed = [&isRed](const std::string &line, std::string_view prefix) {
        if (line.rfind(prefix, 0) != 0) {
            return false;
        }
        const std::size_t idStart = prefix.size();
        const std::size_t idEnd = line.find(' ', idStart);
        if (idEnd == std::string::npos) {
            return false;
        }
        try {
            return isRed(std::stoi(line.substr(idStart, idEnd - idStart)));
        } catch (const std::exception &) {
            return false;
        }
    };

    bool audio = false;
    std::vector<std::string> kept;
    kept.reserve(lines.size());
    for (const std::string &line : lines) {
        if (line.rfind("m=", 0) == 0) {
            audio = line.rfind("m=audio ", 0) == 0;
        }
        if (audio && line.rfind("m=audio ", 0) == 0) {
            // Drop only the RED payload tokens: the first three tokens are m=audio, port, protocol.
            std::vector<std::string> tokens;
            std::size_t tokenStart = 0;
            while (tokenStart <= line.size()) {
                const std::size_t tokenEnd = line.find(' ', tokenStart);
                const std::size_t tokenLength =
                    tokenEnd == std::string::npos ? line.size() - tokenStart : tokenEnd - tokenStart;
                tokens.push_back(line.substr(tokenStart, tokenLength));
                if (tokenEnd == std::string::npos) {
                    break;
                }
                tokenStart = tokenEnd + 1;
            }
            std::string rewritten;
            int keptFormats = 0;
            for (std::size_t i = 0; i < tokens.size(); ++i) {
                bool keep = true;
                if (i >= 3) {
                    try {
                        keep = !isRed(std::stoi(tokens[i]));
                    } catch (const std::exception &) {
                        keep = true;
                    }
                    if (keep) {
                        ++keptFormats;
                    }
                }
                if (!keep) {
                    continue;
                }
                if (!rewritten.empty()) {
                    rewritten += ' ';
                }
                rewritten += tokens[i];
            }
            // Never emit an invalid m=audio line with zero <fmt> tokens.
            kept.push_back(keptFormats > 0 ? rewritten : line);
            continue;
        }
        if (audio && (attributeBelongsToRed(line, "a=rtpmap:") ||
                      attributeBelongsToRed(line, "a=fmtp:") ||
                      attributeBelongsToRed(line, "a=rtcp-fb:"))) {
            continue;
        }
        kept.push_back(line);
    }

    std::string rewritten;
    for (std::size_t i = 0; i < kept.size(); ++i) {
        if (i != 0) {
            rewritten += separator;
        }
        rewritten += kept[i];
    }
    if (endedWithSeparator) {
        rewritten += separator;
    }
    return rewritten;
}

}  // namespace

// The production signalling port, declared in the header so the properties below can be pinned
// without a socket: the app's single websocket client, wrapped so the session's sequence is testable.

VdoSignalingPort::VdoSignalingPort() : signaling_(std::make_unique<signaling::VdoSignaling>())
{
    // The client calls these from the WebSocket thread. Each one translates its event through the
    // copy-then-invoke dispatch below, never straight into the session (review 02#4).
    signaling_->onConnected([this] { dispatchConnected(); });
    signaling_->onError([this](const std::string &reason) { dispatchError(reason); });
    signaling_->onOffer([this](const signaling::SignalOffer &offer) {
        dispatchOffer(offer.uuid, offer.session, offer.sdp);
    });
    signaling_->onCandidate([this](const signaling::SignalCandidate &candidate) {
        dispatchCandidate(candidate.uuid, candidate.session, candidate.candidate, candidate.mid,
                          candidate.mlineIndex);
    });
}

// Out of line because destroying the client needs its complete type. callbacks_ is declared before
// signaling_, so the default order tears the client down first: that teardown is what waits for a
// callback already admitted on the WebSocket thread, and it has to finish while the table is alive
// (review 02#4).
VdoSignalingPort::~VdoSignalingPort() = default;

void VdoSignalingPort::setCallbacks(Callbacks callbacks)
{
    std::lock_guard<std::mutex> lock(callbacksMutex_);
    callbacks_ = std::move(callbacks);
}

// One dispatch shape for every event: copy the slot under the mutex, invoke the copy unlocked.
// Invoking under the mutex would park the session thread (or itself) behind a running callback, and
// reading the slot without the copy races the replacement setCallbacks() makes.
void VdoSignalingPort::dispatchConnected()
{
    std::function<void()> callback;
    {
        std::lock_guard<std::mutex> lock(callbacksMutex_);
        callback = callbacks_.onConnected;
    }
    if (callback) {
        callback();
    }
}

void VdoSignalingPort::dispatchError(const std::string &reason)
{
    std::function<void(const std::string &)> callback;
    {
        std::lock_guard<std::mutex> lock(callbacksMutex_);
        callback = callbacks_.onError;
    }
    if (callback) {
        callback(reason);
    }
}

void VdoSignalingPort::dispatchOffer(const std::string &uuid, const std::string &session,
                                     const std::string &sdp)
{
    std::function<void(const std::string &, const std::string &, const std::string &)> callback;
    {
        std::lock_guard<std::mutex> lock(callbacksMutex_);
        callback = callbacks_.onOffer;
    }
    if (callback) {
        callback(uuid, session, sdp);
    }
}

void VdoSignalingPort::dispatchCandidate(const std::string &uuid, const std::string &session,
                                         const std::string &candidate, const std::string &mid,
                                         int mline)
{
    std::function<void(const std::string &, const std::string &, const std::string &,
                       const std::string &, int)>
        callback;
    {
        std::lock_guard<std::mutex> lock(callbacksMutex_);
        callback = callbacks_.onCandidate;
    }
    if (callback) {
        callback(uuid, session, candidate, mid, mline);
    }
}

void VdoSignalingPort::deliverConnectedForTesting()
{
    dispatchConnected();
}

void VdoSignalingPort::deliverErrorForTesting(const std::string &reason)
{
    dispatchError(reason);
}

void VdoSignalingPort::deliverOfferForTesting(const std::string &uuid, const std::string &session,
                                              const std::string &sdp)
{
    dispatchOffer(uuid, session, sdp);
}

void VdoSignalingPort::deliverCandidateForTesting(const std::string &uuid, const std::string &session,
                                                  const std::string &candidate,
                                                  const std::string &mid, int mline)
{
    dispatchCandidate(uuid, session, candidate, mid, mline);
}

bool VdoSignalingPort::callbacksOutliveClientForTesting() const
{
    return reinterpret_cast<std::uintptr_t>(&callbacks_) <
           reinterpret_cast<std::uintptr_t>(&signaling_);
}

bool VdoSignalingPort::connect(const std::string &server)
{
    const std::function<bool()> neverCancel = [] { return false; };
    return signaling_->connect(server, neverCancel);
}

void VdoSignalingPort::disconnect()
{
    signaling_->disconnect();
}

void VdoSignalingPort::configureCredentials(const ViewerConfig &config)
{
    // Applied before any id is derived, and independently of joinRoom(): a solo stream link has no
    // room to join but still needs the salted play id. The candidate type is a viewer concern: ICE
    // travels viewer->publisher as "remote" and publisher->viewer as "local" (spec 5).
    signaling_->setSalt(config.salt);
    signaling_->setPassword(config.password);
    if (config.passwordDisabled) {
        signaling_->disableEncryption();
    }
    signaling_->setCandidateType("remote");
}

bool VdoSignalingPort::joinRoom(const ViewerConfig &config)
{
    signaling::RoomConfig room;
    room.room = config.room;
    room.password = config.password;
    room.streamId = config.streamId;
    room.salt = config.salt;
    room.encryptionDisabled = config.passwordDisabled;
    return signaling_->joinRoom(room);
}

bool VdoSignalingPort::requestStream(const std::string &streamId)
{
    return signaling_->requestStream(streamId);
}

bool VdoSignalingPort::sendAnswer(const std::string &uuid, const std::string &session,
                                  const std::string &sdp)
{
    signaling::SignalAnswer answer;
    answer.uuid = uuid;
    answer.session = session;
    answer.sdp = sdp;
    return signaling_->sendAnswer(answer);
}

bool VdoSignalingPort::sendCandidate(const std::string &uuid, const std::string &session,
                                     const std::string &candidate, const std::string &mid, int mline)
{
    signaling::SignalCandidate message;
    message.uuid = uuid;
    message.session = session;
    message.candidate = candidate;
    message.mid = mid;
    message.mlineIndex = mline;
    return signaling_->sendCandidate(message);
}

std::string VdoSignalingPort::plannedPlayId(const std::string &streamId) const
{
    return signaling_->plannedPlayStreamId(streamId);
}

const char *viewerCodecName(ViewerCodec codec)
{
    switch (codec) {
    case ViewerCodec::H264: return "H.264";
    case ViewerCodec::H265: return "HEVC";
    case ViewerCodec::AV1: return "AV1";
    case ViewerCodec::None: break;
    }
    return "none";
}

ViewerCodec viewerCodecFromMimeType(std::string_view mimeType)
{
    const std::string lowered = lowerCopy(mimeType);
    if (lowered == "h264") {
        return ViewerCodec::H264;
    }
    if (lowered == "h265" || lowered == "hevc") {
        return ViewerCodec::H265;
    }
    if (lowered == "av1") {
        return ViewerCodec::AV1;
    }
    return ViewerCodec::None;
}

std::optional<ReceiveCodec> receiveCodecFor(ViewerCodec codec)
{
    switch (codec) {
    case ViewerCodec::H264: return ReceiveCodec::H264;
    case ViewerCodec::H265: return ReceiveCodec::H265;
    case ViewerCodec::AV1: return ReceiveCodec::AV1;
    case ViewerCodec::None:
        return std::nullopt;
    }
    return std::nullopt;
}

OfferVideoCodecInfo offerVideoCodecFromSdp(std::string_view sdp)
{
    auto parsePayloadInt = [](std::string_view token) -> int {
        if (token.empty()) {
            return -1;
        }
        int val = 0;
        for (char ch : token) {
            if (!std::isdigit(static_cast<unsigned char>(ch))) {
                return -1;
            }
            val = val * 10 + (ch - '0');
            if (val > 127) {
                return -1;
            }
        }
        return val;
    };

    auto parseAptParam = [&](std::string_view params) -> int {
        std::size_t p = 0;
        while (p < params.size()) {
            while (p < params.size() && (params[p] == ' ' || params[p] == ';')) {
                ++p;
            }
            std::size_t end = params.find(';', p);
            std::string_view part =
                params.substr(p, end == std::string_view::npos ? std::string_view::npos : end - p);
            while (!part.empty() && part.back() == ' ') {
                part.remove_suffix(1);
            }
            if (part.starts_with("apt=")) {
                return parsePayloadInt(part.substr(4));
            }
            if (end == std::string_view::npos) {
                break;
            }
            p = end + 1;
        }
        return -1;
    };

    OfferVideoCodecInfo info;
    std::vector<int> rtxPts;
    std::vector<std::pair<int, int>> fmtpApt;

    std::size_t start = 0;
    bool inVideo = false;
    bool visitedActiveVideo = false;
    while (start <= sdp.size()) {
        const std::size_t end = sdp.find('\n', start);
        std::string_view line =
            sdp.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (line.starts_with("m=")) {
            if (!visitedActiveVideo && line.starts_with("m=video ")) {
                const std::string_view after = line.substr(8);
                const std::size_t sp = after.find(' ');
                const std::string_view port =
                    after.substr(0, sp == std::string_view::npos ? after.size() : sp);
                inVideo = !port.empty() && port != "0";
                visitedActiveVideo = inVideo;
            } else {
                inVideo = false;
            }
        } else if (inVideo && line.starts_with("a=rtpmap:")) {
            const std::string_view rest = line.substr(9);
            const std::size_t space = rest.find(' ');
            const std::size_t slash = rest.find('/');
            if (space != std::string_view::npos && slash != std::string_view::npos && slash > space) {
                const int pt = parsePayloadInt(rest.substr(0, space));
                const std::string_view encoding = rest.substr(space + 1, slash - space - 1);
                if (pt >= 0) {
                    if (lowerCopy(encoding) == "rtx") {
                        rtxPts.push_back(pt);
                    } else if (info.codec == ViewerCodec::None) {
                        const ViewerCodec codec = viewerCodecFromMimeType(encoding);
                        if (codec != ViewerCodec::None) {
                            info.codec = codec;
                            info.mediaPayloadType = pt;
                        }
                    }
                }
            }
        } else if (inVideo && line.starts_with("a=fmtp:")) {
            const std::string_view rest = line.substr(7);
            const std::size_t space = rest.find(' ');
            if (space != std::string_view::npos) {
                const int pt = parsePayloadInt(rest.substr(0, space));
                const int apt = parseAptParam(rest.substr(space + 1));
                if (pt >= 0 && apt >= 0) {
                    fmtpApt.emplace_back(pt, apt);
                }
            }
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }

    if (info.codec != ViewerCodec::None && info.mediaPayloadType >= 0) {
        for (int rtxPt : rtxPts) {
            for (const auto &entry : fmtpApt) {
                if (entry.first == rtxPt && entry.second == info.mediaPayloadType) {
                    info.rtxPayloadType = rtxPt;
                    return info;
                }
            }
        }
    }
    return info;
}

ViewerCodec viewerCodecFromSdp(std::string_view sdp)
{
    return offerVideoCodecFromSdp(sdp).codec;
}

bool isViewerCodecAllowed(ViewerCodec codec, const std::vector<std::string> &allowedVideoCodecs)
{
    if (codec == ViewerCodec::None) {
        return false;
    }
    if (allowedVideoCodecs.empty()) {
        return true;
    }
    auto canonical = [](std::string_view token) -> std::string {
        std::string lower;
        lower.reserve(token.size());
        for (unsigned char ch : token) {
            if (ch == '.') {
                continue;
            }
            lower.push_back(static_cast<char>(std::tolower(ch)));
        }
        if (lower == "hevc" || lower == "h265") {
            return "H265";
        }
        if (lower == "h264" || lower == "avc") {
            return "H264";
        }
        if (lower == "av1") {
            return "AV1";
        }
        return {};
    };
    std::string target;
    switch (codec) {
        case ViewerCodec::H264: target = "H264"; break;
        case ViewerCodec::H265: target = "H265"; break;
        case ViewerCodec::AV1: target = "AV1"; break;
        case ViewerCodec::None: return false;
    }
    for (const auto &item : allowedVideoCodecs) {
        if (canonical(item) == target) {
            return true;
        }
    }
    return false;
}

std::string rejectVideoMLineInSdp(const std::string &sdp)
{
    std::string out;
    out.reserve(sdp.size());
    std::size_t pos = 0;
    while (pos <= sdp.size()) {
        const std::size_t nl = sdp.find('\n', pos);
        std::string_view line(sdp.data() + pos,
                              nl == std::string::npos ? sdp.size() - pos : nl - pos);
        const bool hasCr = !line.empty() && line.back() == '\r';
        if (hasCr) {
            line.remove_suffix(1);
        }
        if (line.starts_with("m=video ")) {
            const std::size_t firstSpace = line.find(' ');
            const std::size_t secondSpace =
                firstSpace != std::string_view::npos ? line.find(' ', firstSpace + 1) : std::string_view::npos;
            if (secondSpace != std::string_view::npos) {
                out.append("m=video 0");
                out.append(line.substr(secondSpace));
            } else {
                out.append("m=video 0");
            }
        } else {
            out.append(line);
        }
        if (hasCr) {
            out.push_back('\r');
        }
        if (nl == std::string::npos) {
            break;
        }
        out.push_back('\n');
        pos = nl + 1;
        if (pos == sdp.size()) {
            break;
        }
    }
    return out;
}

ViewerTrackKind viewerTrackKind(std::string_view mediaType)
{
    const std::string lowered = lowerCopy(mediaType);
    if (lowered == "video") {
        return ViewerTrackKind::Video;
    }
    if (lowered == "audio") {
        return ViewerTrackKind::Audio;
    }
    return ViewerTrackKind::Other;
}

namespace {

// The audio m-line of an offer: its a=mid and the payload type it maps to opus/48000/2. A VDO.Ninja
// publisher always sends 48 kHz stereo Opus, and an answer that omits the audio section rejects it
// with port 0, which is exactly the silence this task removes.
struct OfferAudio {
    std::string mid;
    int opusPayloadType = -1;

    [[nodiscard]] bool usable() const { return opusPayloadType > 0; }
};

OfferAudio findOfferAudio(std::string_view sdp)
{
    OfferAudio audio;
    bool inAudio = false;
    std::size_t start = 0;
    while (start <= sdp.size()) {
        const std::size_t end = sdp.find('\n', start);
        std::string_view line =
            sdp.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (line.starts_with("m=")) {
            inAudio = line.starts_with("m=audio ");
        } else if (inAudio && line.starts_with("a=mid:")) {
            audio.mid = std::string(line.substr(6));
        } else if (inAudio && line.starts_with("a=rtpmap:")) {
            // a=rtpmap:<payload> opus/48000/2
            const std::string_view rest = line.substr(9);
            const std::size_t space = rest.find(' ');
            const std::size_t slash = rest.find('/');
            if (space != std::string_view::npos && slash != std::string_view::npos && slash > space) {
                const std::string encoding = lowerCopy(rest.substr(space + 1, slash - space - 1));
                if (encoding == "opus") {
                    try {
                        audio.opusPayloadType = std::stoi(std::string(rest.substr(0, space)));
                    } catch (const std::exception &) {
                        audio.opusPayloadType = -1;
                    }
                }
            }
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    return audio;
}

// The mids of an offer's media sections, in m-line order. A local candidate names its mid, and the
// publisher needs the index that mid sits at - the old hardcoded 0 pointed audio candidates at the
// video section (review 02#11).
std::vector<std::string> offerMids(std::string_view sdp)
{
    std::vector<std::string> mids;
    std::string pending;
    bool sawSection = false;
    std::size_t start = 0;
    while (start <= sdp.size()) {
        const std::size_t end = sdp.find('\n', start);
        std::string_view line =
            sdp.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (line.starts_with("m=")) {
            if (sawSection) {
                mids.push_back(pending);
            }
            sawSection = true;
            pending.clear();
        } else if (line.starts_with("a=mid:")) {
            pending = std::string(line.substr(6));
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    if (sawSection) {
        mids.push_back(pending);
    }
    return mids;
}

// The m-line index for a candidate's mid, or 0 when the offer never named it (a single-section offer
// still has one section, and 0 is then correct).
int mlineForMid(const std::vector<std::string> &mids, const std::string &mid)
{
    for (std::size_t index = 0; index < mids.size(); ++index) {
        if (mids[index] == mid) {
            return static_cast<int>(index);
        }
    }
    return 0;
}

}  // namespace

const char *viewerStateName(ViewerState state)
{
    switch (state) {
    case ViewerState::Idle: return "idle";
    case ViewerState::Connecting: return "connecting";
    case ViewerState::WaitingOffer: return "waiting-offer";
    case ViewerState::Live: return "live";
    case ViewerState::Closed: return "closed";
    case ViewerState::Failed: return "failed";
    }
    return "unknown";
}

std::unique_ptr<ViewerSignalingPort> makeVdoSignalingPort()
{
    return std::make_unique<VdoSignalingPort>();
}

void installViewerReceivePath(rtc::Track &track,
                              const std::function<void(rtc::Track &)> &installMediaHandler)
{
    // RTCP first: attach() chains whatever handler the track already has behind its own and
    // dispatches the chain tail first, so the RTCP session has to be that tail. Installed after the
    // media handler it would be the head and the media path would stop.
    track.setMediaHandler(std::make_shared<rtc::RtcpReceivingSession>());
    if (installMediaHandler) {
        installMediaHandler(track);
    }
}

struct ViewerSession::Impl : std::enable_shared_from_this<ViewerSession::Impl> {
    // Set once by the constructor: the weak_ptr every asynchronous callback captures.
    std::weak_ptr<Impl> self;
    ViewerSignalingPort *signaling = nullptr;
    ViewerConfig config;
    ViewerState state = ViewerState::Idle;
    std::string error;

    std::shared_ptr<rtc::PeerConnection> peer;
    std::shared_ptr<rtc::Track> track;
    std::shared_ptr<rtc::Track> audio;
    std::shared_ptr<rtc::DataChannel> channel;
    std::function<bool(std::string_view)> sender;
    std::function<void()> onVideoTrack;
    std::function<void()> onAudioTrack;
    std::string audioMid;
    int audioPayloadType = -1;

    ViewerCodec codec = ViewerCodec::None;
    int videoPayloadType = -1;
    int videoRtxPayloadType = -1;
    std::string mid;
    // The offer's m-line order, so a local candidate carries its own section index.
    std::vector<std::string> offerMidsById;
    bool channelOpen = false;
    // One capability hello per data channel (see handleAlphaMessage/sendAlphaHelloOnce).
    bool alphaHelloSent = false;
    std::string offerUuid;
    std::string offerSession;
    PackedAlphaMeta meta;
    bool acknowledged = false;
    // Highest positive generation accepted on this connection; reset when a new offer replaces the
    // peer. Zero-generation legacy announcements do not advance it.
    int lastPositiveAlphaGeneration = 0;
    // Incremented whenever handleOffer() commits a replacement peer. An announcement still inside
    // sendText(ack) from the old peer must not commit its generation or ack onto the new one.
    std::uint64_t offerEpoch = 0;
    // Monotonic over the session's lifetime: handleOffer() replaces peer announcement state but must
    // not reset this, or a same-session re-offer could reuse a revision a worker already applied.
    std::uint64_t alphaAnnouncementRevision = 0;
    mutable std::mutex mutex;
    // Serializes the announcement check -> ack -> commit sequence so duplicate messages cannot race.
    std::mutex alphaMutex;
    // Serializes outbound calls into the caller-owned `signaling` port with stop(), so stop()
    // never returns while an async callback is still dereferencing `signaling`.
    // Lock order: signalingCallMutex -> mutex.
    std::mutex signalingCallMutex;

    [[nodiscard]] std::string lastErrorText() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return error;
    }

    void fail(std::string reason)
    {
        ++g_callbackEntries;
        std::lock_guard<std::mutex> lock(mutex);
        if (state != ViewerState::Closed) {
            state = ViewerState::Failed;
            error = std::move(reason);
        }
    }


    // One place that decides a local candidate's m-line index, so the real gather and the test seam
    // cannot disagree: the index is the mid's position in the offer, never a constant (review 02#11).
    void sendLocalCandidate(const std::string &midText, const std::string &candidateText)
    {
        ++g_callbackEntries;
        std::lock_guard<std::mutex> callLock(signalingCallMutex);
        std::string uuidCopy;
        std::string sessionCopy;
        int index = 0;
        ViewerSignalingPort *port = nullptr;
        {
            std::lock_guard<std::mutex> guard(mutex);
            if (state == ViewerState::Closed || signaling == nullptr) {
                return;
            }
            uuidCopy = offerUuid;
            sessionCopy = offerSession;
            index = mlineForMid(offerMidsById, midText);
            port = signaling;
        }
        if (port != nullptr) {
            port->sendCandidate(uuidCopy, sessionCopy, candidateText, midText, index);
        }
    }

    // The alpha handshake, reached from the data-channel callback through the weak_ptr and from the
    // public forwarding method. One implementation, so both paths agree.
    std::string handleAlphaMessage(std::string_view text)
    {
        std::string midCopy;
        std::uint64_t epoch = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (state == ViewerState::Closed) {
                return {};
            }
            midCopy = mid;
            epoch = offerEpoch;
        }
        const auto parsed = parsePackedAlpha(text, midCopy);
        if (!parsed.has_value()) {
            return {};
        }
        if (parsed->kind == PackedAlphaKind::Send) {
            const int generation = parsed->meta.gen;
            if (generation < 0) {
                return {};
            }
            std::lock_guard<std::mutex> alphaLock(alphaMutex);
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (state == ViewerState::Closed || offerEpoch != epoch) {
                    return {};
                }
                // Positive generations must advance. Zero is the legacy form and is still accepted
                // until a positive-generation peer has been seen; after that zero is a downgrade.
                if (lastPositiveAlphaGeneration > 0 &&
                    generation <= lastPositiveAlphaGeneration) {
                    return {};
                }
                // Parse-and-store happens before the ack: an announcement that was received but not
                // acknowledged is visible as metadata, while only ack success advances the replay
                // generation and sets acknowledged.
                meta = parsed->meta;
            }
            // Echo the token that arrived: our own namespace for a Spout Put publisher, VDO.Ninja's for
            // a publisher that still speaks it (accepted on receive so cross-publisher peers work).
            std::string ack = encodePackedAlphaAck(parsed->mid, parsed->token, generation);
            if (!sendText(ack)) {
                return {};
            }
            // Acknowledged only once the ack actually left: an ack that never arrived grants nothing.
            // The offer epoch may have advanced during sendText (a replacement offer committed), in
            // which case this acknowledgement belongs to the old peer and must not touch the new one.
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (state == ViewerState::Closed || offerEpoch != epoch) {
                    return {};
                }
                if (generation > 0) {
                    lastPositiveAlphaGeneration = generation;
                }
                acknowledged = true;
                ++alphaAnnouncementRevision;
            }
            return ack;
        }
        return {};
    }

    // One capability hello per data channel. The publisher announces packed-sbs only to a peer that
    // asked, which is what keeps a VDO.Ninja browser peer from preparing its alpha renderer (t29/t30).
    bool sendAlphaHelloOnce()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (alphaHelloSent || state == ViewerState::Closed) {
                return false;
            }
            alphaHelloSent = true;
        }
        const std::string hello = encodePackedAlphaHello();
        if (!sendText(hello)) {
            // A hello that never left must not suppress the next attempt: a channel open can race the
            // moment the send becomes possible.
            std::lock_guard<std::mutex> lock(mutex);
            alphaHelloSent = false;
            return false;
        }
        return true;
    }

    bool sendText(std::string_view text)
    {
        std::function<bool(std::string_view)> senderCopy;
        std::shared_ptr<rtc::DataChannel> channelCopy;
        {
            std::lock_guard<std::mutex> lock(mutex);
            senderCopy = sender;
            channelCopy = channel;
        }
        if (senderCopy) {
            return senderCopy(text);
        }
        if (!channelCopy || !channelCopy->isOpen()) {
            return false;
        }
        try {
            return channelCopy->send(std::string(text));
        } catch (const std::exception &) {
            return false;
        }
    }

    void handleOffer(const std::string &uuid, const std::string &session, const std::string &sdp)
    {
        ++g_callbackEntries;
        // Three phases, because the mutex is NOT recursive: parse and validate, run WebRTC unlocked,
        // commit. libdatachannel calls onTrack() synchronously from inside setRemoteDescription(), so
        // holding the mutex across that call makes onTrack throw resource_deadlock_would_occur, which
        // libdatachannel swallows: the tracks were never retained, audioTrack() stayed null,
        // mTracksBySsrc stayed empty and every RTP packet was dropped.
        const OfferVideoCodecInfo offerVideo = offerVideoCodecFromSdp(sdp);
        const ViewerCodec offered = offerVideo.codec;
        if (offered == ViewerCodec::None) {
            std::lock_guard<std::mutex> lock(mutex);
            if (state != ViewerState::Closed) {
                state = ViewerState::Failed;
                error = "the stream offers no H.264, HEVC or AV1 video";
            }
            return;
        }
        const OfferAudio offerAudio = findOfferAudio(sdp);
        // The m-line index of every mid the offer declares, so a local candidate carries the index of
        // its own section instead of a hardcoded 0 (review 02#11).
        const std::vector<std::string> mids = offerMids(sdp);
        const std::string videoMidValue = findVideoMid(sdp).value_or(std::string());
        std::vector<std::string> allowedCodecsCopy;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (state == ViewerState::Closed) {
                return;
            }
            allowedCodecsCopy = config.allowedVideoCodecs;
        }
        if (!isViewerCodecAllowed(offered, allowedCodecsCopy)) {
            rtc::Configuration rejectCfg;
            if (config.iceServers.empty()) {
                rejectCfg.iceServers.emplace_back("stun:stun.l.google.com:19302");
            } else {
                for (const std::string &uri : config.iceServers) {
                    rejectCfg.iceServers.emplace_back(uri);
                }
            }
            rejectCfg.disableAutoNegotiation = true;
            std::string answerSdp;
            std::shared_ptr<rtc::PeerConnection> tempPeer;
            try {
                tempPeer = std::make_shared<rtc::PeerConnection>(rejectCfg);
                ++g_livePeers;
                tempPeer->setRemoteDescription(rtc::Description(sdp, rtc::Description::Type::Offer));
                tempPeer->setLocalDescription(rtc::Description::Type::Answer);
                if (const auto local = tempPeer->localDescription()) {
                    answerSdp = rejectVideoMLineInSdp(withoutUnsupportedAudioPayloads(std::string(*local)));
                }
            } catch (const std::exception &) {
                answerSdp = rejectVideoMLineInSdp(sdp);
            }
            if (tempPeer) {
                try {
                    tempPeer->close();
                } catch (const std::exception &error_) {
                    (void)error_;
                }
                --g_livePeers;
            }
            if (answerSdp.empty()) {
                answerSdp = rejectVideoMLineInSdp(sdp);
            }
            bool sent = false;
            {
                std::lock_guard<std::mutex> callLock(signalingCallMutex);
                ViewerSignalingPort *port = nullptr;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (state == ViewerState::Closed) {
                        return;
                    }
                    state = ViewerState::WaitingOffer;
                    port = signaling;
                }
                sent = port != nullptr && port->sendAnswer(uuid, session, answerSdp);
            }
            if (!sent) {
                std::lock_guard<std::mutex> lock(mutex);
                if (state != ViewerState::Closed) {
                    state = ViewerState::Failed;
                    error = "could not send codec-rejection SDP answer to publisher";
                }
            }
            return;
        }

        rtc::Configuration configuration;
        std::shared_ptr<rtc::PeerConnection> next;
        try {
            // The link's own ICE servers when it named any, otherwise the app default. A TURN-only
            // link that found Google STUN here could not gather a relay at all (review 02#11).
            if (config.iceServers.empty()) {
                configuration.iceServers.emplace_back("stun:stun.l.google.com:19302");
            } else {
                for (const std::string &uri : config.iceServers) {
                    configuration.iceServers.emplace_back(uri);
                }
            }
            // The viewer answers explicitly; with auto-negotiation on libdatachannel answers inside
            // setRemoteDescription and our own answer then throws.
            configuration.disableAutoNegotiation = true;
            next = std::make_shared<rtc::PeerConnection>(configuration);
            ++g_livePeers;
        } catch (const std::exception &ex) {
            std::lock_guard<std::mutex> lock(mutex);
            if (state != ViewerState::Closed) {
                state = ViewerState::Failed;
                error = ex.what();
            }
            return;
        }

        // Every callback below holds only a weak_ptr: a callback that runs after the session is gone
        // must find an expired owner and return, not touch freed memory (review 02#9).
        const std::weak_ptr<Impl> weak = weak_from_this();
        next->onTrack([weak](const std::shared_ptr<rtc::Track> &incoming) {
            const auto self = weak.lock();
            if (!self || !incoming) {
                return;
            }
            // Retain the track libdatachannel hands us. It is the object the connection itself tracks,
            // so the SSRC cache fills and the answer keeps a live section; addTrack()ing one
            // afterwards created a second track for the same mid and duplicated mTrackLines, which
            // made dispatchMedia drop every packet.
            std::function<void()> callback;
            {
                std::lock_guard<std::mutex> guard(self->mutex);
                if (self->state == ViewerState::Closed) {
                    return;
                }
                switch (viewerTrackKind(incoming->description().type())) {
                    case ViewerTrackKind::Audio:
                        self->audio = incoming;
                        callback = self->onAudioTrack;
                        break;
                    case ViewerTrackKind::Video:
                        self->track = incoming;
                        self->state = ViewerState::Live;
                        callback = self->onVideoTrack;
                        break;
                    case ViewerTrackKind::Other:
                        return;
                }
            }
            if (callback) {
                callback();
            }
        });
        next->onLocalCandidate([weak](const rtc::Candidate &candidate) {
            const auto self = weak.lock();
            if (!self) {
                return;
            }
            self->sendLocalCandidate(candidate.mid(), candidate.candidate());
        });
        next->onDataChannel([weak](const std::shared_ptr<rtc::DataChannel> &incoming) {
            const auto self = weak.lock();
            if (!self || !incoming) {
                return;
            }
            // Handlers registered outside the mutex: they lock it when they run, and they hold the
            // weak_ptr rather than the channel, so a channel outliving the session is inert.
            incoming->onOpen([weak] {
                const auto locked = weak.lock();
                if (!locked) {
                    return;
                }
                {
                    std::lock_guard<std::mutex> guard(locked->mutex);
                    locked->channelOpen = true;
                }
                // Ask for packed-sbs only now that the channel is usable. Sent outside the lock:
                // sendAlphaHelloOnce takes it and then calls the channel.
                locked->sendAlphaHelloOnce();
            });
            incoming->onMessage([weak](rtc::message_variant data) {
                const auto locked = weak.lock();
                if (!locked) {
                    return;
                }
                if (const auto *text = std::get_if<std::string>(&data)) {
                    locked->handleAlphaMessage(*text);
                }
            });
            {
                std::lock_guard<std::mutex> guard(self->mutex);
                if (self->state == ViewerState::Closed) {
                    return;
                }
                self->channel = incoming;
            }
        });
        std::shared_ptr<rtc::PeerConnection> previousPeer;
        std::shared_ptr<rtc::DataChannel> previousChannel;
        bool closedBeforeCommit = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (state == ViewerState::Closed) {
                closedBeforeCommit = true;
            } else {
                previousPeer = std::move(peer);
                previousChannel = std::move(channel);
                peer = next;
                // Commit offer metadata atomically with the replacement peer and reset data-channel /
                // packed-alpha state so a renegotiated or ICE-restarted peer re-sends alpha_hello.
                codec = offered;
                videoPayloadType = offerVideo.mediaPayloadType;
                videoRtxPayloadType = offerVideo.rtxPayloadType;
                mid = videoMidValue;
                audioMid = offerAudio.mid;
                audioPayloadType = offerAudio.opusPayloadType;
                offerUuid = uuid;
                offerSession = session;
                offerMidsById = mids;
                channelOpen = false;
                alphaHelloSent = false;
                acknowledged = false;
                meta = {};
                lastPositiveAlphaGeneration = 0;
                ++offerEpoch;
            }
        }
        auto teardownPeer = [](const std::shared_ptr<rtc::PeerConnection> &target) {
            if (!target) {
                return;
            }
            target->onTrack(nullptr);
            target->onLocalCandidate(nullptr);
            target->onDataChannel(nullptr);
            try {
                target->close();
            } catch (const std::exception &error_) {
                (void)error_;
            }
            --g_livePeers;
        };
        if (closedBeforeCommit) {
            teardownPeer(next);
            return;
        }
        if (previousChannel) {
            previousChannel->onOpen(nullptr);
            previousChannel->onMessage(nullptr);
            try {
                previousChannel->close();
            } catch (const std::exception &error_) {
                (void)error_;
            }
            previousChannel.reset();
        }
        teardownPeer(previousPeer);
        previousPeer.reset();

        // Unlocked from here: setRemoteDescription synchronously invokes onTrack, which locks.
        std::string answerSdp;
        std::string failure;
        try {
            next->setRemoteDescription(rtc::Description(sdp, rtc::Description::Type::Offer));
            next->setLocalDescription(rtc::Description::Type::Answer);
        } catch (const std::exception &error_) {
            failure = std::string("the viewer peer connection rejected the offer: ") + error_.what();
        }
        if (failure.empty()) {
            const auto local = next->localDescription();
            if (!local.has_value()) {
                failure = "no answer SDP was produced";
            } else {
                answerSdp = withoutUnsupportedAudioPayloads(std::string(*local));
            }
        }
        if (!failure.empty()) {
            bool tearDown = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (state != ViewerState::Closed) {
                    state = ViewerState::Failed;
                    error = failure;
                }
                // The peer was committed before the offer was applied. If stop() has not already
                // taken it, this path still owns it: close it here or it outlives the failed offer
                // and the live-peer count never comes back down.
                if (peer == next) {
                    peer.reset();
                    track.reset();
                    audio.reset();
                    tearDown = true;
                }
            }
            if (tearDown) {
                teardownPeer(next);
            }
            return;
        }
        bool answerSent = false;
        {
            std::lock_guard<std::mutex> callLock(signalingCallMutex);
            ViewerSignalingPort *port = nullptr;
            {
                // Never overwrite Live or Closed: onTrack may have promoted the session, or stop() may
                // have closed it while the answer was being built.
                std::lock_guard<std::mutex> lock(mutex);
                if (state == ViewerState::Closed) {
                    return;
                }
                if (state != ViewerState::Live) {
                    state = ViewerState::WaitingOffer;
                }
                port = signaling;
            }
            answerSent = port != nullptr && port->sendAnswer(uuid, session, answerSdp);
        }
        if (!answerSent) {
            std::lock_guard<std::mutex> lock(mutex);
            if (state != ViewerState::Closed) {
                state = ViewerState::Failed;
                error = "the answer could not be sent to the publisher";
            }
        }
    }
};


ViewerSession::ViewerSession(ViewerSignalingPort *signaling, ViewerConfig config)
    : d_(std::make_shared<Impl>())
{
    d_->self = d_;
    d_->signaling = signaling;
    d_->config = std::move(config);
}

ViewerSession::~ViewerSession() { stop(); }

bool ViewerSession::start(std::string *error)
{
    const auto failStart = [this, error](std::string reason) {
        d_->fail(std::move(reason));
        if (error != nullptr) {
            *error = d_->lastErrorText();
        }
        return false;
    };

    // Serialize the whole handshake with stop() and the outbound callbacks. stop() sets
    // d_->signaling to nullptr and disconnects the caller-owned port before it returns, so start()
    // must not be part way through a call on that port when stop() runs. The port is copied once
    // here and used unlocked below; the owner may destroy it only after stop() returns, and stop()
    // now waits for this handshake.
    std::lock_guard<std::mutex> callLock(d_->signalingCallMutex);
    ViewerSignalingPort *port = nullptr;
    {
        std::lock_guard<std::mutex> lock(d_->mutex);
        if (d_->state == ViewerState::Closed) {
            if (error != nullptr) {
                *error = "the session was stopped";
            }
            return false;
        }
        port = d_->signaling;
    }
    if (port == nullptr) {
        return failStart("no signalling port");
    }
    if (d_->config.streamId.empty()) {
        return failStart("no stream id to play");
    }

    {
        std::lock_guard<std::mutex> lock(d_->mutex);
        d_->state = ViewerState::Connecting;
        d_->error.clear();
    }
    // Every one of these holds a weak_ptr: the signalling thread can deliver a queued event after the
    // session is gone, and it must find an expired owner instead of dereferencing a freed Impl
    // (review 02#9). The port is also told to forget us in stop().
    const std::weak_ptr<Impl> weak = d_->self;
    port->setCallbacks(ViewerSignalingPort::Callbacks{
        [weak] {
            const auto self = weak.lock();
            if (!self) {
                return;
            }
            std::lock_guard<std::mutex> lock(self->mutex);
            if (self->state == ViewerState::Connecting) {
                self->state = ViewerState::WaitingOffer;
            }
        },
        [weak](const std::string &reason) {
            const auto self = weak.lock();
            if (!self) {
                return;
            }
            self->fail(reason.empty() ? "signalling error" : reason);
        },
        [weak](const std::string &uuid, const std::string &session, const std::string &sdp) {
            const auto self = weak.lock();
            if (!self) {
                return;
            }
            self->handleOffer(uuid, session, sdp);
        },
        [weak](const std::string &uuid, const std::string &session, const std::string &candidate,
               const std::string &mid, int mline) {
            const auto self = weak.lock();
            if (!self) {
                return;
            }
            std::shared_ptr<rtc::PeerConnection> peer;
            {
                std::lock_guard<std::mutex> lock(self->mutex);
                if (!uuid.empty() && !self->offerUuid.empty() && uuid != self->offerUuid) {
                    return;
                }
                if (!session.empty() && !self->offerSession.empty() &&
                    session != self->offerSession) {
                    return;
                }
                peer = self->peer;
            }
            if (!peer) {
                return;
            }
            try {
                peer->addRemoteCandidate(rtc::Candidate(candidate, mid));
            } catch (const std::exception &error_) {
                // A malformed candidate costs that candidate, not the session. The catch is here so one
                // bad line from the publisher cannot abort the whole session.
                (void)error_;
            }
            (void)mline;
        }});

    // One point of substitution: a link with no wss= parameter leaves config.wss empty, which means the
    // app default endpoint, never an empty URL. A wss the link names is passed through unchanged.
    const std::string handshakeServer =
        d_->config.wss.empty() ? std::string(kDefaultHandshakeServer) : d_->config.wss;
    bool serverReached = false;
    try {
        serverReached = port->connect(handshakeServer);
    } catch (const std::exception &failure) {
        // A throw out of the signalling client costs this card, never the worker process: the library's
        // socket open() throws on a URL it refuses, and an escaping throw called std::terminate
        // (CRASH-1). The reason travels back as the card's failure text.
        return failStart(std::string("the signalling client refused the connection: ") + failure.what());
    } catch (...) {
        return failStart("the signalling client refused the connection");
    }
    if (!serverReached) {
        return failStart("the signalling server could not be reached");
    }
    // Credentials first: the play id is salted with them whether or not there is a room. A solo
    // stream link (no room) must not attempt a join at all - VdoSignaling::joinRoom() refuses an empty
    // room id, so an unconditional join failed every non-room link.
    port->configureCredentials(d_->config);
    if (!d_->config.room.empty() && !port->joinRoom(d_->config)) {
        return failStart("the room could not be joined (check the password and salt)");
    }
    if (!port->requestStream(d_->config.streamId)) {
        return failStart("the play request was refused by the signalling server");
    }
    {
        // Connected, joined and playing: the next event that matters is the publisher's offer.
        std::lock_guard<std::mutex> lock(d_->mutex);
        if (d_->state == ViewerState::Closed) {
            // stop() ran while the handshake was in flight. It is waiting on the call lock this
            // function holds, so report the stop instead of claiming a session that is gone.
            if (error != nullptr) {
                *error = "the session was stopped";
            }
            return false;
        }
        if (d_->state == ViewerState::Connecting) {
            d_->state = ViewerState::WaitingOffer;
        }
    }
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

void ViewerSession::stop()
{
    std::shared_ptr<rtc::DataChannel> channel;
    std::shared_ptr<rtc::PeerConnection> peer;
    ViewerSignalingPort *port = nullptr;
    bool started = false;
    {
        std::lock_guard<std::mutex> lock(d_->mutex);
        if (d_->state == ViewerState::Closed) {
            return;
        }
        // Only a session that actually connected may talk to the server on the way out.
        started = d_->state != ViewerState::Idle;
        port = d_->signaling;
        d_->signaling = nullptr;
        d_->onVideoTrack = nullptr;
        d_->onAudioTrack = nullptr;
        channel = std::move(d_->channel);
        peer = std::move(d_->peer);
        d_->track.reset();
        d_->audio.reset();
        d_->channel.reset();
        d_->state = ViewerState::Closed;
    }
    // Detach every callback before tearing the transports down. The weak_ptr captures already make a
    // late callback a no-op, but a detached handler does not even get that far - and the signalling
    // port is the one object that outlives the session, so it must forget us explicitly (review 02#9).
    if (port != nullptr) {
        port->setCallbacks({});
    }
    if (channel) {
        channel->onOpen(nullptr);
        channel->onMessage(nullptr);
    }
    if (peer) {
        peer->onTrack(nullptr);
        peer->onLocalCandidate(nullptr);
        peer->onDataChannel(nullptr);
    }
    // Closing a transport that is already gone may throw; the session is stopping either way, and the
    // state is already Closed, so the exception carries no information worth propagating.
    if (channel) {
        try {
            channel->close();
        } catch (const std::exception &error_) {
            (void)error_;
        }
    }
    if (peer) {
        try {
            peer->close();
        } catch (const std::exception &error_) {
            (void)error_;
        }
        --g_livePeers;
    }
    // Wait for any in-flight sendCandidate/sendAnswer call on `port` to finish before disconnecting
    // and returning so the caller can safely destroy `signaling` right after stop().
    {
        std::lock_guard<std::mutex> callLock(d_->signalingCallMutex);
        if (started && port != nullptr) {
            port->disconnect();
        }
    }
}

ViewerState ViewerSession::state() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->state;
}

std::string ViewerSession::lastError() const { return d_->lastErrorText(); }

ViewerCodec ViewerSession::codec() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->codec;
}

int ViewerSession::videoPayloadType() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->videoPayloadType;
}

int ViewerSession::videoRtxPayloadType() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->videoRtxPayloadType;
}

std::optional<int> ViewerSession::roundTripTimeMs() const
{
    std::shared_ptr<rtc::PeerConnection> peer;
    {
        std::lock_guard<std::mutex> lock(d_->mutex);
        peer = d_->peer;
    }
    if (!peer) {
        return std::nullopt;
    }
    try {
        const auto rtt = peer->rtt();
        if (!rtt.has_value()) {
            return std::nullopt;
        }
        const auto count = rtt->count();
        if (count > 0 && count <= 5000) {
            return static_cast<int>(count);
        }
    } catch (...) {
    }
    return std::nullopt;
}

std::shared_ptr<rtc::Track> ViewerSession::videoTrack() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->track;
}

std::shared_ptr<rtc::Track> ViewerSession::audioTrack() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->audio;
}

std::string ViewerSession::audioMid() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->audioMid;
}

int ViewerSession::audioPayloadType() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->audioPayloadType;
}

std::string ViewerSession::videoMid() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->mid;
}

bool ViewerSession::alphaAcknowledged() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->acknowledged;
}

PackedAlphaMeta ViewerSession::alphaMeta() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->meta;
}

std::uint64_t ViewerSession::alphaAnnouncementRevision() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->alphaAnnouncementRevision;
}

int ViewerSession::announcedDisplayWidth() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->meta.displayW;
}

int ViewerSession::announcedDisplayHeight() const
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    return d_->meta.displayH;
}

void ViewerSession::setOnVideoTrack(std::function<void()> callback)
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    d_->onVideoTrack = std::move(callback);
}

void ViewerSession::setOnAudioTrack(std::function<void()> callback)
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    d_->onAudioTrack = std::move(callback);
}

void ViewerSession::setDataChannelSenderForTesting(std::function<bool(std::string_view)> sender)
{
    std::lock_guard<std::mutex> lock(d_->mutex);
    d_->sender = std::move(sender);
}

void ViewerSession::onDataChannelOpen()
{
    // The publisher announces packed-sbs when the channel opens (spec 5.1) and the viewer replies with
    // alpha_receive. A viewer that announced would be talking backwards - but it does ask: this is the
    // one capability hello of the connection, without which a gated publisher never announces at all.
    d_->sendAlphaHelloOnce();
}

void ViewerSession::sendLocalCandidateForTesting(const std::string &mid,
                                                    const std::string &candidateText)
{
    d_->sendLocalCandidate(mid, candidateText);
}

int ViewerSession::callbackEntryCountForTesting() noexcept
{
    return g_callbackEntries.load();
}

int ViewerSession::livePeerCountForTesting() noexcept
{
    return g_livePeers.load();
}

std::string ViewerSession::handleDataChannelMessage(std::string_view text)
{
    return d_->handleAlphaMessage(text);
}
}  // namespace versus::receiver