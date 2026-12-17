#include "versus/receiver/receiver_log.h"

#include "versus/diagnostics/utf8_paths.h"

#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace versus::receiver {

namespace {

#if defined(_WIN32)
// %LOCALAPPDATA% is a UTF-16 path. Reading it with the ANSI getenv truncates every code unit above
// 127, so a profile such as C:\Users<non-ASCII> becomes a path that cannot be opened; the wide API
// plus one explicit UTF-8 conversion at the boundary is what keeps it intact.
std::filesystem::path localAppDataPath()
{
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer.data(),
                                                 static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    buffer.resize(length);
    return std::filesystem::path(buffer);
}
#else
std::filesystem::path localAppDataPath()
{
    const char *localAppData = std::getenv("LOCALAPPDATA");
    if (localAppData == nullptr || *localAppData == '\0') {
        return {};
    }
    return std::filesystem::path(std::string(localAppData));
}
#endif

// One conversion point: everything this module hands out is UTF-8, never the ANSI codepage, because
// a log path ends up in a support bundle that a tester mails to someone else.
std::string pathToUtf8(const std::filesystem::path &path)
{
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

std::filesystem::path pathFromUtf8(std::string_view text)
{
    const std::u8string utf8(reinterpret_cast<const char8_t *>(text.data()), text.size());
    return std::filesystem::path(utf8);
}

std::string toLower(std::string_view value)
{
    std::string out(value);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return out;
}

std::string trimAsciiWhitespace(const std::string &value)
{
    const std::size_t first = value.find_first_not_of(" \t\r\n\f\v");
    if (first == std::string::npos) {
        return {};
    }
    const std::size_t last = value.find_last_not_of(" \t\r\n\f\v");
    return value.substr(first, last - first + 1);
}

bool isSecretParameter(const std::string &key)
{
    const std::string lowered = toLower(key);
    return lowered == "password" || lowered == "pasword" || lowered == "pass" ||
           lowered == "pw" || lowered == "p" || lowered == "token" || lowered == "auth" ||
           // ICE credentials, and the generic names a service may use for a shared secret.
           lowered == "credential" || lowered == "credentials" || lowered == "secret" ||
           // `salt` salts the derived stream id: publishing it is as good as publishing the password.
           lowered == "salt" || lowered == "stun" || lowered == "turn";
}

// Where the authority of a URI starts and ends, or npos when the string has none. A URIs authority
// is only the part between the scheme and the first '/', '?' or '#': everything after that is path,
// query or fragment data, where an '@' is not userinfo and must survive.
struct AuthorityRange {
    std::size_t begin = std::string::npos;
    std::size_t end = std::string::npos;
};

AuthorityRange authorityRange(const std::string &value)
{
    AuthorityRange range;
    std::size_t start = std::string::npos;
    const std::size_t schemeEnd = value.find("://");
    if (schemeEnd != std::string::npos) {
        start = schemeEnd + 3;
    } else {
        // turn:user:pass@host and stun:host carry the authority directly after the scheme colon.
        static const char *const kSchemes[] = {"turn:", "turns:", "stun:", "stuns:"};
        const std::string lowered = toLower(value.substr(0, 6));
        for (const char *scheme : kSchemes) {
            const std::string name(scheme);
            if (lowered.rfind(name, 0) == 0) {
                start = name.size();
                break;
            }
        }
    }
    if (start == std::string::npos || start >= value.size()) {
        return range;
    }
    range.begin = start;
    range.end = value.find_first_of("/?#", start);
    if (range.end == std::string::npos) {
        range.end = value.size();
    }
    return range;
}

// user:password@host -> host, inside the authority only. An '@' in the path or a query value is
// data; treating it as userinfo would mangle the line and hide which link was opened.
std::string dropUserInfo(const std::string &value)
{
    const AuthorityRange range = authorityRange(value);
    if (range.begin == std::string::npos) {
        return value;
    }
    const std::size_t at = value.rfind('@', range.end - 1);
    if (at == std::string::npos || at < range.begin) {
        return value;
    }
    return value.substr(0, range.begin) + value.substr(at + 1);
}

// A parameter group (one '&'-separated run) may itself contain '?'-separated parameter lists
// because parseReceiveUrl() normalizes '?' to '&' in both query and fragment sections. Once a
// secret key appears, the remainder of the group is its value - a literal '?' in a password cannot
// be told from a separator, so masking stops at '&' rather than at the next '?'.
std::string redactFragmentGroup(const std::string &group)
{
    std::string out;
    std::size_t position = 0;
    while (position <= group.size()) {
        const std::size_t separator = group.find('?', position);
        const std::string part =
            group.substr(position, separator == std::string::npos ? std::string::npos
                                                                  : separator - position);
        const std::size_t equals = part.find('=');
        const std::string key =
            trimAsciiWhitespace(equals == std::string::npos ? part : part.substr(0, equals));
        if (isSecretParameter(key)) {
            out += key + "=***";
            return out;
        }
        out += part;
        if (separator == std::string::npos) {
            break;
        }
        out += '?';
        position = separator + 1;
    }
    return out;
}

// Masks the value of every secret parameter in one '&'-separated region. VDO.Ninja puts parameters
// after both '?' and '#', and parseReceiveUrl() also accepts '?'-separated pairs inside a query.
void redactParameterRegion(std::string &region)
{
    std::string rebuilt;
    std::size_t start = 0;
    while (start <= region.size()) {
        const std::size_t end = region.find('&', start);
        const std::string pair =
            region.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!pair.empty()) {
            rebuilt += redactFragmentGroup(pair);
        }
        if (end == std::string::npos) {
            break;
        }
        rebuilt += '&';
        start = end + 1;
    }
    region = rebuilt;
}

}  // namespace

