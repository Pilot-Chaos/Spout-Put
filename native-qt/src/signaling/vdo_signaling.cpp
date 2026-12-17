#include "versus/signaling/vdo_signaling.h"

#include "versus/receiver/receive_url.h"

#include <nlohmann/json.hpp>
#include <rtc/rtc.hpp>
#include <spdlog/spdlog.h>

#include <mbedtls/aes.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/md.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iomanip>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <queue>
#include <random>
#include <sstream>


namespace versus::signaling {
namespace {

using json = nlohmann::json;


std::string toHex(const std::vector<uint8_t> &bytes) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');
    for (uint8_t byte : bytes) {
        oss << std::setw(2) << static_cast<int>(byte);
    }
    return oss.str();
}

// Reject rather than coerce: strtoul silently maps a non-hex pair to 0 and an
// odd length drops its last nibble, so corrupt input would decode to a
// different value of the same shape instead of failing.
std::vector<uint8_t> fromHex(const std::string &hex) {
    if (hex.size() % 2 != 0) {
        return {};
    }
    const auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::vector<uint8_t> out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int high = nibble(hex[i]);
        const int low = nibble(hex[i + 1]);
        if (high < 0 || low < 0) {
            return {};
        }
        out.push_back(static_cast<uint8_t>((high << 4) | low));
    }
    return out;
}

// One sanitizer rule for ids and room names, shared with the receive-URL parser: trim, keep
// [A-Za-z0-9_], everything else '_', truncate. The parser sanitizes what a pasted link names and
// this sanitizes what the socket carries, so they must not be two implementations.
std::string sanitizeId(const std::string &value, size_t maxLen) {
    return versus::receiver::sanitizeStreamId(value, maxLen);
}

bool jsonBoolLike(const json &value, bool defaultValue) {
    if (value.is_boolean()) {
        return value.get<bool>();
    }
    if (value.is_number_integer()) {
        if (value.is_number_unsigned()) {
            return value.get<uint64_t>() != 0;
        }
        return value.get<int64_t>() != 0;
    }
    if (value.is_number_float()) {
        const double numeric = value.get<double>();
        return std::isfinite(numeric) ? numeric != 0.0 : defaultValue;
    }
    if (value.is_string()) {
        std::string lower = value.get<std::string>();
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (lower == "true" || lower == "1" || lower == "yes" || lower == "on") {
            return true;
        }
        if (lower == "false" || lower == "0" || lower == "no" || lower == "off") {
            return false;
        }
    }
    return defaultValue;
}

int jsonIntLike(const json &value, int defaultValue = 0) {
    if (value.is_number_integer()) {
        if (value.is_number_unsigned()) {
            const auto numeric = value.get<uint64_t>();
            if (numeric > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
                return std::numeric_limits<int>::max();
            }
            return static_cast<int>(numeric);
        }
        const auto numeric = value.get<int64_t>();
        if (numeric > static_cast<int64_t>(std::numeric_limits<int>::max())) {
            return std::numeric_limits<int>::max();
        }
        if (numeric < static_cast<int64_t>(std::numeric_limits<int>::min())) {
            return std::numeric_limits<int>::min();
        }
        return static_cast<int>(numeric);
    }
    if (value.is_number_float()) {
        const double rounded = std::round(value.get<double>());
        if (!std::isfinite(rounded)) {
            return defaultValue;
        }
        if (rounded > static_cast<double>(std::numeric_limits<int>::max())) {
            return std::numeric_limits<int>::max();
        }
        if (rounded < static_cast<double>(std::numeric_limits<int>::min())) {
            return std::numeric_limits<int>::min();
        }
        return static_cast<int>(rounded);
    }
    if (value.is_string()) {
        try {
            return std::stoi(value.get<std::string>());
        } catch (...) {
            return defaultValue;
        }
    }
    return defaultValue;
}

std::string asciiLower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

std::string jsonStringValue(const json &obj, std::initializer_list<const char *> keys) {
    for (const char *key : keys) {
        const auto it = obj.find(key);
        if (it == obj.end()) {
            continue;
        }
        if (it->is_string()) {
            return it->get<std::string>();
        }
    }
    return "";
}

int jsonIntValue(const json &obj, const char *key, int defaultValue = 0) {
    const auto it = obj.find(key);
    if (it == obj.end()) {
        return defaultValue;
    }
    return jsonIntLike(*it, defaultValue);
}

void parseListingArray(const json &msg, ParsedSignalMessage &parsed) {
    const json *list = nullptr;
    if (const auto it = msg.find("list"); it != msg.end() && it->is_array()) {
        list = &(*it);
    } else if (const auto it = msg.find("listing"); it != msg.end() && it->is_array()) {
        list = &(*it);
    }

    if (!list) {
        return;
    }

    for (const auto &item : *list) {
        PeerInfo info;
        if (item.is_string()) {
            info.streamId = item.get<std::string>();
        } else if (item.is_object()) {
            info.uuid = jsonStringValue(item, {"UUID", "uuid"});
            info.streamId = jsonStringValue(item, {"streamID", "streamId", "whep", "whepUrl", "url", "URL"});
            info.label = jsonStringValue(item, {"label", "name"});
            if (const auto publisher = item.find("publisher"); publisher != item.end()) {
                info.isPublisher = jsonBoolLike(*publisher, false);
            }
        }
        if (!info.uuid.empty() || !info.streamId.empty() || !info.label.empty()) {
            parsed.listing.push_back(info);
        }
    }
}

std::string generateUuid() {
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<> dis(0, 15);
    std::uniform_int_distribution<> dis2(8, 11);

    std::stringstream ss;
    ss << std::hex;

    for (int i = 0; i < 8; i++) ss << dis(gen);
    ss << "-";
    for (int i = 0; i < 4; i++) ss << dis(gen);
    ss << "-4";
    for (int i = 0; i < 3; i++) ss << dis(gen);
    ss << "-";
    ss << dis2(gen);
    for (int i = 0; i < 3; i++) ss << dis(gen);
    ss << "-";
    for (int i = 0; i < 12; i++) ss << dis(gen);

    return ss.str();
}

std::string generateStreamId() {
    auto now = std::chrono::system_clock::now().time_since_epoch().count();
    std::stringstream ss;
    ss << "gamecapture_" << std::hex << now;
    return ss.str();
}

std::vector<uint8_t> sha256Bytes(const std::string &input) {
    std::vector<uint8_t> digest(32, 0);
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!info) {
        return digest;
    }

    if (mbedtls_md_setup(&ctx, info, 0) != 0) {
        mbedtls_md_free(&ctx);
        return digest;
    }

    mbedtls_md_starts(&ctx);
    mbedtls_md_update(&ctx, reinterpret_cast<const unsigned char *>(input.data()), input.size());
    mbedtls_md_finish(&ctx, digest.data());
    mbedtls_md_free(&ctx);
    return digest;
}

std::string hashHex(const std::string &input, size_t hexLength) {
    auto digest = sha256Bytes(input);
    size_t bytes = std::min(digest.size(), hexLength / 2);
    digest.resize(bytes);
    return toHex(digest);
}

