#pragma once

#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <mbedtls/md.h>

// Receive-URL parsing for the viewer role.
//
// A receive card takes one pasted VDO.Ninja viewer/share link and must derive everything the
// handshake needs from it: which stream to play, which room to join, and the password/salt pair
// that the salted room and stream ids are derived from. Nothing here guesses: a link that cannot
// be resolved is rejected, because a wrong salt or password does not fail loudly on the live
// service, it simply never produces an offer (.research/0.3-receiver/vdo-protocol.md).
//
// Qt-free on purpose: spout-put-receiver.exe is a Qt-free process and this module is compiled into
// both the parent and the worker.

namespace versus::receiver {

namespace detail {

// The two defaults the service itself uses: an absent password is this default password, not "no
// salt", and the salt defaults to the official hostname. Defined once here and used by saltSuffix,
// desaltStreamId and the signalling layer, so the three cannot drift apart.
inline constexpr const char *kDefaultSalt = "vdo.ninja";
inline constexpr const char *kDefaultPassword = "someEncryptionKey123";

// The one rule for &password=false|0|off|no, shared by the parser and the signalling layer.
inline bool passwordIsDisabled(std::string_view password)
{
    std::string lowered(password);
    for (char &ch : lowered) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return lowered == "false" || lowered == "0" || lowered == "off" || lowered == "no";
}
inline std::string trimAscii(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = value.find_last_not_of(" \t\r\n");
    return std::string(value.substr(first, last - first + 1));
}

// encodeURIComponent leaves these alone; everything else is percent-escaped.
inline std::string jsEncodeURIComponent(const std::string &value)
{
    static const char *hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char ch : value) {
        const bool plain = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                           (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' ||
                           ch == '~' || ch == '!' || ch == '\'' || ch == '(' || ch == ')' ||
                           ch == '*';
        if (plain) {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('%');
            out.push_back(hex[(ch >> 4) & 0xf]);
            out.push_back(hex[ch & 0xf]);
        }
    }
    return out;
}

inline std::string sha256Hex(const std::string &input)
{
    std::vector<std::uint8_t> digest(32, 0);
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!info) {
        return {};
    }
    mbedtls_md_context_t context;
    mbedtls_md_init(&context);
    if (mbedtls_md_setup(&context, info, 0) != 0) {
        mbedtls_md_free(&context);
        return {};
    }
    mbedtls_md_starts(&context);
    mbedtls_md_update(&context, reinterpret_cast<const unsigned char *>(input.data()), input.size());
    mbedtls_md_finish(&context, digest.data());
    mbedtls_md_free(&context);

    static const char *hex = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (std::uint8_t byte : digest) {
        out.push_back(hex[(byte >> 4) & 0xf]);
        out.push_back(hex[byte & 0xf]);
    }
    return out;
}

// The six hex characters the service appends while a password is active, or empty when there is no
// salt at all. The one place the suffix is derived, so playStreamId and desaltStreamId cannot
// drift apart.
inline std::string saltSuffix(std::string_view password, std::string_view salt, bool passwordDisabled)
{
    if (passwordDisabled) {
        return {};
    }
    const std::string passwordText(password);
    if (passwordIsDisabled(passwordText)) {
        return {};
    }
    // An absent password is the service default password, not "no salt".
    const std::string effectivePassword =
        passwordText.empty() ? std::string(kDefaultPassword) : passwordText;
    const std::string effectiveSalt = salt.empty() ? std::string(kDefaultSalt) : std::string(salt);
    return sha256Hex(jsEncodeURIComponent(effectivePassword) + effectiveSalt).substr(0, 6);
}

}  // namespace detail


