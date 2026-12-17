#include "versus/receiver/packed_alpha_protocol.h"

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace versus::receiver {

namespace {

using nlohmann::json;

constexpr const char *kToken = "packed-sbs-v1";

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
    return it->get<int>();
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

std::string encodePackedAlphaSend(std::string_view mid, const PackedAlphaMeta &meta)
{
    json message;
    message["alpha_send"] = kToken;
    message["alpha_mid"] = std::string(mid);
    message["alpha_meta"] = encodeMeta(meta);
    return message.dump();
}

std::string encodePackedAlphaAck(std::string_view mid)
{
    json message;
    message["alpha_receive"] = kToken;
    message["alpha_mid"] = std::string(mid);
    return message.dump();
}

std::string encodePackedAlphaWithdraw(std::string_view mid)
{
    // An empty value is the documented withdrawal: it stops packed video for that viewer and never
    // authorises ordinary video on the same track.
    json message;
    message["alpha_receive"] = "";
    message["alpha_mid"] = std::string(mid);
    return message.dump();
}

std::optional<PackedAlphaMessage> parsePackedAlpha(std::string_view text, std::string_view expectedMid)
{
    // "json" is the type name here, so the parameter must not shadow it.
    json message = json::parse(text, nullptr, false);
    if (message.is_discarded() || !message.is_object()) {
        return std::nullopt;
    }

    const auto sendIt = message.find("alpha_send");
    const auto receiveIt = message.find("alpha_receive");
    PackedAlphaMessage parsed;
    if (sendIt != message.end() && sendIt->is_string()) {
        if (sendIt->get<std::string>() != kToken) {
            return std::nullopt;  // an unknown sender token grants nothing
        }
        parsed.kind = PackedAlphaKind::Send;
    } else if (receiveIt != message.end() && receiveIt->is_string()) {
        const std::string value = receiveIt->get<std::string>();
        if (value.empty()) {
            parsed.kind = PackedAlphaKind::Withdraw;
        } else if (value == kToken) {
            parsed.kind = PackedAlphaKind::Ack;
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