std::string signalingMessageKind(const json &msg, const char *kindHint = nullptr) {
    if (kindHint && kindHint[0] != '\0') {
        return kindHint;
    }
    if (const auto description = msg.find("description");
        description != msg.end()) {
        if (description->is_object()) {
            const std::string type = asciiLower(jsonStringValue(*description, {"type"}));
            if (type == "offer" || type == "answer" || type == "rollback") {
                return type;
            }
        }
        return "encrypted-description";
    }
    if (msg.contains("candidate") || msg.contains("candidates") ||
        msg.contains("iceCandidates")) {
        return "candidate";
    }
    if (msg.contains("request")) return "request";
    if (msg.contains("ping")) return "ping";
    if (msg.contains("pong")) return "pong";
    if (msg.contains("alert")) return "alert";
    if (msg.contains("list") || msg.contains("listing")) return "listing";
    if (msg.contains("joinroom")) return "join-room";
    if (msg.contains("seed")) return "publish";
    if (msg.contains("unpublish")) return "unpublish";
    return "message";
}

void logSignalingMessageMetadata(const char *direction,
                                 const json &msg,
                                 const std::string &payload,
                                 const char *kindHint = nullptr) {
    spdlog::info("[Signaling] {} message kind={} bytes={} fields={}",
                 direction,
                 signalingMessageKind(msg, kindHint),
                 payload.size(),
                 msg.size());
}

// RFC 3986 percent-encoding for URL query values.
std::string urlEncode(const std::string &value) {
    std::ostringstream oss;
    oss << std::uppercase << std::hex;
    for (unsigned char ch : value) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            oss << static_cast<char>(ch);
        } else {
            oss << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(ch);
        }
    }
    return oss.str();
}

// Matches JavaScript's encodeURIComponent() which does not encode: - _ . ~ ! ' ( ) *
std::string jsEncodeURIComponent(const std::string &value) {
    std::ostringstream oss;
    oss << std::uppercase << std::hex;
    for (unsigned char ch : value) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '_' || ch == '.' || ch == '~' ||
            ch == '!' || ch == '\'' || ch == '(' || ch == ')' || ch == '*') {
            oss << static_cast<char>(ch);
        } else {
            oss << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(ch);
        }
    }
    return oss.str();
}

bool aesEncryptCbc(const std::string &plain, const std::string &phrase, std::string &outHex, std::string &outVector) {
    std::vector<uint8_t> iv(16);
    mbedtls_ctr_drbg_context rng;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_init(&rng);
    mbedtls_entropy_init(&entropy);

    const char *pers = "gamecapture-vdo";
    if (mbedtls_ctr_drbg_seed(&rng, mbedtls_entropy_func, &entropy,
                              reinterpret_cast<const unsigned char *>(pers), std::strlen(pers)) != 0) {
        mbedtls_ctr_drbg_free(&rng);
        mbedtls_entropy_free(&entropy);
        return false;
    }

    if (mbedtls_ctr_drbg_random(&rng, iv.data(), iv.size()) != 0) {
        mbedtls_ctr_drbg_free(&rng);
        mbedtls_entropy_free(&entropy);
        return false;
    }

    auto keyBytes = sha256Bytes(phrase);
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    if (mbedtls_aes_setkey_enc(&aes, keyBytes.data(), 256) != 0) {
        mbedtls_aes_free(&aes);
        mbedtls_ctr_drbg_free(&rng);
        mbedtls_entropy_free(&entropy);
        return false;
    }

    std::vector<uint8_t> input(plain.begin(), plain.end());
    size_t padding = 16 - (input.size() % 16);
    input.insert(input.end(), padding, static_cast<uint8_t>(padding));
    std::vector<uint8_t> output(input.size(), 0);

    // mbedtls updates IV in-place during CBC; preserve the original IV for signaling.
    auto workingIv = iv;
    if (mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_ENCRYPT, input.size(), workingIv.data(), input.data(), output.data()) != 0) {
        mbedtls_aes_free(&aes);
        mbedtls_ctr_drbg_free(&rng);
        mbedtls_entropy_free(&entropy);
        return false;
    }

    outHex = toHex(output);
    outVector = toHex(iv);

    mbedtls_aes_free(&aes);
    mbedtls_ctr_drbg_free(&rng);
    mbedtls_entropy_free(&entropy);
    return true;
}

bool aesDecryptCbc(const std::string &cipherHex, const std::string &vectorHex, const std::string &phrase, std::string &outPlain) {
    auto cipherBytes = fromHex(cipherHex);
    auto iv = fromHex(vectorHex);
    if (iv.size() != 16) {
        return false;
    }
    // fromHex now fails closed, so an invalid payload arrives empty or with a
    // length that is not a whole number of AES blocks.
    if (cipherBytes.empty() || cipherBytes.size() % 16 != 0) {
        return false;
    }

    auto keyBytes = sha256Bytes(phrase);
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    if (mbedtls_aes_setkey_dec(&aes, keyBytes.data(), 256) != 0) {
        mbedtls_aes_free(&aes);
        return false;
    }

    std::vector<uint8_t> output(cipherBytes.size(), 0);
    if (mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, cipherBytes.size(), iv.data(), cipherBytes.data(), output.data()) != 0) {
        mbedtls_aes_free(&aes);
        return false;
    }

    if (output.empty()) {
        mbedtls_aes_free(&aes);
        return false;
    }

    uint8_t padding = output.back();
    if (padding == 0 || padding > 16 || padding > output.size()) {
        mbedtls_aes_free(&aes);
        return false;
    }
    // Check every padding byte, not just the last one. CBC is unauthenticated,
    // so verifying only output.back() lets a flipped tail byte survive as
    // attacker-chosen plaintext.
    for (size_t index = output.size() - padding; index < output.size(); ++index) {
        if (output[index] != padding) {
            mbedtls_aes_free(&aes);
            return false;
        }
    }
    output.resize(output.size() - padding);

    outPlain.assign(output.begin(), output.end());
    mbedtls_aes_free(&aes);
    return true;
}

// "&password=false|0|off" means the link is not password protected. An empty password is a
// different thing: it resolves to the service default password.
using versus::receiver::detail::passwordIsDisabled;

std::string effectivePassword(const std::string &password, bool encryptionDisabled) {
    if (encryptionDisabled) {
        return "";
    }
    if (password.empty()) {
        return versus::receiver::detail::kDefaultPassword;
    }
    // VDO.Ninja's JS sanitizePassword() runs encodeURIComponent() on the
    // password before hashing, so we must match that behavior exactly.
    return jsEncodeURIComponent(password);
}

// Test seam for the credential snapshot: dispatchMessage() copies the whole credential set under
// credentialMutex and parses from that copy, so the password and the salt a message is decrypted with
// always come from the same configuration. A revert to unlocked field reads hands this parser
// references into the live Impl fields instead, and a hook that mutates them here then changes what
// the message decrypts to. Empty in production: one uncontended lock per inbound message.
std::atomic<bool> g_hasCredentialParseHook{false};
std::mutex g_credentialParseHookMutex;
std::function<void()> g_credentialParseHook;

