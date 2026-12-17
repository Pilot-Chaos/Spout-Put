#include "versus/receiver/scene_setup_client.h"

#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>
#include <nlohmann/json.hpp>
#include <rtc/rtc.hpp>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>
#include <unordered_map>

#ifdef _WIN32
#include <windows.h>
#endif

namespace versus::receiver {

namespace {

using json = nlohmann::json;

constexpr const char *kSpoutInputKind = "spout_capture";
constexpr const char *kFallbackSenderLiteral = "usefirstavailablesender";
constexpr const char *kDefaultSceneName = "Spout Put Receiver";
constexpr const char *kDefaultSourcePrefix = "Spout Put Receiver";
constexpr size_t kMaxSpoutSenderBytes = 255;

std::string trimCopy(const std::string &s)
{
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string asciiLower(std::string text)
{
    for (char &c : text) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return text;
}

bool containsIgnoreCase(const std::string &text, const std::string &needle)
{
    return asciiLower(text).find(asciiLower(needle)) != std::string::npos;
}

// True for 127.0.0.0/8, ::1 (also bracketed or IPv4-mapped) and the name "localhost". Hostnames
// other than localhost are refused because resolving them could reach any machine.
bool isLoopbackHost(const std::string &rawHost)
{
    std::string host = trimCopy(rawHost);
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        host = host.substr(1, host.size() - 2);
    }
    host = asciiLower(host);
    if (host == "localhost" || host == "::1") {
        return true;
    }
    if (host.rfind("::ffff:", 0) == 0) {
        host = host.substr(7);
    }
    int octets[4] = {0, 0, 0, 0};
    int index = 0;
    int value = 0;
    bool digits = false;
    for (std::size_t i = 0; i <= host.size(); ++i) {
        const char c = i < host.size() ? host[i] : '.';
        if (c >= '0' && c <= '9') {
            if (digits && value == 0) {
                return false;  // Reject leading zeros; OS resolvers interpret them as octal.
            }
            value = value * 10 + (c - '0');
            digits = true;
            if (value > 255) {
                return false;
            }
        } else if (c == '.') {
            if (!digits || index >= 4) {
                return false;
            }
            octets[index++] = value;
            value = 0;
            digits = false;
        } else {
            return false;
        }
    }
    return index == 4 && octets[0] == 127;
}

// Bracket a bare IPv6 literal for the ws:// URL; the validator accepts ::1 without brackets.
std::string urlHost(const std::string &host)
{
    const bool bracketed = host.size() >= 2 && host.front() == '[' && host.back() == ']';
    if (!bracketed && host.find(':') != std::string::npos) {
        return "[" + host + "]";
    }
    return host;
}

std::string nonLoopbackHostError(const char *appName, const std::string &host)
{
    return std::string(appName) + " host '" + host +
           "' is not a loopback address. Use 127.0.0.1, ::1 or localhost, or enable "
           "'Allow non-loopback (LAN) connections' in Settings.";
}

std::string nonLoopbackHostWarning(const char *appName, const std::string &host, bool tokenSent)
{
    return std::string("Connecting to ") + appName + " at non-loopback host '" + host +
           "'; traffic is not protected by loopback" +
           (tokenSent ? " and the Streamlabs API token is sent without TLS." : ".");
}

std::string sha256Base64(const std::string &input)
{
    unsigned char hash[32] = {};
    mbedtls_sha256(reinterpret_cast<const unsigned char *>(input.data()), input.size(), hash, 0);

    size_t outLen = 0;
    mbedtls_base64_encode(nullptr, 0, &outLen, hash, sizeof(hash));
    std::string encoded(outLen, '\0');
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char *>(encoded.data()), encoded.size(),
                              &outLen, hash, sizeof(hash)) != 0) {
        return {};
    }
    encoded.resize(outLen);
    return encoded;
}

bool parseMajorMinor(const std::string &version, int *majorOut, int *minorOut)
{
    int major = 0;
    int minor = 0;
    char dot = 0;
    std::istringstream iss(version);
    if (!(iss >> major >> dot >> minor) || dot != '.') {
        return false;
    }
    *majorOut = major;
    *minorOut = minor;
    return true;
}

std::string randomSockJsPath()
{
    std::random_device rd;
    std::mt19937 gen(rd());
    std::uniform_int_distribution<int> serverDist(100, 999);
    static constexpr char kChars[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::uniform_int_distribution<size_t> charDist(0, sizeof(kChars) - 2);

    std::string session;
    session.reserve(8);
    for (int i = 0; i < 8; ++i) {
        session.push_back(kChars[charDist(gen)]);
    }
    return "/api/" + std::to_string(serverDist(gen)) + "/" + session + "/websocket";
}

class RtcWebSocketTransport final : public ISceneTransport {
  public:
    ~RtcWebSocketTransport() override { close(); }

    bool connect(const std::string &url,
                 std::chrono::milliseconds timeout,
                 std::string *errorOut) override
    {
        close();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            opened_ = false;
            closed_ = false;
            error_.clear();
            queue_.clear();
        }

        rtc::WebSocket::Configuration cfg;
        cfg.connectionTimeout = timeout;
        ws_ = std::make_shared<rtc::WebSocket>(cfg);

        ws_->onOpen([this]() {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                opened_ = true;
            }
            cv_.notify_all();
        });

        ws_->onClosed([this]() {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                closed_ = true;
            }
            cv_.notify_all();
        });

        ws_->onError([this](std::string err) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (error_.empty()) {
                    error_ = std::move(err);
                }
                closed_ = true;
            }
            cv_.notify_all();
        });

        ws_->onMessage([this](auto msg) {
            if (!std::holds_alternative<std::string>(msg)) {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                queue_.push_back(std::get<std::string>(msg));
            }
            cv_.notify_all();
        });

        try {
            ws_->open(url);
        } catch (const std::exception &ex) {
            if (errorOut) *errorOut = ex.what();
            close();
            return false;
        }

        std::unique_lock<std::mutex> lock(mutex_);
        const bool ready = cv_.wait_for(lock, timeout, [this]() { return opened_ || closed_; });
        if (!ready) {
            if (errorOut) *errorOut = "Connection timed out";
            lock.unlock();
            close();
            return false;
        }
        if (!opened_) {
            if (errorOut) {
                *errorOut = error_.empty() ? "Connection refused or closed" : error_;
            }
            lock.unlock();
            close();
            return false;
        }
        return true;
    }

    bool sendText(const std::string &message, std::string *errorOut) override
    {
        if (!ws_ || !ws_->isOpen()) {
            if (errorOut) *errorOut = "WebSocket is not open";
            return false;
        }
        try {
            ws_->send(message);
            return true;
        } catch (const std::exception &ex) {
            if (errorOut) *errorOut = ex.what();
            return false;
        }
    }

    bool receiveText(std::chrono::milliseconds timeout,
                     std::string *messageOut,
                     std::string *errorOut) override
    {
        std::unique_lock<std::mutex> lock(mutex_);
        const bool ok = cv_.wait_for(lock, timeout,
                                     [this]() { return !queue_.empty() || closed_; });
        if (!ok) {
            if (errorOut) *errorOut = "Timed out waiting for response";
            return false;
        }
        if (!queue_.empty()) {
            *messageOut = std::move(queue_.front());
            queue_.pop_front();
            return true;
        }
        if (errorOut) {
            *errorOut = error_.empty() ? "Connection closed by remote host" : error_;
        }
        return false;
    }

    void close() override
    {
        if (ws_) {
            try {
                ws_->close();
            } catch (...) {
                // Best-effort close; reset() below still releases the socket.
                (void)0;
            }
            // Give the WebSocket close handshake a brief window to flush cleanly so Streamlabs'
            // SockJS server releases the session immediately instead of holding a half-open socket.
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait_for(lock, std::chrono::milliseconds(250), [this]() { return closed_; });
            }
            ws_->resetCallbacks();
            ws_.reset();
        }
    }

  private:
    std::shared_ptr<rtc::WebSocket> ws_;
    std::mutex mutex_;
    std::condition_variable cv_;
    bool opened_ = false;
    bool closed_ = false;
    std::string error_;
    std::deque<std::string> queue_;
};