// Where a login link lives and what it names. An empty wss means "use the default handshake
// host"; an empty stream means the card plays whatever appears in the room listing.
struct ReceiveUrl {
    std::string streamId;   // plain, de-salted stream id from view/streamid/v/pull
    std::string room;       // plain room name
    std::string password;   // decoded password, already cleared when the link disables it
    std::string salt = "vdo.ninja";
    std::string wss;        // explicit handshake host override, e.g. wss://wss.vdo.ninja
    // The link said &password=false|0|off|no. This is not the same as an absent password: absent
    // means the service's default password (which still salts ids), disabled means no salt at all.
    bool passwordDisabled = false;
};

// Parses a pasted link. Returns std::nullopt for a non-http(s) scheme, a host that is not
// VDO.Ninja or one of its siblings/subdomains, or a link that names neither a stream nor a room.
// It also refuses a multi-stream link (`view=a,b`) and a screenshare-qualified id (`view=abc:s`),
// because one card plays exactly one stream and either form would make the choice arbitrary.
//
// Fragment parameters override query parameters, matching the way the service merges them.
// Percent escapes are decoded; a literal '+' is left alone, because the password is hashed as
// encodeURIComponent(password) and turning '+' into ' ' derives a different stream id.
//
// A plaintext `ws://` handshake host is accepted only for loopback (127.0.0.1, ::1, localhost),
// where a local test server lives; a `ws://` link naming any other host is rejected outright
// rather than quietly used or upgraded.
[[nodiscard]] std::optional<ReceiveUrl> parseReceiveUrl(std::string_view input);

// The one sanitizer rule for stream ids and room names, used by the parser here and by
// VdoSignaling, so a parsed id and a play id can never disagree about which characters survive:
// trim ASCII whitespace, keep [A-Za-z0-9_], replace everything else with '_', truncate.
//
// Defined in this header (rather than in the .cpp) because VdoSignaling is also compiled on its own
// by the signalling-lifecycle target, which does not link the receiver library.
inline std::string sanitizeStreamId(std::string_view value, std::size_t maxLength)
{
    const std::string trimmed = detail::trimAscii(value);
    std::string out;
    out.reserve(trimmed.size());
    for (char ch : trimmed) {
        const bool plain = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                           (ch >= '0' && ch <= '9') || ch == '_';
        out.push_back(plain ? ch : '_');
    }
    if (out.size() > maxLength) {
        out.resize(maxLength);
    }
    return out;
}

// The stream id an outbound "play" carries: the sanitized plain id plus the six hex characters the
// service appends while a password is active, i.e. sha256(encodeURIComponent(password) + salt)[0..6).
//
// The single derivation for both directions: the signalling layer's viewerPlayStreamId delegates
// here, and desaltStreamId removes the suffix this function adds, so a password/salt pair cannot
// mean one thing when sending and another when reading a listing back.
//
// An empty password means the service default password, not "no salt"; passwordDisabled is the
// &password=false case, which appends nothing. Header-inline for the same reason as the sanitizer.
inline std::string playStreamId(std::string_view plainStreamId, std::string_view password,
                                std::string_view salt, bool passwordDisabled = false)
{
    // Not const: the early return hands the caller this string and a const local would copy it.
    std::string plain = sanitizeStreamId(plainStreamId, 64);
    if (plain.empty()) {
        return plain;
    }
    const std::string suffix = detail::saltSuffix(password, salt, passwordDisabled);
    return suffix.empty() ? plain : plain + suffix;
}

// Removes the six hex characters that a room listing appends to every stream id when a password is
// active: the suffix is sha256(encodeURIComponent(password) + salt)[0..6).
//
// Without an active password, or with passwordDisabled set for a &password=false link, the id is
// returned as-is. When a password is active but the listed id does not end with the expected
// suffix, the id is also returned as-is: that means the credentials disagree with whoever produced
// the listing, and truncating six characters of a stream id that was never salted would only hide
// it.
[[nodiscard]] std::string desaltStreamId(std::string_view listed, std::string_view password,
                                         std::string_view salt, bool passwordDisabled = false);

}  // namespace versus::receiver