bool parseSignalPayloadJson(const json &msg,
                            const std::string &password,
                            const std::string &salt,
                            bool encryptionDisabled,
                            ParsedSignalMessage &parsed) {
    parsed = ParsedSignalMessage{};
    if (g_hasCredentialParseHook.load(std::memory_order_acquire)) {
        std::function<void()> credentialHook;
        {
            std::lock_guard<std::mutex> lock(g_credentialParseHookMutex);
            credentialHook = g_credentialParseHook;
        }
        if (credentialHook) {
            credentialHook();
        }
    }

    const std::string request = jsonStringValue(msg, {"request"});
    const std::string requestLower = asciiLower(request);
    const std::string uuid = jsonStringValue(msg, {"UUID", "uuid", "from"});
    const std::string session = jsonStringValue(msg, {"session", "Session"});
    const std::string streamId = jsonStringValue(msg, {"streamID", "streamId", "whep", "whepUrl", "url", "URL"});
    parsed.uuid = uuid;
    parsed.session = session;
    parsed.streamId = streamId;

    if ((msg.contains("bye") && jsonBoolLike(msg["bye"], true)) || requestLower == "cleanup") {
        parsed.hasPeerCleanup = true;
        return true;
    }

    if (requestLower == "alert" || requestLower == "error" || msg.contains("alert")) {
        parsed.hasAlert = true;
        parsed.alertMessage = jsonStringValue(msg, {"message", "alert", "error"});
        return true;
    }

    if (requestLower == "listing" || requestLower == "transferred" || msg.contains("listing") || msg.contains("list")) {
        parsed.hasListing = true;
        parseListingArray(msg, parsed);
        return true;
    }

    const bool joinroomOfferCompat = requestLower == "joinroom" && !streamId.empty();
    if (requestLower == "offersdp" || requestLower == "sendoffer" || requestLower == "play" || joinroomOfferCompat) {
        parsed.hasOfferRequest = true;
        return true;
    }

    if (msg.contains("iceRestartRequest")) {
        parsed.hasIceRestartRequest = true;
        return true;
    }

    // Room events. A "someonejoined" carries only a UUID (P0-C probe) and is deliberately not a
    // stream event; only the video add/remove pair names a stream the viewer can play.
    if (requestLower == "videoaddedtoroom") {
        if (streamId.empty()) {
            // A video add with no streamID names nothing to play. Dispatching it would send the
            // viewer after an empty id, so it is treated as presence and the listing refetch is the
            // caller's answer.
            spdlog::debug("[Signaling] videoaddedtoroom without streamID; treating as presence");
            parsed.hasPresence = true;
            return true;
        }
        parsed.hasVideoAdded = true;
        return true;
    }
    if (requestLower == "videoremovedfromroom") {
        parsed.hasVideoRemoved = true;
        return true;
    }
    if (requestLower == "someonejoined") {
        // Presence only: the live service sends {"request":"someonejoined","UUID":"..."} with no
        // streamID (P0-C probe). The room's own listing is what names streams.
        parsed.hasPresence = true;
        return true;
    }

    if (msg.contains("description")) {
        std::string description;
        if (msg["description"].is_string() && msg.contains("vector") && msg["vector"].is_string()) {
            auto pass = effectivePassword(password, encryptionDisabled);
            std::string decrypted;
            if (!aesDecryptCbc(msg["description"].get<std::string>(), msg["vector"].get<std::string>(), pass + salt, decrypted)) {
                spdlog::warn("Failed to decrypt SDP");
                return false;
            }
            description = decrypted;
        } else if (msg["description"].is_object()) {
            description = msg["description"].dump();
        } else if (msg["description"].is_string()) {
            description = msg["description"].get<std::string>();
        }

        if (description.empty()) {
            return false;
        }

        json descJson = json::parse(description, nullptr, false);
        if (descJson.is_discarded()) {
            return false;
        }

        const std::string sdp = jsonStringValue(descJson, {"sdp"});
        const std::string type = jsonStringValue(descJson, {"type"});
        if (type == "offer") {
            parsed.hasOffer = true;
            parsed.offer = SignalOffer{uuid, sdp, session, streamId};
            return !parsed.offer.sdp.empty();
        }
        if (type == "answer") {
            parsed.hasAnswer = true;
            parsed.answer = SignalAnswer{uuid, sdp, session, streamId};
            return !parsed.answer.sdp.empty();
        }
        return false;
    }

    if (msg.contains("candidate")) {
        std::string candidate;
        if (msg["candidate"].is_string() && msg.contains("vector") && msg["vector"].is_string()) {
            auto pass = effectivePassword(password, encryptionDisabled);
            std::string decrypted;
            if (!aesDecryptCbc(msg["candidate"].get<std::string>(), msg["vector"].get<std::string>(), pass + salt, decrypted)) {
                spdlog::warn("Failed to decrypt ICE candidate");
                return false;
            }
            candidate = decrypted;
        } else if (msg["candidate"].is_object()) {
            candidate = msg["candidate"].dump();
        } else if (msg["candidate"].is_string()) {
            candidate = msg["candidate"].get<std::string>();
        }

        json candJson = json::parse(candidate, nullptr, false);
        if (candJson.is_discarded()) {
            return false;
        }

        SignalCandidate cand;
        cand.uuid = uuid;
        cand.candidate = jsonStringValue(candJson, {"candidate"});
        cand.mid = jsonStringValue(candJson, {"sdpMid", "mid", "smid", "rmid"});
        cand.mlineIndex = jsonIntValue(candJson, "sdpMLineIndex", 0);
        cand.session = session;
        cand.type = jsonStringValue(msg, {"type"});
        if (cand.candidate.empty()) {
            return false;
        }
        parsed.candidates.push_back(cand);
        return !parsed.candidates.empty();
    }

    if (msg.contains("candidates")) {
        std::string candidatePayload;
        if (msg["candidates"].is_string() && msg.contains("vector") && msg["vector"].is_string()) {
            auto pass = effectivePassword(password, encryptionDisabled);
            std::string decrypted;
            if (!aesDecryptCbc(msg["candidates"].get<std::string>(), msg["vector"].get<std::string>(), pass + salt, decrypted)) {
                spdlog::warn("Failed to decrypt ICE bundle");
                return false;
            }
            candidatePayload = decrypted;
        } else if (msg["candidates"].is_array()) {
            candidatePayload = msg["candidates"].dump();
        } else if (msg["candidates"].is_string()) {
            candidatePayload = msg["candidates"].get<std::string>();
        }

        json candArray = json::parse(candidatePayload, nullptr, false);
        if (!candArray.is_array()) {
            return false;
        }

        for (const auto &candItem : candArray) {
            if (!candItem.is_object()) {
                continue;
            }
            SignalCandidate cand;
            cand.uuid = uuid;
            cand.candidate = jsonStringValue(candItem, {"candidate"});
            cand.mid = jsonStringValue(candItem, {"sdpMid", "mid", "smid", "rmid"});
            cand.mlineIndex = jsonIntValue(candItem, "sdpMLineIndex", 0);
            cand.session = session;
            cand.type = jsonStringValue(msg, {"type"});
            if (cand.candidate.empty()) {
                continue;
            }
            parsed.candidates.push_back(cand);
        }
        return !parsed.candidates.empty();
    }

    return false;
}