// --------------------------------------------------------------------------- OBS helpers --

struct ResolvedObsEndpoint {
    bool ok = false;
    std::string host;
    int port = 4455;
    std::string password;
    std::string error;
    std::string warning;
};

ResolvedObsEndpoint resolveObsEndpoint(const ObsConnectionConfig &obs, bool allowLan)
{
    ResolvedObsEndpoint out;
    if (obs.autoReadConfig) {
        const ObsDiskConfig disk = readObsWebSocketConfigFromDisk();
        if (!disk.found) {
            out.error = disk.error.empty()
                            ? "Could not find OBS WebSocket config.json. Enable WebSocket Server in "
                              "OBS (Tools -> WebSocket Server Settings) or use manual settings."
                            : disk.error;
            return out;
        }
        if (!disk.serverEnabled) {
            out.error = "OBS WebSocket server is disabled in OBS. Enable it in OBS "
                        "(Tools -> WebSocket Server Settings).";
            return out;
        }
        out.ok = true;
        out.host = "127.0.0.1";
        out.port = disk.port > 0 ? disk.port : 4455;
        out.password = disk.authRequired ? disk.password : std::string();
        return out;
    }

    const std::string host = trimCopy(obs.host);
    out.host = host.empty() ? "127.0.0.1" : host;
    if (!isLoopbackHost(out.host)) {
        if (!allowLan) {
            out.error = nonLoopbackHostError("OBS", out.host);
            return out;
        }
        out.warning = nonLoopbackHostWarning("OBS", out.host, false);
    }
    out.port = (obs.port > 0 && obs.port <= 65535) ? obs.port : 4455;
    out.password = obs.password;
    out.ok = true;
    return out;
}

class ObsSession {
  public:
    ObsSession(ISceneTransport *transport, std::chrono::milliseconds timeout)
        : transport_(transport), timeout_(timeout) {}

    bool connectAndIdentify(const ResolvedObsEndpoint &endpoint, std::string *errorOut)
    {
        const std::string url =
            "ws://" + urlHost(endpoint.host) + ":" + std::to_string(endpoint.port);
        std::string err;
        if (!transport_->connect(url, timeout_, &err)) {
            if (errorOut) {
                *errorOut = "Could not connect to OBS WebSocket at " + endpoint.host + ":" +
                            std::to_string(endpoint.port) + " (" + err +
                            "). Make sure OBS is running and WebSocket Server is enabled.";
            }
            return false;
        }

        std::string raw;
        if (!transport_->receiveText(timeout_, &raw, &err)) {
            if (errorOut) *errorOut = "OBS did not send Hello: " + err;
            return false;
        }

        json hello;
        try {
            hello = json::parse(raw);
        } catch (const std::exception &) {
            if (errorOut) *errorOut = "Invalid JSON received from OBS WebSocket";
            return false;
        }

        if (hello.value("op", -1) != 0 || !hello.contains("d")) {
            if (errorOut) *errorOut = "Unexpected OBS WebSocket handshake frame";
            return false;
        }

        const json &d = hello["d"];
        json identifyData = {
            {"rpcVersion", 1},
            {"eventSubscriptions", 0},
        };

        if (d.contains("authentication") && d["authentication"].is_object()) {
            if (endpoint.password.empty()) {
                if (errorOut) {
                    *errorOut = "OBS WebSocket requires a password, but none was provided.";
                }
                return false;
            }
            const std::string challenge = d["authentication"].value("challenge", "");
            const std::string salt = d["authentication"].value("salt", "");
            identifyData["authentication"] = computeObsAuthString(endpoint.password, salt, challenge);
        }

        const json identify = {{"op", 1}, {"d", identifyData}};
        if (!transport_->sendText(identify.dump(), &err)) {
            if (errorOut) *errorOut = "Failed to send Identify to OBS: " + err;
            return false;
        }

        if (!transport_->receiveText(timeout_, &raw, &err)) {
            if (errorOut) {
                *errorOut = "OBS WebSocket authentication failed or connection closed (" + err + ").";
            }
            return false;
        }

        json identified;
        try {
            identified = json::parse(raw);
        } catch (const std::exception &) {
            if (errorOut) *errorOut = "Invalid JSON in OBS Identified frame";
            return false;
        }

        if (identified.value("op", -1) != 2) {
            if (errorOut) *errorOut = "OBS WebSocket rejected Identify (check password).";
            return false;
        }
        return true;
    }