std::string logDirectory()
{
    std::filesystem::path base = localAppDataPath();
    if (base.empty()) {
        // The throwing overload is the wrong tool on a machine whose TMP is unset or points at a
        // removed directory: a log path is not worth terminating the process over. An empty base
        // falls back to the working directory, which is where a relative log path already lands.
        std::error_code tempError;
        base = std::filesystem::temp_directory_path(tempError);
        if (tempError) {
            base = std::filesystem::current_path(tempError);
            if (tempError) {
                base.clear();
            }
        }
    }
    return pathToUtf8(base / "SpoutPut" / "logs");
}

std::string receiverLogDirectory()
{
    return pathToUtf8(pathFromUtf8(logDirectory()) / "receiver");
}

std::string receiverLogPath(int card, std::string_view runId)
{
    // The id names a file, so it must not be able to name a path: a caller passing "../.." or an
    // absolute fragment would otherwise aim the log anywhere on disk. Anything outside the safe
    // alphabet becomes "_", a "." or ".." id is refused, and an empty id keeps its documented
    // "default" - so a legitimate run id is untouched and a hostile one stays inside the directory.
    std::string id;
    id.reserve(runId.size());
    for (const char ch : runId) {
        const bool safe = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                          (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.';
        id.push_back(safe ? ch : '_');
    }
    if (id.empty() || id == "." || id == "..") {
        id = "default";
    }
    const std::filesystem::path directory = pathFromUtf8(receiverLogDirectory());
    return pathToUtf8(directory / ("card-" + std::to_string(card) + "-" + id + ".log"));
}

std::string redactUrl(std::string_view url)
{
    // Leading whitespace would hide the scheme from the turn:/stun: check below, so a "  turn:u:p@h"
    // ICE server URL would print its credentials. redactUrl is called on operator input, which can be
    // pasted.
    std::string text(url);
    text = trimAsciiWhitespace(text);
    // 1. Credentials in the authority (scheme://user:pass@host, turn:user:pass@host) are not
    //    parameters, so they are removed before anything is split.
    text = dropUserInfo(text);

    // 2. The query and the fragment are different parameter languages. A query is one '&'-separated
    //    list running from '?' up to '#' - a '?' inside it belongs to a value, so splitting on it
    //    printed the tail of a password in the clear. A fragment is a list where a '?' does start
    //    another one, because VDO.Ninja links frequently put their whole payload there.
    const std::size_t firstSeparator = text.find_first_of("?#");
    if (firstSeparator == std::string::npos) {
        return text;
    }
    const std::string head = text.substr(0, firstSeparator);

    std::string rebuilt;
    std::size_t position = firstSeparator;
    while (position < text.size()) {
        const char separator = text[position];
        if (separator == '?') {
            const std::size_t end = text.find('#', position + 1);
            std::string part =
                text.substr(position + 1, end == std::string::npos ? std::string::npos
                                                                   : end - position - 1);
            redactParameterRegion(part);
            rebuilt += '?';
            rebuilt += part;
            position = end == std::string::npos ? text.size() : end;
            continue;
        }
        // Fragment: '&'-separated groups, each of which may hold '?'-separated lists. A group that
        // starts a secret masks the whole group, so a password containing '?' is fully hidden.
        const std::size_t next = text.find('#', position + 1);
        const std::string fragment =
            text.substr(position + 1, next == std::string::npos ? std::string::npos
                                                                : next - position - 1);
        std::string redactedFragment;
        std::size_t groupStart = 0;
        while (groupStart <= fragment.size()) {
            const std::size_t groupEnd = fragment.find('&', groupStart);
            const std::string group =
                fragment.substr(groupStart, groupEnd == std::string::npos ? std::string::npos
                                                                          : groupEnd - groupStart);
            redactedFragment += redactFragmentGroup(group);
            if (groupEnd == std::string::npos) {
                break;
            }
            redactedFragment += '&';
            groupStart = groupEnd + 1;
        }
        rebuilt += '#';
        rebuilt += redactedFragment;
        position = next == std::string::npos ? text.size() : next;
    }
    return head + rebuilt;
}

std::string formatReceiverLogLine(const ReceiverLogEvent &event)
{
    std::string line = "card=" + std::to_string(event.card);
    line += " code=" + event.code;
    if (event.pid != 0) {
        line += " pid=" + std::to_string(event.pid);
    }
    if (!event.url.empty()) {
        line += " url=" + redactUrl(event.url);
    }
    if (!event.sender.empty()) {
        line += " sender=" + event.sender;
    }
    if (!event.codec.empty()) {
        line += " codec=" + event.codec;
    }
    if (!event.decoderBackend.empty()) {
        line += " decoder=" + event.decoderBackend;
    }
    if (!event.resolution.empty()) {
        line += " resolution=" + event.resolution;
    }
    if (event.fps != 0) {
        line += " fps=" + std::to_string(event.fps);
    }
    if (event.bufferMs != 0) {
        line += " buffer_ms=" + std::to_string(event.bufferMs);
    }
    if (!event.errorCode.empty()) {
        line += " error_code=" + event.errorCode;
    }
    if (!event.note.empty()) {
        line += " note=" + event.note;
    }
    return line;
}

std::shared_ptr<spdlog::logger> makeReceiverLogger(const std::string &path, std::string_view name,
                                                   std::string *error)
{
    // Never null: a logger that cannot open its file is a logger with no sinks, which discards every
    // line. A null logger, by contrast, crashes the first caller inside spdlog (t196: 0xC0000005 in
    // logger::log_ with this == nullptr), and that is not a failure mode a logging path may have.
    if (error != nullptr) {
        error->clear();
    }
    try {
        const std::filesystem::path file = pathFromUtf8(path);
        if (file.has_parent_path()) {
            std::error_code directoryError;
            std::filesystem::create_directories(file.parent_path(), directoryError);
        }
        auto sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
            versus::diagnostics::spdlogFilename(path), kReceiverLogMaxBytes,
            kReceiverLogFileCount, true);
        auto logger = std::make_shared<spdlog::logger>(std::string(name), sink);
        // Flush on info so live support-bundle reads never capture a 4 KB stdio buffer tail ending
        // mid-line or drop recent diagnostic events before warn/error.
        logger->set_level(spdlog::level::debug);
        logger->flush_on(spdlog::level::info);
        return logger;
    } catch (const std::exception &failure) {
        if (error != nullptr) {
            *error = std::string(failure.what());
        }
    } catch (...) {
        if (error != nullptr) {
            *error = "the log sink refused the path";
        }
    }
    // Discards everything, and is a valid logger for any spdlog call site.
    return std::make_shared<spdlog::logger>(std::string(name));
}

}  // namespace versus::receiver