struct SocketCallbackLifecycle {
    std::mutex mutex;
    std::shared_ptr<rtc::WebSocket> activeSocket;
    std::vector<std::shared_ptr<rtc::WebSocket>> retiredSockets;
    std::size_t activeCallbacks = 0;
    bool admissionClosed = false;
};

class ActiveSocketCallbackLease {
  public:
    ActiveSocketCallbackLease() = default;
    ActiveSocketCallbackLease(const ActiveSocketCallbackLease &) = delete;
    ActiveSocketCallbackLease &operator=(const ActiveSocketCallbackLease &) = delete;

    ActiveSocketCallbackLease(ActiveSocketCallbackLease &&other) noexcept
        : lifecycle_(std::move(other.lifecycle_)) {}

    ActiveSocketCallbackLease &operator=(ActiveSocketCallbackLease &&other) noexcept {
        if (this != &other) {
            release();
            lifecycle_ = std::move(other.lifecycle_);
        }
        return *this;
    }

    ~ActiveSocketCallbackLease() { release(); }

    static ActiveSocketCallbackLease acquire(
        const std::shared_ptr<SocketCallbackLifecycle> &lifecycle,
        const std::weak_ptr<rtc::WebSocket> &socketWeak) {
        const auto callbackSocket = socketWeak.lock();
        if (!callbackSocket) {
            return {};
        }

        std::lock_guard<std::mutex> lock(lifecycle->mutex);
        if (lifecycle->admissionClosed ||
            lifecycle->activeSocket != callbackSocket) {
            return {};
        }
        ++lifecycle->activeCallbacks;
        return ActiveSocketCallbackLease(lifecycle);
    }

    explicit operator bool() const { return static_cast<bool>(lifecycle_); }

  private:
    explicit ActiveSocketCallbackLease(
        std::shared_ptr<SocketCallbackLifecycle> lifecycle)
        : lifecycle_(std::move(lifecycle)) {}

    void release() {
        if (!lifecycle_) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(lifecycle_->mutex);
            if (lifecycle_->activeCallbacks != 0) {
                --lifecycle_->activeCallbacks;
            }
        }
        lifecycle_.reset();
    }

    std::shared_ptr<SocketCallbackLifecycle> lifecycle_;
};

}  // namespace

void setParseCredentialHookForTesting(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(g_credentialParseHookMutex);
    g_credentialParseHook = std::move(hook);
    g_hasCredentialParseHook.store(static_cast<bool>(g_credentialParseHook), std::memory_order_release);
}

struct VdoSignaling::Impl {
    std::shared_ptr<SocketCallbackLifecycle> socketLifecycle =
        std::make_shared<SocketCallbackLifecycle>();
    std::string uuid;
    std::string roomId;
    std::string streamId;
    std::string label;
    std::string password;
    std::string salt = versus::receiver::detail::kDefaultSalt;
    std::string candidateType = "local";
    bool encryptionDisabled = false;
    std::atomic<bool> connected{false};
    std::atomic<bool> connectionFailed{false};
    std::atomic<bool> published{false};
    ConnectedCallback onConnected;
    DisconnectedCallback onDisconnected;
    ErrorCallback onError;
    AlertCallback onAlert;
    OfferCallback onOffer;
    AnswerCallback onAnswer;
    CandidateCallback onCandidate;
    OfferRequestCallback onOfferRequest;
    IceRestartRequestCallback onIceRestartRequest;
    PeerCleanupCallback onPeerCleanup;
    ListingCallback onListing;
    RoomVideoCallback onRoomVideoAdded;
    RoomVideoCallback onRoomVideoRemoved;
    RoomPresenceCallback onRoomPresence;
    // Viewer role: the play id of the pending "play", empty when nothing is requested.
    //
    // Written by the thread calling requestStream and read or cleared by the WSS callback thread
    // (onClosed) as well as by disconnect/joinRoom/stopStream/setPassword, so it is guarded by
    // credentialMutex. The mutex is never held across a send, so it cannot deadlock against
    // socketLifecycle->mutex, which sendMessage takes.
    mutable std::mutex credentialMutex;
    std::string viewerStreamId;

    std::string pendingViewerStreamIdSnapshot() const {
        std::lock_guard<std::mutex> lock(credentialMutex);
        return viewerStreamId;
    }
    bool pendingViewerIsDuplicate(const std::string &playId) const {
        std::lock_guard<std::mutex> lock(credentialMutex);
        return viewerStreamId == playId;
    }
    void rememberPendingViewerStreamId(const std::string &playId) {
        std::lock_guard<std::mutex> lock(credentialMutex);
        viewerStreamId = playId;
    }
    void clearPendingViewerStreamId() {
        std::lock_guard<std::mutex> lock(credentialMutex);
        viewerStreamId.clear();
    }

    // Everything a message needs from the credential set, copied under the lock in one go. A caller builds
    // its message from the copy and sends it unlocked: holding credentialMutex across sendMessage would
    // invert against socketLifecycle->mutex, and reading the fields one by one off the WebSocket thread
    // let a password from the new configuration hash against a salt from the old one (review 02#14).
    struct Credentials {
        std::string roomId;
        std::string streamId;
        std::string password;
        std::string salt = versus::receiver::detail::kDefaultSalt;
        std::string candidateType = "local";
        bool encryptionDisabled = false;
    };

    Credentials credentials() const {
        std::lock_guard<std::mutex> lock(credentialMutex);
        Credentials snapshot;
        snapshot.roomId = roomId;
        snapshot.streamId = streamId;
        snapshot.password = password;
        snapshot.salt = salt;
        snapshot.candidateType = candidateType;
        snapshot.encryptionDisabled = encryptionDisabled;
        return snapshot;
    }

    // Writers. Each one also forgets the pending play, because a play id derived from the old credentials
    // must not suppress the next request for the same stream.
    void setCredentials(const std::string &newPassword, const std::string &newSalt,
                        bool disableEncryption) {
        std::lock_guard<std::mutex> lock(credentialMutex);
        password = newPassword;
        salt = newSalt;
        encryptionDisabled = disableEncryption;
        viewerStreamId.clear();
    }

    void setRoomState(const std::string &newRoomId, const std::string &newPassword,
                      const std::string &newSalt, bool disableEncryption) {
        std::lock_guard<std::mutex> lock(credentialMutex);
        roomId = newRoomId;
        password = newPassword;
        salt = newSalt;
        encryptionDisabled = disableEncryption;
        viewerStreamId.clear();
    }

    void setStreamState(const std::string &newStreamId) {
        std::lock_guard<std::mutex> lock(credentialMutex);
        streamId = newStreamId;
    }

    void clearRoomAndStream() {
        std::lock_guard<std::mutex> lock(credentialMutex);
        roomId.clear();
        streamId.clear();
    }

    void clearRoom() {
        std::lock_guard<std::mutex> lock(credentialMutex);
        roomId.clear();
    }
    std::map<std::string, PeerInfo> peers;