    bool request(const std::string &requestType,
                 const json &requestData,
                 json *responseDataOut,
                 int *statusCodeOut,
                 std::string *errorOut)
    {
        const std::string reqId = "sp-" + std::to_string(++nextId_);
        json payload = {
            {"op", 6},
            {"d",
             {
                 {"requestType", requestType},
                 {"requestId", reqId},
             }},
        };
        if (!requestData.is_null() && !requestData.empty()) {
            payload["d"]["requestData"] = requestData;
        }

        std::string err;
        if (!transport_->sendText(payload.dump(), &err)) {
            if (errorOut) *errorOut = "OBS send failed (" + requestType + "): " + err;
            return false;
        }

        const auto deadline = std::chrono::steady_clock::now() + timeout_;
        while (true) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining.count() <= 0) {
                if (errorOut) *errorOut = "OBS request timed out: " + requestType;
                return false;
            }
            std::string raw;
            if (!transport_->receiveText(remaining, &raw, &err)) {
                if (errorOut) {
                    *errorOut = "OBS receive failed (";
                    *errorOut += requestType;
                    *errorOut += "): ";
                    *errorOut += err;
                }
                return false;
            }
            json msg;
            try {
                msg = json::parse(raw);
            } catch (const std::exception &) {
                continue;
            }
            if (msg.value("op", -1) != 7 || !msg.contains("d")) {
                continue;
            }
            const json &d = msg["d"];
            if (d.value("requestId", "") != reqId) {
                continue;
            }
            const json status = d.value("requestStatus", json::object());
            const int code = status.value("code", 0);
            if (statusCodeOut) *statusCodeOut = code;
            if (!status.value("result", false)) {
                const std::string comment = status.value("comment", "");
                if (errorOut) {
                    *errorOut = "OBS " + requestType + " failed (code " + std::to_string(code) +
                                (comment.empty() ? ")" : ": " + comment + ")");
                }
                return false;
            }
            if (responseDataOut) {
                *responseDataOut = d.value("responseData", json::object());
            }
            return true;
        }
    }

  private:
    ISceneTransport *transport_;
    std::chrono::milliseconds timeout_;
    int nextId_ = 0;
};

// ------------------------------------------------------------------ Streamlabs helpers --

class StreamlabsSession {
  public:
    StreamlabsSession(ISceneTransport *transport, std::chrono::milliseconds timeout)
        : transport_(transport), timeout_(timeout) {}

    bool connectAndAuth(const StreamlabsConnectionConfig &cfg,
                        bool allowLan,
                        std::string *errorOut,
                        std::string *warningOut = nullptr)
    {
        const std::string host = trimCopy(cfg.host).empty() ? "127.0.0.1" : trimCopy(cfg.host);
        if (!isLoopbackHost(host)) {
            if (!allowLan) {
                if (errorOut) {
                    *errorOut = nonLoopbackHostError("Streamlabs", host);
                }
                return false;
            }
            if (warningOut) {
                *warningOut = nonLoopbackHostWarning("Streamlabs", host, true);
            }
        }
        if (trimCopy(cfg.token).empty()) {
            if (errorOut) {
                *errorOut = "Streamlabs API token is empty. Copy it from Streamlabs Desktop "
                            "(Settings -> Mobile -> Third Party Connections).";
            }
            return false;
        }

        const int port = (cfg.port > 0 && cfg.port <= 65535) ? cfg.port : 59650;
        const std::string url =
            "ws://" + urlHost(host) + ":" + std::to_string(port) + randomSockJsPath();

        std::string err;
        if (!transport_->connect(url, timeout_, &err)) {
            if (errorOut) {
                *errorOut = "Could not connect to Streamlabs Desktop at " + host + ":" +
                            std::to_string(port) + " (" + err +
                            "). Make sure Streamlabs Desktop is running and Third Party "
                            "Connections are enabled.";
            }
            return false;
        }

        // Wait for SockJS open frame ("o").
        const auto deadline = std::chrono::steady_clock::now() + timeout_;
        bool opened = false;
        while (!opened) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining.count() <= 0) {
                if (errorOut) *errorOut = "Timed out waiting for Streamlabs SockJS handshake.";
                return false;
            }
            std::string frame;
            if (!transport_->receiveText(remaining, &frame, &err)) {
                if (errorOut) *errorOut = "Streamlabs handshake failed: " + err;
                return false;
            }
            std::string closeReason;
            std::vector<std::string> msgs;
            if (!decodeSockJsFrame(frame, &msgs, &opened, &closeReason)) {
                if (errorOut) {
                    *errorOut = "Streamlabs closed connection during handshake" +
                                (closeReason.empty() ? "." : ": " + closeReason);
                }
                return false;
            }
            for (auto &m : msgs) {
                pendingMessages_.push_back(std::move(m));
            }
        }

        json authResult;
        if (!rpc("auth", "TcpServerService", json::array({cfg.token}), &authResult, &err)) {
            if (errorOut) {
                *errorOut = "Streamlabs authentication failed: " + err;
                if (containsIgnoreCase(err, "timed out")) {
                    *errorOut +=
                        " (Close any open Properties/Settings window in Streamlabs Desktop, or "
                        "toggle Third Party Connections off and back on.)";
                }
            }
            return false;
        }
        if (authResult.is_boolean() && !authResult.get<bool>()) {
            if (errorOut) *errorOut = "Streamlabs rejected the API token.";
            return false;
        }
        return true;
    }

    bool rpc(const std::string &method,
             const std::string &resource,
             const json &args,
             json *resultOut,
             std::string *errorOut)
    {
        const int id = ++nextId_;
        const json req = {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"method", method},
            {"params", {{"resource", resource}, {"args", args}}},
        };

        std::string err;
        if (!transport_->sendText(encodeSockJsFrame(req.dump()), &err)) {
            if (errorOut) *errorOut = "Streamlabs send failed (" + method + "): " + err;
            return false;
        }

        const auto deadline = std::chrono::steady_clock::now() + timeout_;
        while (true) {
            while (!pendingMessages_.empty()) {
                std::string raw = std::move(pendingMessages_.front());
                pendingMessages_.pop_front();
                json resp;
                try {
                    resp = json::parse(raw);
                } catch (const std::exception &) {
                    continue;
                }
                if (!resp.contains("id") || !resp["id"].is_number_integer() ||
                    resp["id"].get<int>() != id) {
                    continue;
                }
                if (resp.contains("error") && !resp["error"].is_null()) {
                    const std::string msg = resp["error"].is_object()
                                                ? resp["error"].value("message", resp["error"].dump())
                                                : resp["error"].dump();
                    if (errorOut) *errorOut = msg;
                    return false;
                }
                if (resultOut) {
                    *resultOut = resp.value("result", json());
                }
                return true;
            }

            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining.count() <= 0) {
                if (errorOut) *errorOut = "Streamlabs request timed out: " + method;
                return false;
            }
            std::string frame;
            if (!transport_->receiveText(remaining, &frame, &err)) {
                if (errorOut) {
                    *errorOut = "Streamlabs receive failed (";
                    *errorOut += method;
                    *errorOut += "): ";
                    *errorOut += err;
                }
                return false;
            }
            bool isOpen = false;
            std::string closeReason;
            std::vector<std::string> msgs;
            if (!decodeSockJsFrame(frame, &msgs, &isOpen, &closeReason)) {
                if (errorOut) {
                    *errorOut = "Streamlabs closed connection" +
                                (closeReason.empty() ? "." : ": " + closeReason);
                }
                return false;
            }
            for (auto &m : msgs) {
                pendingMessages_.push_back(std::move(m));
            }
        }
    }

  private:
    ISceneTransport *transport_;
    std::chrono::milliseconds timeout_;
    int nextId_ = 0;
    std::deque<std::string> pendingMessages_;
};

}  // namespace

