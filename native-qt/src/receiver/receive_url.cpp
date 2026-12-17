#include "versus/receiver/receive_url.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <string>

namespace versus::receiver {

namespace {


// Hosts the service considers "VDO.Ninja": the official domains and anything under them.
constexpr const char *kVdoHosts[] = {"vdo.ninja", "obs.ninja", "rtc.ninja", "socialstream.ninja"};

std::string toLower(std::string_view value)
{
    std::string out(value);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return out;
}

std::string trim(const std::string &value)
{
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}


int hexValue(unsigned char ch)
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    return -1;
}

// Percent-decoding only. A raw '+' stays '+': the password is hashed as
// encodeURIComponent(password), so treating '+' as a space would derive a different salted id and
// the connection would never be offered.
std::string percentDecode(std::string_view value)
{
    std::string out;
    out.reserve(value.size());
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '%' && i + 2 < value.size()) {
            const int high = hexValue(static_cast<unsigned char>(value[i + 1]));
            const int low = hexValue(static_cast<unsigned char>(value[i + 2]));
            if (high >= 0 && low >= 0) {
                out.push_back(static_cast<char>((high << 4) | low));
                i += 2;
                continue;
            }
        }
        out.push_back(value[i]);
    }
    return out;
}

// A bare `wss=` value is a host or host:port and nothing else. Without this, wsUrlHost() happily
// returns a host for "foo/bar" or "foo@bar" (it strips the path and the userinfo), so a malformed
// handshake target parsed cleanly and only failed later as an opaque connect error (review 02#15).
bool bareHandshakeHostIsValid(const std::string &value)
{
    if (value.empty() || value.size() > 253) {
        return false;
    }
    // Anything that belongs to a URL's path, query, fragment or userinfo, plus whitespace and the
    // Windows path separator, means this is not a bare host.
    if (value.find_first_of("/?#@\\ \t\r\n") != std::string::npos) {
        return false;
    }
    // A bracketed IPv6 literal carries colons of its own, so the brackets decide where the host ends
    // before any port separator is looked for.
    std::string host = value;
    std::size_t portStart = std::string::npos;
    if (!value.empty() && value.front() == '[') {
        const std::size_t close = value.find(']');
        if (close == std::string::npos || close == 1) {
            return false;
        }
        host = value.substr(0, close + 1);
        if (close + 1 < value.size()) {
            if (value[close + 1] != ':') {
                return false;
            }
            portStart = close + 2;
        }
        for (const char ch : value.substr(1, close - 1)) {
            const bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                             (ch >= 'A' && ch <= 'F') || ch == ':' || ch == '.';
            if (!hex) {
                return false;
            }
        }
    } else if (const std::size_t colon = value.find(':'); colon != std::string::npos) {
        host = value.substr(0, colon);
        portStart = colon + 1;
    }
    if (portStart != std::string::npos) {
        const std::string port = value.substr(portStart);
        if (port.empty() || port.size() > 5) {
            return false;
        }
        for (const char digit : port) {
            if (digit < '0' || digit > '9') {
                return false;
            }
        }
        const int number = std::stoi(port);
        if (number < 1 || number > 65535) {
            return false;
        }
    }
    if (host.empty()) {
        return false;
    }
    // An IPv6 literal must be bracketed and non-empty; its contents were checked above.
    if (host.front() == '[') {
        return host.back() == ']' && host.size() > 2;
    }
    if (host.front() == '.' || host.back() == '.' || host.find("..") != std::string::npos) {
        return false;
    }
    for (const char ch : host) {
        const bool allowed = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                             (ch >= '0' && ch <= '9') || ch == '.' || ch == '-';
        if (!allowed) {
            return false;
        }
    }
    // A label may not start or end with a hyphen.
    return host.front() != '-' && host.back() != '-' &&
           host.find(".-") == std::string::npos && host.find("-.") == std::string::npos;
}