    void shutdownSockets() {
        // A pending play belongs to the socket it was sent on: this is an internal teardown path,
        // so the target is forgotten here too, not only in disconnect().
        clearPendingViewerStreamId();
        std::vector<std::shared_ptr<rtc::WebSocket>> sockets;
        {
            std::lock_guard<std::mutex> lock(socketLifecycle->mutex);
            socketLifecycle->admissionClosed = true;
            if (socketLifecycle->activeSocket) {
                sockets.push_back(std::move(socketLifecycle->activeSocket));
            }
            for (auto &socket : socketLifecycle->retiredSockets) {
                sockets.push_back(std::move(socket));
            }
            socketLifecycle->retiredSockets.clear();
        }

        for (const auto &socket : sockets) {
            if (socket && socket->isOpen()) {
                socket->close();
            }
        }
        // Dropping the final public WebSocket owners waits for callbacks that
        // were admitted before admissionClosed was set. Callback leases own
        // only socketLifecycle, so their epilogues never dereference Impl.
        sockets.clear();
    }

    void handleMessage(const std::string &payload) {
        json msg;
        try {
            msg = json::parse(payload);
        } catch (const std::exception &e) {
            spdlog::warn("Signaling parse error: {}", e.what());
            return;
        }

        // Field type mismatches in server messages must not escape as
        // exceptions on the websocket thread.
        try {
            dispatchMessage(msg, payload);
        } catch (const std::exception &e) {
            spdlog::warn("Signaling message dispatch error: {}", e.what());
        } catch (...) {
            spdlog::warn("Signaling message dispatch error");
        }
    }

    void dispatchMessage(const json &msg, const std::string &payload) {
        logSignalingMessageMetadata("Received", msg, payload);

        if (msg.contains("id") && uuid.empty()) {
            uuid = msg.value("id", "");
        }

        if (msg.contains("ping")) {
            json pong;
            pong["pong"] = msg["ping"];
            sendMessage(pong);
            return;
        }

        const Credentials creds = credentials();
        ParsedSignalMessage parsed;
        if (parseSignalPayloadJson(msg, creds.password, creds.salt, creds.encryptionDisabled, parsed)) {
            if (parsed.hasPeerCleanup) {
                if (onPeerCleanup) {
                    onPeerCleanup(parsed.uuid, parsed.session);
                }
                return;
            }
            if (parsed.hasAlert) {
                spdlog::warn("[Signaling] Alert: {}", parsed.alertMessage.empty() ? "(empty)" : parsed.alertMessage);
                if (onAlert) {
                    onAlert(parsed.alertMessage);
                }
                return;
            }
            if (parsed.hasListing) {
                if (onListing) {
                    onListing(parsed.listing);
                }
                return;
            }
            if (parsed.hasOfferRequest) {
                if (onOfferRequest) {
                    onOfferRequest(parsed.uuid, parsed.session, parsed.streamId);
                }
                return;
            }
            if (parsed.hasIceRestartRequest) {
                if (onIceRestartRequest) {
                    onIceRestartRequest(parsed.uuid, parsed.session, parsed.streamId);
                }
                return;
            }
            if (parsed.hasVideoAdded) {
                if (!parsed.streamId.empty() && onRoomVideoAdded) {
                    onRoomVideoAdded(parsed.streamId);
                }
                return;
            }
            if (parsed.hasVideoRemoved) {
                if (!parsed.streamId.empty() && onRoomVideoRemoved) {
                    onRoomVideoRemoved(parsed.streamId);
                }
                return;
            }
            if (parsed.hasPresence) {
                if (onRoomPresence) {
                    onRoomPresence(parsed.uuid);
                }
                return;
            }
            if (parsed.hasOffer && onOffer) {
                onOffer(parsed.offer);
            }
            if (parsed.hasAnswer && onAnswer) {
                onAnswer(parsed.answer);
            }
            for (const auto &cand : parsed.candidates) {
                if (onCandidate) {
                    onCandidate(cand);
                }
            }
            return;
        }
    }

    bool sendMessage(const json &msg, const char *kindHint = nullptr) {
        std::shared_ptr<rtc::WebSocket> socketRef;
        {
            std::lock_guard<std::mutex> lock(socketLifecycle->mutex);
            socketRef = socketLifecycle->activeSocket;
        }
        if (!socketRef || !connected.load() || !socketRef->isOpen()) {
            return false;
        }
        std::string payload = msg.dump();
        logSignalingMessageMetadata("Sending", msg, payload, kindHint);
        try {
            if (!socketRef->send(payload)) {
                spdlog::warn("[Signaling] WebSocket rejected outgoing message");
                return false;
            }
            return true;
        } catch (const std::exception &error) {
            spdlog::warn("[Signaling] WebSocket send failed: {}", error.what());
        } catch (...) {
            spdlog::warn("[Signaling] WebSocket send failed");
        }
        return false;
    }

    void reportEncryptionFailure(const char *signalKind) {
        const std::string error =
            std::string("Failed to encrypt ") + signalKind;
        spdlog::error("[Signaling] {}; refusing plaintext fallback", error);
        if (onError) {
            onError(error);
        }
    }

    static std::string hashedRoomFor(const Credentials &creds, const std::string &room) {
        if (creds.encryptionDisabled) {
            return room;
        }
        auto pass = effectivePassword(creds.password, creds.encryptionDisabled);
        return hashHex(room + pass + creds.salt, 16);
    }

    static std::string hashedStreamIdFor(const Credentials &creds, const std::string &streamId) {
        if (creds.encryptionDisabled) {
            return streamId;
        }
        auto pass = effectivePassword(creds.password, creds.encryptionDisabled);
        if (pass.empty()) {
            return streamId;
        }
        std::string hashSuffix = hashHex(pass + creds.salt, 6);
        return streamId + hashSuffix;
    }

    // The streamID one outbound message carries, derived from ONE credential snapshot: sanitized,
    // falling back to the session's id when the message names none, then hashed unless encryption is
    // disabled. A sender that already holds a snapshot (every send path does) passes it in, so the SDP
    // encryption and the streamID of the same message can never be derived from two different password
    // and salt pairs when a setPassword() lands between two reads (t18 round 2).
    static std::string wireStreamIdFor(const Credentials &creds, const std::string &streamId) {
        std::string sanitized = sanitizeId(streamId, 64);
        if (sanitized.empty()) {
            sanitized = creds.streamId;
        }
        return hashedStreamIdFor(creds, sanitized);
    }

    // Convenience wrappers for callers that only need one derived value.
    std::string hashedRoom(const std::string &room) const {
        return hashedRoomFor(credentials(), room);
    }

    std::string hashedStreamId(const std::string &streamId) const {
        return hashedStreamIdFor(credentials(), streamId);
    }
};

VdoSignaling::VdoSignaling() : impl_(std::make_unique<Impl>()) {
    impl_->uuid = generateUuid();
}

std::string viewerPlayStreamId(std::string_view plainStreamId, std::string_view password,
                               std::string_view salt, bool encryptionDisabled)
{
    // One derivation for both directions: desaltStreamId strips exactly this suffix, so the viewer
    // cannot ask for one id and read the listing back under another.
    return versus::receiver::playStreamId(plainStreamId, password, salt, encryptionDisabled);
}