std::string buildSourceName(const std::string &prefix, int slot1Based)
{
    const std::string cleanPrefix = trimCopy(prefix).empty() ? kDefaultSourcePrefix : trimCopy(prefix);
    return cleanPrefix + " " + std::to_string(std::max(1, slot1Based));
}

std::string validateSpoutSenderName(const std::string &name)
{
    const std::string trimmed = trimCopy(name);
    if (trimmed.empty()) {
        return "Spout sender name is empty.";
    }
    if (trimmed.size() > kMaxSpoutSenderBytes) {
        return "Spout sender name exceeds 255 bytes.";
    }
    if (asciiLower(trimmed) == kFallbackSenderLiteral) {
        return "Spout sender name cannot be the reserved fallback 'usefirstavailablesender'.";
    }
    for (unsigned char c : trimmed) {
        if (c < 0x20 || c == 0x7F) {
            return "Spout sender name contains control characters.";
        }
    }
    return {};
}

std::string computeObsAuthString(const std::string &password,
                                 const std::string &salt,
                                 const std::string &challenge)
{
    const std::string secret = sha256Base64(password + salt);
    return sha256Base64(secret + challenge);
}

ObsDiskConfig parseObsWebSocketConfigJson(const std::string &jsonText)
{
    ObsDiskConfig cfg;
    json root;
    try {
        root = json::parse(jsonText);
    } catch (const std::exception &) {
        cfg.error = "OBS WebSocket config.json could not be parsed.";
        return cfg;
    }
    if (!root.is_object()) {
        cfg.error = "OBS WebSocket config.json is not a JSON object.";
        return cfg;
    }
    // nlohmann's value<T>() throws type_error when a present key has the wrong type; a corrupt or
    // future-schema config must produce an error here rather than escape into the worker thread.
    try {
        cfg.serverEnabled = root.value("server_enabled", false);
        cfg.authRequired = root.value("auth_required", false);
        cfg.port = root.value("server_port", 4455);
        cfg.password = root.value("server_password", "");
    } catch (const std::exception &) {
        cfg.error = "OBS WebSocket config.json has an unexpected value type (expected booleans "
                    "for server_enabled/auth_required, a number for server_port, and a string "
                    "for server_password).";
        return cfg;
    }
    cfg.found = true;
    return cfg;
}

ObsDiskConfig readObsWebSocketConfigFromDisk()
{
    ObsDiskConfig cfg;
#ifdef _WIN32
    wchar_t appData[MAX_PATH] = {};
    const DWORD len = GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        cfg.error = "APPDATA environment variable is not available.";
        return cfg;
    }
    const std::filesystem::path configPath =
        std::filesystem::path(appData) / L"obs-studio" / L"plugin_config" / L"obs-websocket" /
        L"config.json";
#else
    const char *home = std::getenv("HOME");
    if (!home) {
        cfg.error = "HOME environment variable is not available.";
        return cfg;
    }
    const std::filesystem::path configPath =
        std::filesystem::path(home) / ".config" / "obs-studio" / "plugin_config" /
        "obs-websocket" / "config.json";
#endif

    std::ifstream in(configPath, std::ios::binary);
    if (!in.is_open()) {
        cfg.error = "OBS WebSocket config.json not found. Enable WebSocket Server in OBS "
                    "(Tools -> WebSocket Server Settings) or switch to manual settings.";
        return cfg;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return parseObsWebSocketConfigJson(ss.str());
}

std::string encodeSockJsFrame(const std::string &jsonPayload)
{
    return json::array({jsonPayload}).dump();
}

bool decodeSockJsFrame(const std::string &frame,
                       std::vector<std::string> *messagesOut,
                       bool *isOpenOut,
                       std::string *closeReasonOut)
{
    if (isOpenOut) *isOpenOut = false;
    if (frame.empty()) {
        return true;
    }
    const char type = frame[0];
    if (type == 'o') {
        if (isOpenOut) *isOpenOut = true;
        return true;
    }
    if (type == 'h') {
        return true;  // heartbeat
    }
    if (type == 'c') {
        if (closeReasonOut) {
            try {
                const json arr = json::parse(frame.substr(1));
                if (arr.is_array() && arr.size() >= 2 && arr[1].is_string()) {
                    *closeReasonOut = arr[1].get<std::string>();
                }
            } catch (...) {
                // Keep the default close reason when the close frame has no parseable JSON.
                return false;
            }
        }
        return false;
    }
    if (type == 'a') {
        try {
            const json arr = json::parse(frame.substr(1));
            if (arr.is_array() && messagesOut) {
                for (const auto &item : arr) {
                    if (item.is_string()) {
                        messagesOut->push_back(item.get<std::string>());
                    }
                }
            }
        } catch (...) {
            // Drop unparseable SockJS frames; returning true keeps the read loop alive.
            return true;
        }
        return true;
    }
    return true;
}

static SceneSetupResult testObsConnectionImpl(const ObsConnectionConfig &obsConfig,
                                              ISceneTransport *transport,
                                              std::chrono::milliseconds timeout,
                                              bool allowLan)
{
    SceneSetupResult result;
    const ResolvedObsEndpoint endpoint = resolveObsEndpoint(obsConfig, allowLan);
    if (!endpoint.ok) {
        result.error = endpoint.error;
        return result;
    }
    if (!endpoint.warning.empty()) {
        result.warnings.push_back(endpoint.warning);
    }

    std::unique_ptr<RtcWebSocketTransport> owned;
    if (!transport) {
        owned = std::make_unique<RtcWebSocketTransport>();
        transport = owned.get();
    }

    ObsSession session(transport, timeout);
    if (!session.connectAndIdentify(endpoint, &result.error)) {
        return result;
    }

    json versionResp;
    if (!session.request("GetVersion", json::object(), &versionResp, nullptr, &result.error)) {
        transport->close();
        return result;
    }

    const std::string obsVersion = versionResp.value("obsVersion", "unknown");
    const std::string wsVersion = versionResp.value("obsWebSocketVersion", "");
    int major = 0;
    int minor = 0;
    if (!parseMajorMinor(wsVersion, &major, &minor) || major < 5) {
        result.error = "OBS WebSocket 5.x or newer is required (detected: " +
                       (wsVersion.empty() ? "unknown" : wsVersion) + ").";
        transport->close();
        return result;
    }

    json kindsResp;
    if (!session.request("GetInputKindList", json::object(), &kindsResp, nullptr, &result.error)) {
        transport->close();
        return result;
    }

    bool hasSpout = false;
    if (kindsResp.contains("inputKinds") && kindsResp["inputKinds"].is_array()) {
        for (const auto &k : kindsResp["inputKinds"]) {
            if (k.is_string() && k.get<std::string>() == kSpoutInputKind) {
                hasSpout = true;
                break;
            }
        }
    }
    transport->close();

    if (!hasSpout) {
        result.error = "Connected to OBS " + obsVersion +
                       ", but the Spout2 plugin (spout_capture) is not loaded.";
        return result;
    }

    result.ok = true;
    result.summary = "Connected to OBS " + obsVersion + " (obs-websocket " + wsVersion +
                     ", Spout plugin ready).";
    return result;
}