// Host part of an absolute ws(s):// URL, lowercased, without userinfo or port.
std::string wsUrlHost(const std::string &url)
{
    const std::size_t scheme = url.find("://");
    if (scheme == std::string::npos) {
        return {};
    }
    std::string authority = url.substr(scheme + 3);
    const std::size_t end = authority.find_first_of("/?#");
    if (end != std::string::npos) {
        authority.resize(end);
    }
    if (const std::size_t at = authority.rfind('@'); at != std::string::npos) {
        authority = authority.substr(at + 1);
    }
    if (authority.rfind('[', 0) == 0) {
        const std::size_t close = authority.find(']');
        if (close != std::string::npos) {
            return toLower(authority.substr(0, close + 1));
        }
    }
    if (const std::size_t colon = authority.find(':'); colon != std::string::npos) {
        authority.resize(colon);
    }
    return toLower(authority);
}

bool hostIsLoopback(const std::string &host)
{
    const std::string lowered = toLower(host);
    return lowered == "127.0.0.1" || lowered == "localhost" || lowered == "::1" ||
           lowered == "[::1]";
}

bool hostIsVdo(std::string host)
{
    host = toLower(host);
    if (host.empty()) {
        return false;
    }
    for (const char *candidate : kVdoHosts) {
        if (host == candidate) {
            return true;
        }
        const std::string suffix = std::string(".") + candidate;
        if (host.size() > suffix.size() &&
            host.compare(host.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return true;
        }
    }
    return false;
}

// Query and fragment parameters, last one wins. The fragment is parsed on its own so a fragment
// value can never leak into a query-derived id.
using ParameterMap = std::map<std::string, std::string>;

void collectParameters(std::string_view text, ParameterMap &into)
{
    std::string normalized(text);
    // The service also accepts '?' inside fragment parameters.
    std::replace(normalized.begin(), normalized.end(), '?', '&');
    std::size_t start = 0;
    while (start <= normalized.size()) {
        const std::size_t end = normalized.find('&', start);
        const std::string_view pair = std::string_view(normalized).substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (!pair.empty()) {
            const std::size_t equals = pair.find('=');
            const std::string key = toLower(trim(std::string(pair.substr(0, equals))));
            const std::string value =
                equals == std::string_view::npos ? std::string() : std::string(pair.substr(equals + 1));
            if (!key.empty()) {
                into[key] = value;
            }
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
}

std::string firstOf(const ParameterMap &parameters, std::initializer_list<const char *> keys)
{
    for (const char *key : keys) {
        const auto it = parameters.find(key);
        if (it != parameters.end() && !it->second.empty()) {
            return percentDecode(it->second);
        }
    }
    return {};
}

}  // namespace

std::optional<ReceiveUrl> parseReceiveUrl(std::string_view input)
{
    const std::string text = trim(std::string(input));
    const std::size_t schemeEnd = text.find("://");
    if (schemeEnd == std::string::npos) {
        return std::nullopt;
    }
    const std::string scheme = toLower(text.substr(0, schemeEnd));
    if (scheme != "http" && scheme != "https") {
        return std::nullopt;
    }

    std::size_t authorityEnd = text.find_first_of("/?#", schemeEnd + 3);
    if (authorityEnd == std::string::npos) {
        authorityEnd = text.size();
    }
    std::string authority = text.substr(schemeEnd + 3, authorityEnd - schemeEnd - 3);
    if (const std::size_t at = authority.rfind('@'); at != std::string::npos) {
        authority = authority.substr(at + 1);
    }
    if (const std::size_t colon = authority.find(':'); colon != std::string::npos) {
        authority = authority.substr(0, colon);
    }
    if (!hostIsVdo(authority)) {
        return std::nullopt;
    }

    const std::string_view rest = std::string_view(text).substr(authorityEnd);
    const std::size_t queryOffset = rest.find('?');
    const std::size_t fragmentOffset = rest.find('#');

    // Query and fragment stay in separate maps: the fragment is the authoritative part of a share
    // link, and merging first then applying alias priority let a query alias win for the same value
    // (?view=old#v=new used to return "old"). Lookups below ask the fragment first.
    ParameterMap queryParameters;
    ParameterMap fragmentParameters;
    if (queryOffset != std::string_view::npos) {
        // The query ends at the fragment, and only if the '?' really precedes it: on "#?view=demo"
        // queryOffset > fragmentOffset, so the length would underflow and the read survived only
        // because substr clamps.
        if (fragmentOffset == std::string_view::npos || queryOffset < fragmentOffset) {
            const std::size_t queryEnd =
                fragmentOffset == std::string_view::npos ? rest.size() : fragmentOffset;
            collectParameters(rest.substr(queryOffset + 1, queryEnd - queryOffset - 1), queryParameters);
        }
    }
    if (fragmentOffset != std::string_view::npos) {
        collectParameters(rest.substr(fragmentOffset + 1), fragmentParameters);
    }
    const auto preferred = [&](std::initializer_list<const char *> keys) {
        const std::string fromFragment = firstOf(fragmentParameters, keys);
        return fromFragment.empty() ? firstOf(queryParameters, keys) : fromFragment;
    };

    ReceiveUrl url;
    const std::string rawStream = preferred({"view", "streamid", "v", "pull"});
    // One card plays one stream. A comma-separated multi-view link or a screenshare-qualified
    // `:s` id would make the choice arbitrary, so both are refused rather than guessed at.
    if (rawStream.find(',') != std::string::npos || rawStream.find(':') != std::string::npos) {
        return std::nullopt;
    }
    url.streamId = sanitizeStreamId(rawStream, 64);
    url.room = sanitizeStreamId(preferred({"room"}), 30);

    // `pasword` is the service's own misspelling, kept because links in the wild carry it.
    const std::string password = preferred({"password", "pasword", "pass", "pw", "p"});
    url.passwordDisabled = detail::passwordIsDisabled(password);
    url.password = url.passwordDisabled ? std::string() : password;

    // The salt is a hostname and is hashed verbatim, so it must not be sanitized like an id.
    const std::string salt = trim(preferred({"salt"}));
    url.salt = salt.empty() ? detail::kDefaultSalt : salt;

    // Tools disagree on the handshake-host key: the service accepts all four, and a dropped alias
    // means silently using the public host, which looks exactly like a working link that never gets
    // an offer.
    const std::string wss = trim(preferred({"wss", "wss2", "wss_host", "signaling", "server"}));
    if (!wss.empty()) {
        const std::string lowered = toLower(wss);
        const auto schemeEnd = lowered.find("://");
        const std::string scheme = schemeEnd == std::string::npos
                                       ? std::string()
                                       : lowered.substr(0, schemeEnd);
        if (scheme == "ws") {
            // A plaintext handshake is only ever legitimate against a local test server.
            if (!hostIsLoopback(wsUrlHost(wss))) {
                return std::nullopt;
            }
            url.wss = wss;
        } else if (scheme == "wss") {
            // wss:// with no host passes the scheme test and would become a handshake target of
            // "wss://", which fails much later as an opaque connect error.
            if (wsUrlHost(wss).empty()) {
                return std::nullopt;
            }
            url.wss = wss;
        } else if (schemeEnd == std::string::npos) {
            if (!bareHandshakeHostIsValid(wss)) {
                return std::nullopt;
            }
            // A bare host is the documented short form; anything with a scheme we do not speak is
            // refused instead of being rewritten into "wss://https://…", which would only fail
            // later as an opaque connect error.
            url.wss = "wss://" + wss;
        } else {
            return std::nullopt;
        }
    }

    if (url.streamId.empty() && url.room.empty()) {
        return std::nullopt;
    }
    return url;
}

std::string desaltStreamId(std::string_view listed, std::string_view password, std::string_view salt,
                           bool passwordDisabled)
{
    // Strip on the raw, trimmed id and sanitize afterwards, never the other way round: the
    // sanitizer caps at 64 characters, so sanitizing first truncates the six-hex suffix of a long
    // id, the compare fails, and the caller gets a hybrid that playStreamId salts a second time.
    std::string id = trim(std::string(listed));
    if (id.empty()) {
        return id;
    }
    const std::string suffix = detail::saltSuffix(password, salt, passwordDisabled);
    if (!suffix.empty() && id.size() > suffix.size() &&
        id.compare(id.size() - suffix.size(), suffix.size(), suffix) == 0) {
        id.resize(id.size() - suffix.size());
    }
    // Every return value is sanitized here, so a plain id from a listing and a plain id from
    // parseReceiveUrl agree: "guest-7" from either becomes "guest_7", and saltSuffix then appends
    // exactly one suffix. When the credentials disagree with whoever produced the listing the id is
    // still returned, just sanitized - truncating six characters that were never a suffix would
    // only hide the mismatch.
    return sanitizeStreamId(id, 64);
}

}  // namespace versus::receiver