std::string answerStreamId(std::string_view requested, std::string_view sessionStreamId) {
    if (!requested.empty()) {
        return std::string(requested);
    }
    return std::string(sessionStreamId);
}

std::string buildPlayMessage(std::string_view playStreamId)
{
    json msg;
    msg["request"] = "play";
    msg["streamID"] = std::string(playStreamId);
    return msg.dump();
}

VdoSignaling::~VdoSignaling() {
    impl_->connected.store(false);
    impl_->connectionFailed.store(false);
    impl_->published.store(false);
    impl_->shutdownSockets();
}

bool VdoSignaling::tryParseSignalPayload(const std::string &payload, ParsedSignalMessage &parsed) const {
    json msg = json::parse(payload, nullptr, false);
    if (msg.is_discarded() || !msg.is_object()) {
        parsed = ParsedSignalMessage{};
        return false;
    }
    // Snapshot once: the WebSocket thread must not read three fields that another thread may be
    // rewriting between the reads (review 02#14).
    const Impl::Credentials creds = impl_->credentials();
    return parseSignalPayloadJson(msg, creds.password, creds.salt, creds.encryptionDisabled, parsed);
}

bool VdoSignaling::connect(const std::string &server, const std::function<bool()> &shouldCancel) {
    // An empty endpoint must never reach libdatachannel: rtc::WebSocket::open("") throws, and a throw
    // escaping this call terminated the worker process (CRASH-1, exception code 0xC0000409). Refuse it
    // here by name. Defaulting the handshake host belongs to the caller that knows the link, so this
    // layer has exactly one rule and no second default.
    if (server.empty()) {
        spdlog::error("[Signaling] Refusing to connect: no handshake server was named");
        return false;
    }
    if (shouldCancel && shouldCancel()) return false;
    const auto socketLifecycle = impl_->socketLifecycle;
    bool hasActiveSocket = false;
    {
        std::lock_guard<std::mutex> lock(socketLifecycle->mutex);
        if (socketLifecycle->admissionClosed) {
            return false;
        }
        if (socketLifecycle->activeCallbacks != 0) {
            spdlog::warn(
                "[Signaling] Refusing reconnect while a WebSocket callback is active");
            return false;
        }
        hasActiveSocket = static_cast<bool>(socketLifecycle->activeSocket);
    }
    if (hasActiveSocket) {
        disconnect();
    }

    std::vector<std::shared_ptr<rtc::WebSocket>> retiredSockets;
    {
        std::lock_guard<std::mutex> lock(socketLifecycle->mutex);
        if (socketLifecycle->admissionClosed ||
            socketLifecycle->activeCallbacks != 0 ||
            socketLifecycle->activeSocket) {
            spdlog::warn(
                "[Signaling] Refusing reconnect while WebSocket retirement is active");
            return false;
        }
        retiredSockets.swap(socketLifecycle->retiredSockets);
    }
    retiredSockets.clear();
    impl_->connectionFailed.store(false);

    // Configure WebSocket with proper timeout
    rtc::WebSocket::Configuration wsConfig;
    wsConfig.connectionTimeout = std::chrono::seconds(60);
    wsConfig.pingInterval = std::chrono::milliseconds::zero();
    wsConfig.disableTlsVerification = false;

    auto socket = std::make_shared<rtc::WebSocket>(wsConfig);

    std::weak_ptr<rtc::WebSocket> socketWeak = socket;
    auto acquireCallbackLease = [socketLifecycle, socketWeak]() {
        return ActiveSocketCallbackLease::acquire(socketLifecycle, socketWeak);
    };

    socket->onOpen([this, acquireCallbackLease]() {
        auto callbackLease = acquireCallbackLease();
        if (!callbackLease) {
            spdlog::debug("[Signaling] Ignoring stale onOpen callback");
            return;
        }
        spdlog::info("[Signaling] WebSocket onOpen callback triggered");
        impl_->connected.store(true);
        impl_->connectionFailed.store(false);
        if (impl_->onConnected) {
            impl_->onConnected();
        }
    });
    socket->onClosed([this, acquireCallbackLease]() {
        auto callbackLease = acquireCallbackLease();
        if (!callbackLease) {
            spdlog::debug("[Signaling] Ignoring stale onClosed callback");
            return;
        }
        spdlog::info("[Signaling] WebSocket onClosed callback triggered");
        impl_->connected.store(false);
        // The play belonged to this socket. A later connection must ask again for the same stream
        // instead of treating it as a duplicate of a play nobody carries.
        impl_->clearPendingViewerStreamId();
        // A socket that closes before the connect waiter observes onOpen
        // cannot subsequently connect. Do not wait for the full timeout.
        impl_->connectionFailed.store(true);
        if (impl_->onDisconnected) {
            impl_->onDisconnected();
        }
    });
    socket->onError([this, acquireCallbackLease](std::string error) {
        auto callbackLease = acquireCallbackLease();
        if (!callbackLease) {
            spdlog::debug("[Signaling] Ignoring stale onError callback: {}", error);
            return;
        }
        spdlog::error("[Signaling] WebSocket onError: {}", error);
        impl_->connectionFailed.store(true);
        if (impl_->onError) {
            impl_->onError(error);
        }
    });
    socket->onMessage([this, acquireCallbackLease](auto message) {
        auto callbackLease = acquireCallbackLease();
        if (!callbackLease) {
            return;
        }
        spdlog::info("[Signaling] onMessage callback triggered");
        if (std::holds_alternative<std::string>(message)) {
            impl_->handleMessage(std::get<std::string>(message));
        } else {
            spdlog::info("[Signaling] Received non-string message");
        }
    });

    {
        std::lock_guard<std::mutex> lock(socketLifecycle->mutex);
        if (socketLifecycle->admissionClosed ||
            socketLifecycle->activeCallbacks != 0 ||
            socketLifecycle->activeSocket) {
            spdlog::warn(
                "[Signaling] Refusing reconnect before WebSocket activation");
            return false;
        }
        socketLifecycle->activeSocket = socket;
    }

    try {
        socket->open(server);
    } catch (const std::exception &error) {
        // The library throws for a URL it refuses (scheme, host). A card that cannot connect is a named
        // failure; an exception escaping to the worker main would abort the whole process (CRASH-1).
        spdlog::error("[Signaling] WebSocket refused to open {}: {}", server, error.what());
        disconnect();
        return false;
    } catch (...) {
        spdlog::error("[Signaling] WebSocket refused to open {}", server);
        disconnect();
        return false;
    }
    auto start = std::chrono::steady_clock::now();
    while (!impl_->connected.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (shouldCancel && shouldCancel()) {
            disconnect();
            return false;
        }
        if (impl_->connectionFailed.load()) {
            disconnect();
            return false;
        }
        if (std::chrono::steady_clock::now() - start > std::chrono::seconds(10)) {
            spdlog::error("[Signaling] Connection timeout to {}", server);
            disconnect();
            return false;
        }
    }

    if (shouldCancel && shouldCancel()) {
        disconnect();
        return false;
    }
    return true;
}