SceneSetupResult testObsConnection(const ObsConnectionConfig &obsConfig,
                                   ISceneTransport *transport,
                                   std::chrono::milliseconds timeout,
                                   bool allowLan)
{
    try {
        return testObsConnectionImpl(obsConfig, transport, timeout, allowLan);
    } catch (const std::exception &ex) {
        if (transport) {
            try {
                transport->close();
            } catch (...) {
                // Best-effort close; the caller still gets the error below.
                (void)0;
            }
        }
        SceneSetupResult result;
        result.error = "OBS WebSocket response could not be processed: " + std::string(ex.what());
        return result;
    }
}

static SceneSetupResult runObsSceneSetupImpl(const SceneSetupConfig &config,
                                             const std::vector<SceneSetupTarget> &targets,
                                             ISceneTransport *transport,
                                             std::chrono::milliseconds timeout)
{
    SceneSetupResult result;
    if (targets.empty()) {
        result.error = "No configured receive cards to set up.";
        return result;
    }

    const ResolvedObsEndpoint endpoint = resolveObsEndpoint(config.obs, config.allowLan);
    if (!endpoint.ok) {
        result.error = endpoint.error;
        return result;
    }
    if (!endpoint.warning.empty()) {
        result.warnings.push_back(endpoint.warning);
    }

    const std::string sceneName =
        trimCopy(config.sceneName).empty() ? kDefaultSceneName : trimCopy(config.sceneName);

    std::unique_ptr<RtcWebSocketTransport> owned;
    if (!transport) {
        owned = std::make_unique<RtcWebSocketTransport>();
        transport = owned.get();
    }

    ObsSession session(transport, timeout);
    if (!session.connectAndIdentify(endpoint, &result.error)) {
        return result;
    }

    json versionResp;
    if (!session.request("GetVersion", json::object(), &versionResp, nullptr, &result.error)) {
        transport->close();
        return result;
    }
    const std::string wsVersion = versionResp.value("obsWebSocketVersion", "");
    int major = 0;
    int minor = 0;
    if (!parseMajorMinor(wsVersion, &major, &minor) || major < 5) {
        result.error = "OBS WebSocket 5.x or newer is required (detected: " +
                       (wsVersion.empty() ? "unknown" : wsVersion) + ").";
        transport->close();
        return result;
    }

    json kindsResp;
    if (!session.request("GetInputKindList", json::object(), &kindsResp, nullptr, &result.error)) {
        transport->close();
        return result;
    }
    bool hasSpout = false;
    if (kindsResp.contains("inputKinds") && kindsResp["inputKinds"].is_array()) {
        for (const auto &k : kindsResp["inputKinds"]) {
            if (k.is_string() && k.get<std::string>() == kSpoutInputKind) {
                hasSpout = true;
                break;
            }
        }
    }
    if (!hasSpout) {
        result.error = "Spout plugin (spout_capture) is not loaded in OBS.";
        transport->close();
        return result;
    }

    // Ensure dedicated scene exists without touching program/preview scene.
    json sceneListResp;
    if (!session.request("GetSceneList", json::object(), &sceneListResp, nullptr, &result.error)) {
        transport->close();
        return result;
    }
    bool sceneExists = false;
    if (sceneListResp.contains("scenes") && sceneListResp["scenes"].is_array()) {
        for (const auto &s : sceneListResp["scenes"]) {
            if (s.value("sceneName", "") == sceneName) {
                sceneExists = true;
                break;
            }
        }
    }
    if (!sceneExists) {
        if (!session.request("CreateScene", {{"sceneName", sceneName}}, nullptr, nullptr,
                             &result.error)) {
            transport->close();
            return result;
        }
    }

    // Canvas size for uniform fit on newly added scene items.
    int baseWidth = 0;
    int baseHeight = 0;
    json videoResp;
    if (session.request("GetVideoSettings", json::object(), &videoResp, nullptr, nullptr)) {
        baseWidth = videoResp.value("baseWidth", 0);
        baseHeight = videoResp.value("baseHeight", 0);
    }

    // Existing inputs across the collection (input names are collection-global).
    json inputListResp;
    if (!session.request("GetInputList", json::object(), &inputListResp, nullptr, &result.error)) {
        transport->close();
        return result;
    }
    std::unordered_map<std::string, std::string> existingInputs;
    if (inputListResp.contains("inputs") && inputListResp["inputs"].is_array()) {
        for (const auto &in : inputListResp["inputs"]) {
            const std::string name = in.value("inputName", "");
            const std::string kind = in.value("inputKind", "");
            if (!name.empty()) {
                existingInputs[name] = kind;
            }
        }
    }

    // Existing scene items in our dedicated scene.
    json itemListResp;
    if (!session.request("GetSceneItemList", {{"sceneName", sceneName}}, &itemListResp, nullptr,
                         &result.error)) {
        transport->close();
        return result;
    }
    std::unordered_map<std::string, int> existingItems;
    if (itemListResp.contains("sceneItems") && itemListResp["sceneItems"].is_array()) {
        for (const auto &it : itemListResp["sceneItems"]) {
            const std::string name = it.value("sourceName", "");
            const int id = it.value("sceneItemId", -1);
            if (!name.empty() && id >= 0) {
                existingItems[name] = id;
            }
        }
    }

    for (const auto &target : targets) {
        const std::string validationErr = validateSpoutSenderName(target.spoutSender);
        if (!validationErr.empty()) {
            result.warnings.push_back("Skipped '" + target.inputName + "': " + validationErr);
            continue;
        }
        // Pin the trimmed name that validation checked; surrounding whitespace never matches a
        // real Spout sender name and would otherwise be stored verbatim.
        const std::string sender = trimCopy(target.spoutSender);

        const std::string inputName =
            target.inputName.empty() ? buildSourceName(config.sourcePrefix, target.slot)
                                     : target.inputName;

        bool newlyAddedToScene = false;
        int sceneItemId = -1;

        const auto inputIt = existingInputs.find(inputName);
        if (inputIt != existingInputs.end()) {
            if (inputIt->second != kSpoutInputKind) {
                result.warnings.push_back("Skipped '" + inputName + "': already exists as '" +
                                          inputIt->second + "' (not a Spout source).");
                continue;
            }
            if (!session.request(
                    "SetInputSettings",
                    {{"inputName", inputName},
                     {"overlay", true},
                     {"inputSettings", {{"spoutsenders", sender}}}},
                    nullptr, nullptr, &result.error)) {
                transport->close();
                return result;
            }
            ++result.updated;

            const auto itemIt = existingItems.find(inputName);
            if (itemIt == existingItems.end()) {
                json addResp;
                if (!session.request("CreateSceneItem",
                                     {{"sceneName", sceneName},
                                      {"sourceName", inputName},
                                      {"sceneItemEnabled", true}},
                                     &addResp, nullptr, &result.error)) {
                    transport->close();
                    return result;
                }
                sceneItemId = addResp.value("sceneItemId", -1);
                existingItems[inputName] = sceneItemId;
                ++result.added;
                newlyAddedToScene = true;
            }
        } else {
            json createResp;
            if (!session.request(
                    "CreateInput",
                    {{"sceneName", sceneName},
                     {"inputName", inputName},
                     {"inputKind", kSpoutInputKind},
                     {"sceneItemEnabled", true},
                     {"inputSettings",
                      {{"spoutsenders", sender},
                       {"tickspeedlimit", 1000},
                       {"compositemode", 3}}}},
                    &createResp, nullptr, &result.error)) {
                transport->close();
                return result;
            }
            sceneItemId = createResp.value("sceneItemId", -1);
            existingInputs[inputName] = kSpoutInputKind;
            existingItems[inputName] = sceneItemId;
            ++result.created;
            newlyAddedToScene = true;
        }

        // Only fit & stack newly placed items so re-runs never move a streamer's layout.
        // alignment = 5 (OBS_ALIGN_LEFT | OBS_ALIGN_TOP): alignment 0 is CENTER, which would put
        // the bounding box's center at (0,0) and push 3/4 of the source off-canvas.
        if (newlyAddedToScene && sceneItemId >= 0 && baseWidth > 0 && baseHeight > 0) {
            std::string transformErr;
            if (!session.request(
                    "SetSceneItemTransform",
                    {{"sceneName", sceneName},
                     {"sceneItemId", sceneItemId},
                     {"sceneItemTransform",
                      {{"boundsType", "OBS_BOUNDS_SCALE_INNER"},
                       {"boundsAlignment", 0},
                       {"boundsWidth", baseWidth},
                       {"boundsHeight", baseHeight},
                       {"positionX", 0},
                       {"positionY", 0},
                       {"alignment", 5}}}},
                    nullptr, nullptr, &transformErr)) {
                std::string warning = "Created '";
                warning += inputName;
                warning += "' but could not fit to canvas: ";
                warning += transformErr;
                result.warnings.push_back(std::move(warning));
            }
        }

        // Verify the pin actually stuck.
        json verifyResp;
        if (session.request("GetInputSettings", {{"inputName", inputName}}, &verifyResp, nullptr,
                            nullptr)) {
            const std::string actual =
                verifyResp.value("inputSettings", json::object()).value("spoutsenders", "");
            if (actual != sender) {
                std::string warning = "Pin verification mismatch for '";
                warning += inputName;
                warning += "' (expected '";
                warning += sender;
                warning += "', got '";
                warning += actual;
                warning += "').";
                result.warnings.push_back(std::move(warning));
            }
        }
    }

    transport->close();
    result.ok = true;
    std::ostringstream summary;
    summary << "OBS scene '" << sceneName << "': " << result.created << " created, "
            << result.updated << " updated";
    if (result.added > 0) {
        summary << ", " << result.added << " added to scene";
    }
    summary << ".";
    result.summary = summary.str();
    return result;
}

