#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <vector>

namespace versus::receiver {

enum class SceneSetupBackend {
    None,
    Obs,
    Streamlabs,
};

struct ObsConnectionConfig {
    bool autoReadConfig = true;
    std::string host = "127.0.0.1";
    int port = 4455;
    std::string password;
};

struct StreamlabsConnectionConfig {
    std::string host = "127.0.0.1";
    int port = 59650;
    std::string token;
};

struct SceneSetupConfig {
    SceneSetupBackend backend = SceneSetupBackend::None;
    std::string sceneName = "Spout Put Receiver";
    std::string sourcePrefix = "Spout Put Receiver";
    bool skipConfirm = false;
    // Loopback-only by default: OBS and Streamlabs hosts must resolve to 127.0.0.0/8, ::1 or
    // localhost unless this opt-in is set. A non-loopback Streamlabs host receives the API token
    // in clear text over ws://, so the UI warns when the opt-in is used.
    bool allowLan = false;
    ObsConnectionConfig obs;
    StreamlabsConnectionConfig streamlabs;
};

struct SceneSetupTarget {
    int slot = 1;  // 1-based receive card index
    std::string inputName;
    std::string spoutSender;
};

struct SceneSetupResult {
    bool ok = false;
    int created = 0;
    int updated = 0;
    int added = 0;
    std::vector<std::string> warnings;
    std::string error;
    std::string summary;
};

struct ObsDiskConfig {
    bool found = false;
    bool serverEnabled = false;
    bool authRequired = false;
    int port = 4455;
    std::string password;
    std::string error;
};

// Minimal WebSocket text transport seam so protocol tests can drive OBS/Streamlabs flows
// deterministically without opening real sockets.
class ISceneTransport {
  public:
    virtual ~ISceneTransport() = default;
    virtual bool connect(const std::string &url,
                         std::chrono::milliseconds timeout,
                         std::string *errorOut) = 0;
    virtual bool sendText(const std::string &message, std::string *errorOut) = 0;
    virtual bool receiveText(std::chrono::milliseconds timeout,
                             std::string *messageOut,
                             std::string *errorOut) = 0;
    virtual void close() = 0;
};

[[nodiscard]] std::string buildSourceName(const std::string &prefix, int slot1Based);
[[nodiscard]] std::string validateSpoutSenderName(const std::string &name);
[[nodiscard]] std::string computeObsAuthString(const std::string &password,
                                               const std::string &salt,
                                               const std::string &challenge);
[[nodiscard]] ObsDiskConfig parseObsWebSocketConfigJson(const std::string &jsonText);
[[nodiscard]] ObsDiskConfig readObsWebSocketConfigFromDisk();

[[nodiscard]] std::string encodeSockJsFrame(const std::string &jsonPayload);
// Decodes a raw SockJS frame. Returns false on close/error frame (with reason in closeReasonOut).
// Appends any JSON payload strings from `a[...]` frames into messagesOut.
[[nodiscard]] bool decodeSockJsFrame(const std::string &frame,
                                     std::vector<std::string> *messagesOut,
                                     bool *isOpenOut,
                                     std::string *closeReasonOut);

[[nodiscard]] SceneSetupResult testObsConnection(
    const ObsConnectionConfig &obsConfig,
    ISceneTransport *transport = nullptr,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(8000),
    bool allowLan = false);

[[nodiscard]] SceneSetupResult runObsSceneSetup(
    const SceneSetupConfig &config,
    const std::vector<SceneSetupTarget> &targets,
    ISceneTransport *transport = nullptr,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(8000));

[[nodiscard]] SceneSetupResult testStreamlabsConnection(
    const StreamlabsConnectionConfig &slConfig,
    ISceneTransport *transport = nullptr,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(8000),
    bool allowLan = false);

[[nodiscard]] SceneSetupResult runStreamlabsSceneSetup(
    const SceneSetupConfig &config,
    const std::vector<SceneSetupTarget> &targets,
    ISceneTransport *transport = nullptr,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(8000));

[[nodiscard]] SceneSetupResult testSceneConnection(
    const SceneSetupConfig &config,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(8000));

[[nodiscard]] SceneSetupResult runSceneSetup(
    const SceneSetupConfig &config,
    const std::vector<SceneSetupTarget> &targets,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(8000));

}  // namespace versus::receiver