void VdoSignaling::disconnect() {
    // "pending" means "sent on the current socket". After this call the next requestStream must
    // send again, even for the same stream, because the play the old socket carried is gone.
    impl_->clearPendingViewerStreamId();
    const auto socketLifecycle = impl_->socketLifecycle;
    std::shared_ptr<rtc::WebSocket> socketRef;
    std::vector<std::shared_ptr<rtc::WebSocket>> socketsToDestroy;
    {
        std::lock_guard<std::mutex> lock(socketLifecycle->mutex);
        socketRef = std::move(socketLifecycle->activeSocket);
        if (socketLifecycle->activeCallbacks != 0) {
            if (socketRef) {
                socketLifecycle->retiredSockets.push_back(socketRef);
            }
        } else {
            socketsToDestroy.swap(socketLifecycle->retiredSockets);
            if (socketRef) {
                socketsToDestroy.push_back(socketRef);
            }
        }
    }
    impl_->connected.store(false);
    impl_->connectionFailed.store(false);
    impl_->published.store(false);
    if (socketRef && socketRef->isOpen()) {
        socketRef->close();
    }
    socketsToDestroy.clear();
    impl_->clearRoomAndStream();
}

bool VdoSignaling::isConnected() const {
    return impl_->connected.load();
}

bool VdoSignaling::joinRoom(const RoomConfig &config) {
    const std::string roomId = sanitizeId(config.room, 30);
    if (roomId.empty()) {
        return false;
    }
    const std::string salt =
        config.salt.empty() ? std::string(versus::receiver::detail::kDefaultSalt) : config.salt;
    impl_->label = config.label;
    // One predicate for the disabled-password tokens, shared with the receive-URL parser: "no" is
    // accepted here exactly as it is accepted there. A caller that already disabled encryption (a
    // parsed password=false link) keeps that decision, even with an empty password.
    // setRoomState also forgets the pending play: it was sent on the previous socket, so it cannot
    // suppress the next request.
    impl_->setRoomState(roomId, config.password, salt,
                        config.encryptionDisabled || passwordIsDisabled(config.password));

    const Impl::Credentials creds = impl_->credentials();
    json msg;
    msg["request"] = "joinroom";
    msg["roomid"] = Impl::hashedRoomFor(creds, creds.roomId);
    return impl_->sendMessage(msg, "join-room");
}

void VdoSignaling::leaveRoom() {
    json msg;
    msg["leave"] = true;
    impl_->sendMessage(msg);
    impl_->clearRoom();
}

bool VdoSignaling::publish(const std::string &streamId, const std::string &label) {
    std::string newStreamId = sanitizeId(streamId.empty() ? generateStreamId() : streamId, 64);
    if (newStreamId.empty()) {
        newStreamId = generateStreamId();
    }
    impl_->setStreamState(newStreamId);
    impl_->label = label;

    const Impl::Credentials creds = impl_->credentials();
    const std::string hashedId = Impl::hashedStreamIdFor(creds, creds.streamId);
    spdlog::info("[Signaling] Publishing: streamBytes={} labelBytes={} encryptionDisabled={}",
                 creds.streamId.size(), impl_->label.size(), creds.encryptionDisabled);

    json msg;
    msg["request"] = "seed";
    msg["streamID"] = hashedId;
    if (!impl_->sendMessage(msg)) {
        return false;
    }
    impl_->published.store(true);

    // Check WebSocket state after publish
    std::shared_ptr<rtc::WebSocket> socketRef;
    {
        std::lock_guard<std::mutex> lock(impl_->socketLifecycle->mutex);
        socketRef = impl_->socketLifecycle->activeSocket;
    }
    if (socketRef) {
        spdlog::info("[Signaling] After publish: socket isOpen={}, bufferedAmount={}",
                     socketRef->isOpen(), socketRef->bufferedAmount());
    }
    return true;
}

void VdoSignaling::unpublish() {
    json msg;
    msg["unpublish"] = true;
    impl_->sendMessage(msg);
    impl_->published.store(false);
}

bool VdoSignaling::requestStream(const std::string &plainStreamId) {
    const std::string plain = sanitizeId(plainStreamId, 64);
    if (plain.empty()) {
        return false;
    }
    const std::string playId = plannedPlayStreamId(plain);
    // A duplicate play makes the service hand the publisher a second offer for this viewer, which
    // then has to be torn down again. The comparison is on the play id, not the plain id: a password
    // or salt change produces a different id for the same stream and must not be suppressed.
    if (impl_->pendingViewerIsDuplicate(playId)) {
        return impl_->connected.load();
    }
    if (!impl_->connected.load()) {
        return false;
    }
    // The builder is the only source of the wire string, so the shape the tests assert is the shape
    // the socket sends.
    const json msg = json::parse(buildPlayMessage(playId));
    if (!impl_->sendMessage(msg, "play")) {
        return false;
    }
    impl_->rememberPendingViewerStreamId(playId);
    // The play id is the plain id plus the six-hex salt suffix derived from the password, so it is a
    // stream secret: name the stream, mask the suffix, never print the key.
    const std::string maskedPlayId =
        plain + std::string(playId.size() > plain.size() ? playId.size() - plain.size() : 0, '*');
    spdlog::info("[Signaling] Requesting stream {} (play id {})", plain, maskedPlayId);
    return true;
}

std::string VdoSignaling::plannedRoomId() const {
    const Impl::Credentials creds = impl_->credentials();
    return Impl::hashedRoomFor(creds, creds.roomId);
}

std::string VdoSignaling::plannedPlayStreamId(std::string_view plainStreamId) const {
    const Impl::Credentials creds = impl_->credentials();
    return viewerPlayStreamId(plainStreamId, creds.password, creds.salt, creds.encryptionDisabled);
}

void VdoSignaling::stopStream() {
    // The service has no "stop watching" message: a viewer stops by closing the peer. Forgetting
    // the target here only stops requestStream from treating a later call as a duplicate.
    impl_->clearPendingViewerStreamId();
}

std::string VdoSignaling::pendingViewerStreamId() const {
    return impl_->pendingViewerStreamIdSnapshot();
}

bool VdoSignaling::sendOffer(const SignalOffer &offer) {
    json desc;
    desc["type"] = "offer";
    desc["sdp"] = offer.sdp;

    const Impl::Credentials creds = impl_->credentials();
    json msg;
    msg["UUID"] = offer.uuid;
    msg["session"] = offer.session;
    // The wire id is sanitized before it is hashed: publish() sanitizes, so an id pasted with
    // punctuation ("rasta.face") used to go out verbatim while the stream was seeded under
    // "rasta_face", and the viewer asked for a stream nobody published (628a769). Derived from this
    // message's own `creds`, the same snapshot that encrypts the SDP below.
    msg["streamID"] = Impl::wireStreamIdFor(creds, offer.streamId);
    if (creds.encryptionDisabled) {
        spdlog::info("[Signaling] Sending offer WITHOUT encryption");
        msg["description"] = desc;
    } else {
        std::string encrypted;
        std::string vector;
        auto pass = effectivePassword(creds.password, creds.encryptionDisabled);
        spdlog::info("[Signaling] Encrypting offer with key derived from: pass='{}' + salt='{}'",
                     pass.empty() ? "(empty)" : "(set)", creds.salt);
        if (aesEncryptCbc(desc.dump(), pass + creds.salt, encrypted, vector)) {
            msg["description"] = encrypted;
            msg["vector"] = vector;
            spdlog::info("[Signaling] Sending encrypted offer, vector={}", vector);
        } else {
            impl_->reportEncryptionFailure("offer SDP");
            return false;
        }
    }
    return impl_->sendMessage(msg, "offer");
}