SceneSetupResult runObsSceneSetup(const SceneSetupConfig &config,
                                  const std::vector<SceneSetupTarget> &targets,
                                  ISceneTransport *transport,
                                  std::chrono::milliseconds timeout)
{
    try {
        return runObsSceneSetupImpl(config, targets, transport, timeout);
    } catch (const std::exception &ex) {
        if (transport) {
            try {
                transport->close();
            } catch (...) {
                // Best-effort close; the caller still gets the error below.
                (void)0;
            }
        }
        SceneSetupResult result;
        result.error = "OBS WebSocket response could not be processed: " + std::string(ex.what());
        return result;
    }
}

static SceneSetupResult testStreamlabsConnectionImpl(
    const StreamlabsConnectionConfig &slConfig,
    ISceneTransport *transport,
    std::chrono::milliseconds timeout,
    bool allowLan)
{
    SceneSetupResult result;
    std::unique_ptr<RtcWebSocketTransport> owned;
    if (!transport) {
        owned = std::make_unique<RtcWebSocketTransport>();
        transport = owned.get();
    }

    StreamlabsSession session(transport, timeout);
    std::string hostWarning;
    if (!session.connectAndAuth(slConfig, allowLan, &result.error, &hostWarning)) {
        return result;
    }
    if (!hostWarning.empty()) {
        result.warnings.push_back(hostWarning);
    }

    // The live-tested builds answer getSceneNames; older builds expose only getScenes (the call
    // the setup path already uses), so fall back to that instead of failing the test.
    json namesResp;
    std::string methodError;
    if (!session.rpc("getSceneNames", "ScenesService", json::array(), &namesResp, &methodError)) {
        namesResp = json();
        if (!session.rpc("getScenes", "ScenesService", json::array(), &namesResp, &result.error)) {
            transport->close();
            return result;
        }
    }
    transport->close();

    const size_t count = namesResp.is_array() ? namesResp.size() : 0;
    result.ok = true;
    result.summary = "Connected to Streamlabs Desktop (" + std::to_string(count) + " scene" +
                     (count == 1 ? "" : "s") + ").";
    return result;
}

SceneSetupResult testStreamlabsConnection(const StreamlabsConnectionConfig &slConfig,
                                          ISceneTransport *transport,
                                          std::chrono::milliseconds timeout,
                                          bool allowLan)
{
    try {
        return testStreamlabsConnectionImpl(slConfig, transport, timeout, allowLan);
    } catch (const std::exception &ex) {
        if (transport) {
            try {
                transport->close();
            } catch (...) {
                // Best-effort close; the caller still gets the error below.
                (void)0;
            }
        }
        SceneSetupResult result;
        result.error =
            "Streamlabs response could not be processed: " + std::string(ex.what());
        return result;
    }
}

