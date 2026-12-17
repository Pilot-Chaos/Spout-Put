#include "versus/receiver/packed_alpha_protocol.h"

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <cstdint>
#include <limits>

namespace versus::receiver {

namespace {

using nlohmann::json;

// What Spout Put emits. VDO.Ninja's "packed-sbs-v1" is accepted on receive (kVdoPackedAlphaToken) so
// a future VDO.Ninja publisher is not excluded, but it is never sent: a VDO.Ninja browser peer treats
// that exact string as "prepare the alpha renderer", which is the browser-source lag this fixes.
constexpr const char *kToken = kSpoutPutPackedAlphaToken;

bool isAcceptedToken(const std::string &value)
{
    return value == kSpoutPutPackedAlphaToken || value == kVdoPackedAlphaToken;
}

std::string readString(const json &object, const char *key)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) {
        return {};
    }
    return it->get<std::string>();
}

int readInt(const json &object, const char *key)
{
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer()) {
        return 0;
    }
    // get<int>() truncates a 64-bit value silently: 2^32+1 would read back as 1, and a geometry of
    // "1x1" is worse than "not stated", because it looks real. Anything that does not fit reads as 0,
    // which every field here treats as unset.
    if (it->is_number_unsigned()) {
        const auto wide = it->get<std::uint64_t>();
        if (wide > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
            return 0;
        }
        return static_cast<int>(wide);
    }
    const auto wide = it->get<std::int64_t>();
    if (wide < static_cast<std::int64_t>(std::numeric_limits<int>::min()) ||
        wide > static_cast<std::int64_t>(std::numeric_limits<int>::max())) {
        return 0;
    }
    return static_cast<int>(wide);
}

json encodeMeta(const PackedAlphaMeta &meta)
{
    // "v" and "gen" always travel: they make the object self-describing. Everything else is
    // omitted when unset, so "absent" is a single, unambiguous spelling of "not stated" and a peer
    // never has to decide whether a zero dimension is real. The member names are fixed by
    // packed_alpha_protocol.h; do not add nested objects.
    json object;
    object["v"] = meta.v;
    object["gen"] = meta.gen;
    if (!meta.layout.empty()) object["layout"] = meta.layout;
    if (!meta.mask.empty()) object["mask"] = meta.mask;
    if (!meta.alpha.empty()) object["alpha"] = meta.alpha;
    if (!meta.zero.empty()) object["zero"] = meta.zero;
    if (!meta.carrier.empty()) object["carrier"] = meta.carrier;
    if (meta.displayW != 0) object["displayW"] = meta.displayW;
    if (meta.displayH != 0) object["displayH"] = meta.displayH;
    if (meta.packedW != 0) object["packedW"] = meta.packedW;
    if (meta.packedH != 0) object["packedH"] = meta.packedH;
    if (meta.fps != 0) object["fps"] = meta.fps;
    if (!meta.codec.empty()) object["codec"] = meta.codec;
    if (!meta.srcApp.empty()) object["srcApp"] = meta.srcApp;
    if (!meta.srcVersion.empty()) object["srcVersion"] = meta.srcVersion;
    if (meta.bufferHintMs != 0) object["bufferHintMs"] = meta.bufferHintMs;
    return object;
}

PackedAlphaMeta decodeMeta(const json &object)
{
    // A member that is absent — or present but empty, which older encoders could emit — means the
    // sender did not state it. v defaults to 1 and gen to 0.
    PackedAlphaMeta meta;
    meta.v = readInt(object, "v");
    if (meta.v == 0) {
        meta.v = 1;
    }
    meta.layout = readString(object, "layout");
    meta.mask = readString(object, "mask");
    meta.alpha = readString(object, "alpha");
    meta.zero = readString(object, "zero");
    meta.carrier = readString(object, "carrier");
    meta.displayW = readInt(object, "displayW");
    meta.displayH = readInt(object, "displayH");
    meta.packedW = readInt(object, "packedW");
    meta.packedH = readInt(object, "packedH");
    meta.fps = readInt(object, "fps");
    meta.codec = readString(object, "codec");
    meta.srcApp = readString(object, "srcApp");
    meta.srcVersion = readString(object, "srcVersion");
    meta.bufferHintMs = readInt(object, "bufferHintMs");
    meta.gen = readInt(object, "gen");
    return meta;
}

}  // namespace