bool VdoSignaling::sendAnswer(const SignalAnswer &answer) {
    const Impl::Credentials creds = impl_->credentials();
    json desc;
    desc["type"] = "answer";
    desc["sdp"] = answer.sdp;

    // No fabricated id: sanitize before checking emptiness so a punctuation-only streamId does not
    // collapse to "" and emit hashedStreamId("") (review 02#11).
    const std::string streamIdToSend =
        answerStreamId(sanitizeId(answer.streamId, 64), creds.streamId);

    json msg;
    msg["UUID"] = answer.uuid;
    msg["session"] = answer.session;
    if (!streamIdToSend.empty()) {
        // Same `creds` snapshot that encrypts the SDP below, so one message never mixes two pairs.
        msg["streamID"] = Impl::wireStreamIdFor(creds, streamIdToSend);
    }
    if (creds.encryptionDisabled) {
        msg["description"] = desc;
    } else {
        std::string encrypted;
        std::string vector;
        auto pass = effectivePassword(creds.password, creds.encryptionDisabled);
        if (aesEncryptCbc(desc.dump(), pass + creds.salt, encrypted, vector)) {
            msg["description"] = encrypted;
            msg["vector"] = vector;
        } else {
            impl_->reportEncryptionFailure("answer SDP");
            return false;
        }
    }
    return impl_->sendMessage(msg, "answer");
}

bool VdoSignaling::sendCandidate(const SignalCandidate &candidate) {
    const Impl::Credentials creds = impl_->credentials();
    json candidatePayload;
    candidatePayload["candidate"] = candidate.candidate;
    candidatePayload["sdpMid"] = candidate.mid;
    candidatePayload["sdpMLineIndex"] = candidate.mlineIndex;

    json msg;
    msg["UUID"] = candidate.uuid;
    msg["session"] = candidate.session;
    msg["type"] = candidate.type.empty() ? creds.candidateType : candidate.type;
    msg["candidate"] = candidatePayload;
    if (!creds.encryptionDisabled) {
        std::string encrypted;
        std::string vector;
        auto pass = effectivePassword(creds.password, creds.encryptionDisabled);
        if (aesEncryptCbc(candidatePayload.dump(), pass + creds.salt, encrypted, vector)) {
            msg["candidate"] = encrypted;
            msg["vector"] = vector;
        } else {
            impl_->reportEncryptionFailure("ICE candidate");
            return false;
        }
    }
    return impl_->sendMessage(msg, "candidate");
}

void VdoSignaling::setCandidateType(const std::string &type) {
    std::lock_guard<std::mutex> lock(impl_->credentialMutex);
    impl_->candidateType = type;
}

void VdoSignaling::setPassword(const std::string &password) {
    // One rule with the parser and joinRoom: the tokens that mean "this link has no password" are the
    // same everywhere, so setPassword("no") must not hash the literal string.
    // Single lock so concurrent setPassword/setSalt calls cannot overwrite each other.
    std::lock_guard<std::mutex> lock(impl_->credentialMutex);
    impl_->password = password;
    impl_->encryptionDisabled = passwordIsDisabled(password);
    impl_->viewerStreamId.clear();
}

void VdoSignaling::setSalt(const std::string &salt) {
    const std::string value =
        salt.empty() ? std::string(versus::receiver::detail::kDefaultSalt) : salt;
    std::lock_guard<std::mutex> lock(impl_->credentialMutex);
    impl_->salt = value;
    impl_->viewerStreamId.clear();
}

void VdoSignaling::disableEncryption() {
    std::lock_guard<std::mutex> lock(impl_->credentialMutex);
    impl_->encryptionDisabled = true;
    impl_->viewerStreamId.clear();
}

std::string VdoSignaling::getViewUrl() const {
    const Impl::Credentials creds = impl_->credentials();
    if (creds.streamId.empty()) {
        return "";
    }
    std::string url = "https://vdo.ninja/?view=" + urlEncode(creds.streamId);
    if (!creds.roomId.empty()) {
        url += "&room=" + urlEncode(creds.roomId) + "&solo";
    }
    if (creds.encryptionDisabled) {
        url += "&password=false";
    } else if (!creds.password.empty()) {
        url += "&password=" + urlEncode(creds.password);
    }
    return url;
}

std::string VdoSignaling::getStreamId() const {
    return impl_->credentials().streamId;
}

std::string VdoSignaling::getRoomId() const {
    return impl_->credentials().roomId;
}

std::string VdoSignaling::sanitizeStreamId(const std::string &streamId) {
    return sanitizeId(streamId, 64);
}

std::string VdoSignaling::wireStreamIdFor(const std::string &streamId) const {
    // Thin wrapper for a caller that holds no snapshot yet (the ported test): it takes exactly one here,
    // so the fallback id and the hash still come from the same password and salt.
    return Impl::wireStreamIdFor(impl_->credentials(), streamId);
}

void VdoSignaling::onConnected(ConnectedCallback cb) { impl_->onConnected = std::move(cb); }
void VdoSignaling::onDisconnected(DisconnectedCallback cb) { impl_->onDisconnected = std::move(cb); }
void VdoSignaling::onError(ErrorCallback cb) { impl_->onError = std::move(cb); }
void VdoSignaling::onAlert(AlertCallback cb) { impl_->onAlert = std::move(cb); }
void VdoSignaling::onOffer(OfferCallback cb) { impl_->onOffer = std::move(cb); }
void VdoSignaling::onAnswer(AnswerCallback cb) { impl_->onAnswer = std::move(cb); }
void VdoSignaling::onCandidate(CandidateCallback cb) { impl_->onCandidate = std::move(cb); }
void VdoSignaling::onOfferRequest(OfferRequestCallback cb) { impl_->onOfferRequest = std::move(cb); }
void VdoSignaling::onIceRestartRequest(IceRestartRequestCallback cb) { impl_->onIceRestartRequest = std::move(cb); }
void VdoSignaling::onPeerCleanup(PeerCleanupCallback cb) { impl_->onPeerCleanup = std::move(cb); }
void VdoSignaling::onListing(ListingCallback cb) { impl_->onListing = std::move(cb); }
void VdoSignaling::onRoomVideoAdded(RoomVideoCallback cb) { impl_->onRoomVideoAdded = std::move(cb); }
void VdoSignaling::onRoomVideoRemoved(RoomVideoCallback cb) { impl_->onRoomVideoRemoved = std::move(cb); }
void VdoSignaling::onRoomPresence(RoomPresenceCallback cb) { impl_->onRoomPresence = std::move(cb); }

}  // namespace versus::signaling