static SceneSetupResult runStreamlabsSceneSetupImpl(
    const SceneSetupConfig &config,
    const std::vector<SceneSetupTarget> &targets,
    ISceneTransport *transport,
    std::chrono::milliseconds timeout)
{
    SceneSetupResult result;
    if (targets.empty()) {
        result.error = "No configured receive cards to set up.";
        return result;
    }

    const std::string sceneName =
        trimCopy(config.sceneName).empty() ? kDefaultSceneName : trimCopy(config.sceneName);

    std::unique_ptr<RtcWebSocketTransport> owned;
    if (!transport) {
        owned = std::make_unique<RtcWebSocketTransport>();
        transport = owned.get();
    }

    StreamlabsSession session(transport, timeout);
    std::string hostWarning;
    if (!session.connectAndAuth(config.streamlabs, config.allowLan, &result.error, &hostWarning)) {
        return result;
    }
    if (!hostWarning.empty()) {
        result.warnings.push_back(hostWarning);
    }

    // Fetch getScenes at most once per session (Streamlabs rate-limits repeated getScenes calls).
    json scenesResp;
    if (!session.rpc("getScenes", "ScenesService", json::array(), &scenesResp, &result.error)) {
        transport->close();
        return result;
    }

    std::string sceneId;
    if (scenesResp.is_array()) {
        for (const auto &s : scenesResp) {
            if (s.is_object() && s.value("name", "") == sceneName) {
                sceneId = s.value("id", "");
                break;
            }
        }
    }
    if (sceneId.empty()) {
        json createSceneResp;
        if (!session.rpc("createScene", "ScenesService", json::array({sceneName}), &createSceneResp,
                         &result.error)) {
            transport->close();
            return result;
        }
        sceneId = createSceneResp.value("id", "");
        if (sceneId.empty()) {
            result.error = "Streamlabs created scene '" + sceneName + "' but returned no scene id.";
            transport->close();
            return result;
        }
    }

    const std::string sceneResource = "Scene[\"" + sceneId + "\"]";

    struct SlItemInfo {
        std::string sceneItemId;
        std::string sourceId;
    };
    std::unordered_map<std::string, SlItemInfo> sceneItems;
    json itemsResp;
    if (!session.rpc("getItems", sceneResource, json::array(), &itemsResp, &result.error)) {
        transport->close();
        return result;
    }
    if (itemsResp.is_array()) {
        for (const auto &it : itemsResp) {
            if (!it.is_object()) continue;
            const std::string name = it.value("name", "");
            if (!name.empty()) {
                sceneItems[name] = {it.value("sceneItemId", ""), it.value("sourceId", "")};
            }
        }
    }

    struct SlSourceInfo {
        std::string sourceId;
        std::string type;
    };
    std::unordered_map<std::string, SlSourceInfo> allSources;
    std::unordered_map<std::string, std::string> sourceTypeById;
    json sourcesResp;
    // Conflict and existing-source checks depend on this list; a failed read must abort instead
    // of planning against an empty source table (which would write settings to a non-Spout
    // source and miss sources that already capture this sender).
    if (!session.rpc("getSources", "SourcesService", json::array(), &sourcesResp, &result.error)) {
        transport->close();
        return result;
    }
    if (sourcesResp.is_array()) {
        for (const auto &src : sourcesResp) {
            if (!src.is_object()) continue;
            const std::string name = src.value("name", "");
            const std::string sourceId = src.value("sourceId", src.value("id", ""));
            const std::string type = src.value("type", "");
            if (!name.empty()) {
                allSources[name] = {sourceId, type};
            }
            if (!sourceId.empty()) {
                sourceTypeById[sourceId] = type;
            }
        }
    }

    for (const auto &target : targets) {
        const std::string validationErr = validateSpoutSenderName(target.spoutSender);
        if (!validationErr.empty()) {
            result.warnings.push_back("Skipped '" + target.inputName + "': " + validationErr);
            continue;
        }

        // Pin the trimmed name that validation checked; surrounding whitespace never matches a
        // real Spout sender name and would otherwise be stored verbatim.
        const std::string sender = trimCopy(target.spoutSender);

        const std::string inputName =
            target.inputName.empty() ? buildSourceName(config.sourcePrefix, target.slot)
                                     : target.inputName;

        bool newlyAddedToScene = false;
        std::string sceneItemId;
        std::string sourceId;
        std::string sceneItemResourceId;

        const auto itemIt = sceneItems.find(inputName);
        if (itemIt != sceneItems.end()) {
            sourceId = itemIt->second.sourceId;
            if (sourceId.empty()) {
                result.warnings.push_back("Skipped '" + inputName +
                                          "': scene item has no sourceId.");
                continue;
            }
            const auto typeIt = sourceTypeById.find(sourceId);
            if (typeIt != sourceTypeById.end() && !typeIt->second.empty() &&
                typeIt->second != kSpoutInputKind) {
                std::string warning = "Skipped '";
                warning += inputName;
                warning += "': already exists as '";
                warning += typeIt->second;
                warning += "' (not a Spout source).";
                result.warnings.push_back(std::move(warning));
                continue;
            }
            sceneItemId = itemIt->second.sceneItemId;
            const std::string sourceResource = "Source[\"" + sourceId + "\"]";
            if (!session.rpc("updateSettings", sourceResource,
                             json::array({json{{"spoutsenders", sender}}}), nullptr,
                             &result.error)) {
                transport->close();
                return result;
            }
            ++result.updated;
        } else if (const auto srcIt = allSources.find(inputName); srcIt != allSources.end()) {
            sourceId = srcIt->second.sourceId;
            if (sourceId.empty()) {
                result.warnings.push_back("Skipped '" + inputName +
                                          "': existing source has no sourceId.");
                continue;
            }
            const auto typeIt = sourceTypeById.find(sourceId);
            const std::string &sourceType =
                typeIt != sourceTypeById.end() ? typeIt->second : srcIt->second.type;
            if (!sourceType.empty() && sourceType != kSpoutInputKind) {
                std::string warning = "Skipped '";
                warning += inputName;
                warning += "': already exists as '";
                warning += sourceType;
                warning += "' (not a Spout source).";
                result.warnings.push_back(std::move(warning));
                continue;
            }
            const std::string sourceResource = "Source[\"" + sourceId + "\"]";
            if (!session.rpc("updateSettings", sourceResource,
                             json::array({json{{"spoutsenders", sender}}}), nullptr,
                             &result.error)) {
                transport->close();
                return result;
            }
            json addResp;
            if (!session.rpc("addSource", sceneResource, json::array({sourceId}), &addResp,
                             &result.error)) {
                transport->close();
                return result;
            }
            sceneItemId = addResp.value("sceneItemId", "");
            sceneItemResourceId = addResp.value("resourceId", "");
            sceneItems[inputName] = {sceneItemId, sourceId};
            ++result.updated;
            ++result.added;
            newlyAddedToScene = true;
        } else {
            json createResp;
            if (!session.rpc(
                    "createAndAddSource", sceneResource,
                    json::array({inputName, kSpoutInputKind,
                                 json{{"spoutsenders", sender},
                                      {"tickspeedlimit", 1000},
                                      {"compositemode", 3}}}),
                    &createResp, &result.error)) {
                transport->close();
                return result;
            }
            sceneItemId = createResp.value("sceneItemId", "");
            sourceId = createResp.value("sourceId", "");
            sceneItemResourceId = createResp.value("resourceId", "");
            sceneItems[inputName] = {sceneItemId, sourceId};
            allSources[inputName] = {sourceId, kSpoutInputKind};
            ++result.created;
            newlyAddedToScene = true;
        }

        if (newlyAddedToScene && !sceneItemId.empty() && !sourceId.empty()) {
            // Prefer the SceneItem resourceId returned by the app (the published format uses the
            // node ID in the middle slot, not the sceneItemId). Keep the constructed form as a
            // fallback for builds whose replies omit resourceId; that form is what the
            // live-tested builds accepted before this fallback was added.
            std::string itemResource = sceneItemResourceId;
            if (itemResource.empty()) {
                itemResource = "SceneItem[\"";
                itemResource += sceneId;
                itemResource += "\",\"";
                itemResource += sceneItemId;
                itemResource += "\",\"";
                itemResource += sourceId;
                itemResource += "\"]";
            }
            const std::string sourceResource = "Source[\"" + sourceId + "\"]";

            // Streamlabs' fitToScreen() divides canvas by source width/height. Calling it while a
            // newly created spout_capture source still reports 0x0 produces a broken/zero scale
            // that makes the source invisible even after frames arrive. Poll briefly for the first
            // frame; if still 0x0, leave scale at 1:1 instead of calling fitToScreen().
            int srcWidth = 0;
            int srcHeight = 0;
            for (int attempt = 0; attempt < 5; ++attempt) {
                json modelResp;
                if (session.rpc("getModel", sourceResource, json::array(), &modelResp, nullptr) &&
                    modelResp.is_object()) {
                    srcWidth = modelResp.value("width", 0);
                    srcHeight = modelResp.value("height", 0);
                    if (srcWidth > 0 && srcHeight > 0) {
                        break;
                    }
                }
                if (attempt < 4) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }

            if (srcWidth > 0 && srcHeight > 0) {
                std::string fitErr;
                if (!session.rpc("fitToScreen", itemResource, json::array(), nullptr, &fitErr)) {
                    std::string warning = "Created '";
                    warning += inputName;
                    warning += "' but fitToScreen failed: ";
                    warning += fitErr;
                    result.warnings.push_back(std::move(warning));
                }
                std::string posErr;
                if (!session.rpc("setTransform", itemResource,
                                 json::array({json{{"position", {{"x", 0}, {"y", 0}}}}}), nullptr,
                                 &posErr)) {
                    std::string warning = "Created '";
                    warning += inputName;
                    warning += "' but setTransform failed: ";
                    warning += posErr;
                    result.warnings.push_back(std::move(warning));
                }
            } else {
                std::string posErr;
                session.rpc("setTransform", itemResource,
                            json::array({json{{"position", {{"x", 0}, {"y", 0}}},
                                              {"scale", {{"x", 1}, {"y", 1}}}}}),
                            nullptr, &posErr);
                result.warnings.push_back(
                    "Created '" + inputName +
                    "' at 1:1 scale because no frames arrived yet; activate the card and re-run "
                    "setup (or press Fit to Screen in Streamlabs) to scale to canvas.");
            }
        }

        if (!sourceId.empty()) {
            json verifyResp;
            const std::string sourceResource = "Source[\"" + sourceId + "\"]";
            if (session.rpc("getSettings", sourceResource, json::array(), &verifyResp, nullptr) &&
                verifyResp.is_object()) {
                const std::string actual = verifyResp.value("spoutsenders", "");
                if (actual != sender) {
                    std::string warning = "Pin verification mismatch for '";
                    warning += inputName;
                    warning += "' (expected '";
                    warning += sender;
                    warning += "', got '";
                    warning += actual;
                    warning += "').";
                    result.warnings.push_back(std::move(warning));
                }
            }
        }
    }

    transport->close();
    result.ok = true;
    std::ostringstream summary;
    summary << "Streamlabs scene '" << sceneName << "': " << result.created << " created, "
            << result.updated << " updated";
    if (result.added > 0) {
        summary << ", " << result.added << " added to scene";
    }
    summary << ".";
    result.summary = summary.str();
    return result;
}