std::string encodePackedAlphaHello()
{
    // A capability hello, not an announcement: no mid, no meta, one field. A peer that does not know
    // the field ignores the message, and no VDO.Ninja client is ever sent one.
    json message;
    message["alpha_hello"] = kSpoutPutPackedAlphaHelloToken;
    return message.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string encodePackedAlphaSend(std::string_view mid, const PackedAlphaMeta &meta)
{
    json message;
    message["alpha_send"] = kToken;
    message["alpha_mid"] = std::string(mid);
    message["alpha_meta"] = encodeMeta(meta);
    // replace, not strict: a non-ASCII label arrives from a Windows ANSI argv, and a strict dump
    // of invalid UTF-8 throws - inside startProcess that is a crash, not a degraded label.
    return message.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string encodePackedAlphaAck(std::string_view mid, std::string_view token, int gen)
{
    json message;
    // Echo the token of the announcement being acknowledged (see the header): our own peers get the
    // Spout Put namespace, a VDO.Ninja publisher gets its own spelling back.
    message["alpha_receive"] = std::string(token);
    message["alpha_mid"] = std::string(mid);
    // A positive generation is echoed only when present; legacy peers keep the original two-field ack.
    if (gen > 0) message["alpha_gen"] = gen;
    // replace, not strict: a non-ASCII label arrives from a Windows ANSI argv, and a strict dump
    // of invalid UTF-8 throws - inside startProcess that is a crash, not a degraded label.
    return message.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string encodePackedAlphaWithdraw(std::string_view mid)
{
    // An empty value is the documented withdrawal: it stops packed video for that viewer and never
    // authorises ordinary video on the same track.
    json message;
    message["alpha_receive"] = "";
    message["alpha_mid"] = std::string(mid);
    // replace, not strict: a non-ASCII label arrives from a Windows ANSI argv, and a strict dump
    // of invalid UTF-8 throws - inside startProcess that is a crash, not a degraded label.
    return message.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::optional<PackedAlphaMessage> parsePackedAlpha(std::string_view text, std::string_view expectedMid)
{
    // "json" is the type name here, so the parameter must not shadow it.
    json message = json::parse(text, nullptr, false);
    if (message.is_discarded() || !message.is_object()) {
        return std::nullopt;
    }

    const auto helloIt = message.find("alpha_hello");
    const auto sendIt = message.find("alpha_send");
    const auto receiveIt = message.find("alpha_receive");
    PackedAlphaMessage parsed;
    if (helloIt != message.end() && helloIt->is_string()) {
        // The capability hello: no mid, no meta. An unknown hello value is not a hello at all, so a
        // sender that never sends this message (VDO.Ninja browsers, 0.2.82) is never gated in.
        if (helloIt->get<std::string>() != kSpoutPutPackedAlphaHelloToken) {
            return std::nullopt;
        }
        parsed.kind = PackedAlphaKind::Hello;
        parsed.token = helloIt->get<std::string>();
        return parsed;
    }
    if (sendIt != message.end() && sendIt->is_string()) {
        const std::string value = sendIt->get<std::string>();
        // Both spellings are announcements: ours, and VDO.Ninja's for cross-publisher compatibility.
        if (!isAcceptedToken(value)) {
            return std::nullopt;  // an unknown sender token grants nothing
        }
        parsed.kind = PackedAlphaKind::Send;
        parsed.token = value;
    } else if (receiveIt != message.end() && receiveIt->is_string()) {
        const std::string value = receiveIt->get<std::string>();
        if (value.empty()) {
            parsed.kind = PackedAlphaKind::Withdraw;
        } else if (isAcceptedToken(value)) {
            parsed.kind = PackedAlphaKind::Ack;
            parsed.token = value;
        } else {
            return std::nullopt;
        }
    } else {
        // alpha_send/alpha_receive are command fields: a copy nested inside info is not an
        // announcement, and neither is a message that simply lacks them.
        return std::nullopt;
    }

    parsed.mid = readString(message, "alpha_mid");
    if (parsed.mid.empty()) {
        return std::nullopt;
    }
    if (!expectedMid.empty() && parsed.mid != expectedMid) {
        return std::nullopt;  // stale connection, wrong track, or a replayed message
    }

    if (parsed.kind == PackedAlphaKind::Send) {
        const auto metaIt = message.find("alpha_meta");
        if (metaIt != message.end() && metaIt->is_object()) {
            parsed.meta = decodeMeta(*metaIt);
        } else {
            // A v1 announcement without metadata is still valid: the token alone defines the
            // layout, and the optional detail was never required.
            parsed.meta = PackedAlphaMeta{};
        }
        // Upstream (e.g. Game Capture 0.2.68) emits bare `{"alpha_send":"packed-sbs-v1","alpha_mid":"..."}`
        // without `alpha_meta`. Unless an explicit carrier/layout was supplied (such as "1w"/"opaque"),
        // treat an accepted v1 Send announcement as SBS half-width horizontal ("sbs-h" / "2w").
        if (parsed.meta.layout.empty() && parsed.meta.carrier.empty()) {
            parsed.meta.layout = "sbs-h";
            parsed.meta.carrier = "2w";
        }
        parsed.gen = parsed.meta.gen;
    } else if (parsed.kind == PackedAlphaKind::Ack) {
        parsed.gen = readInt(message, "alpha_gen");
    }
    return parsed;
}

void PackedAlphaAnnouncer::setMeta(const PackedAlphaMeta &meta)
{
    meta_ = meta;
}

const PackedAlphaMeta &PackedAlphaAnnouncer::meta() const
{
    return meta_;
}

std::string PackedAlphaAnnouncer::announce(std::string_view mid)
{
    // The token carries the counter, but the counter lives here, not in meta_ (see the header).
    ++generation_;
    PackedAlphaMeta announced = meta_;
    announced.gen = generation_;
    return encodePackedAlphaSend(mid, announced);
}

int PackedAlphaAnnouncer::generation() const
{
    return generation_;
}

bool PackedAlphaAnnounceTracker::shouldAnnounce(const std::string &key, std::uint64_t generation) const
{
    const auto it = announced_.find(key);
    return it == announced_.end() || it->second != generation;
}

void PackedAlphaAnnounceTracker::markAnnounced(const std::string &key, std::uint64_t generation)
{
    announced_[key] = generation;
}

void PackedAlphaAnnounceTracker::forget(const std::string &key)
{
    announced_.erase(key);
}

std::size_t PackedAlphaAnnounceTracker::trackedCount() const
{
    return announced_.size();
}

std::optional<std::string> findVideoMid(std::string_view sdp)
{
    bool inFirstVideoSection = false;
    std::size_t position = 0;
    while (position <= sdp.size()) {
        const std::size_t lineEnd = sdp.find('\n', position);
        std::string_view line = sdp.substr(
            position, lineEnd == std::string_view::npos ? std::string_view::npos : lineEnd - position);
        position = lineEnd == std::string_view::npos ? sdp.size() + 1 : lineEnd + 1;
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }

        if (line.rfind("m=", 0) == 0) {
            if (inFirstVideoSection) {
                break;  // only the first video section is the colour track
            }
            // The media type is the token `video`, so the line is "m=video " — a prefix test would
            // also accept "m=videofoo" and then report that section's MID.
            inFirstVideoSection = line.rfind("m=video ", 0) == 0;
            continue;
        }
        if (inFirstVideoSection && line.rfind("a=mid:", 0) == 0) {
            // Non-const so the return moves instead of copying (performance-no-automatic-move).
            std::string mid(line.substr(6));
            if (!mid.empty()) {
                return mid;
            }
        }
    }
    return std::nullopt;
}

}  // namespace versus::receiver