SceneSetupResult runStreamlabsSceneSetup(const SceneSetupConfig &config,
                                         const std::vector<SceneSetupTarget> &targets,
                                         ISceneTransport *transport,
                                         std::chrono::milliseconds timeout)
{
    try {
        return runStreamlabsSceneSetupImpl(config, targets, transport, timeout);
    } catch (const std::exception &ex) {
        if (transport) {
            try {
                transport->close();
            } catch (...) {
                // Best-effort close; the caller still gets the error below.
                (void)0;
            }
        }
        SceneSetupResult result;
        result.error =
            "Streamlabs response could not be processed: " + std::string(ex.what());
        return result;
    }
}

SceneSetupResult testSceneConnection(const SceneSetupConfig &config,
                                     std::chrono::milliseconds timeout)
{
    switch (config.backend) {
        case SceneSetupBackend::Obs:
            return testObsConnection(config.obs, nullptr, timeout, config.allowLan);
        case SceneSetupBackend::Streamlabs:
            return testStreamlabsConnection(config.streamlabs, nullptr, timeout, config.allowLan);
        case SceneSetupBackend::None:
            break;
    }
    SceneSetupResult res;
    res.error = "No scene setup backend is enabled in Settings.";
    return res;
}

SceneSetupResult runSceneSetup(const SceneSetupConfig &config,
                               const std::vector<SceneSetupTarget> &targets,
                               std::chrono::milliseconds timeout)
{
    switch (config.backend) {
        case SceneSetupBackend::Obs:
            return runObsSceneSetup(config, targets, nullptr, timeout);
        case SceneSetupBackend::Streamlabs:
            return runStreamlabsSceneSetup(config, targets, nullptr, timeout);
        case SceneSetupBackend::None:
            break;
    }
    SceneSetupResult res;
    res.error = "No scene setup backend is enabled in Settings.";
    return res;
}

}  // namespace versus::receiver
