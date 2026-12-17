#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace spdlog {
class logger;
}

// Per-card receiver logging.
//
// The parent already writes %LOCALAPPDATA%\SpoutPut\logs\spout-put-debug.log with a 4x512 MB
// rotating sink. A worker gets its own, smaller file in the receiver subfolder: one file per active
// card, so a support bundle can name the card a line came from and two runs of the same card never
// share a file. Same spdlog sink type, same default pattern, flushed on warning and above so a
// crash keeps the last lines.
//
// Qt-free on purpose: the worker process is Qt-free, and the supervisor only needs filesystem paths
// and a logger factory.
namespace versus::receiver {

// The twelve event codes a receiver line can carry. Keeping them in one place is what makes a log
// greppable across the parent, the workers and a tester's support bundle.
namespace event {
inline constexpr const char *kStart = "receiver.start";
inline constexpr const char *kSignallingJoin = "receiver.signalling.join";
inline constexpr const char *kOffer = "receiver.offer";
inline constexpr const char *kTrack = "receiver.track";
inline constexpr const char *kDecodeInit = "receiver.decode.init";
inline constexpr const char *kFirstFrame = "receiver.first_frame";
inline constexpr const char *kKeyframeRequest = "receiver.keyframe_request";
inline constexpr const char *kReconnect = "receiver.reconnect";
inline constexpr const char *kBuffer = "receiver.buffer";
inline constexpr const char *kAudio = "receiver.audio";
inline constexpr const char *kStop = "receiver.stop";
inline constexpr const char *kCrash = "receiver.crash";
}  // namespace event

inline constexpr std::size_t kReceiverLogMaxBytes = std::size_t{16} * 1024 * 1024;
inline constexpr int kReceiverLogFileCount = 4;

// %LOCALAPPDATA%\SpoutPut\logs, the folder the parent log already lives in.
std::string logDirectory();
// The worker subfolder: %LOCALAPPDATA%\SpoutPut\logs\receiver.
std::string receiverLogDirectory();
// receiverLogDirectory()/card-<card>-<runId>.log. An empty runId becomes "default", so a caller
// that has no uuid still gets the documented shape.
std::string receiverLogPath(int card, std::string_view runId);

struct ReceiverLogEvent {
    int card = -1;
    std::string code;            // one of event::
    std::string url;             // redacted by formatReceiverLogLine before it is written
    std::string sender;
    std::string codec;
    std::string decoderBackend;
    std::string resolution;
    std::string errorCode;
    int fps = 0;
    int bufferMs = 0;
    std::uint64_t pid = 0;
    std::string note;
};

// "card=2 code=receiver.start pid=4242 url=https://vdo.ninja/?view=abc&password=*** sender=...".
// Only fields that carry a value appear, so lines stay short and greppable; the URL is always
// redacted here, never by the caller, so no call site can leak a password.
std::string formatReceiverLogLine(const ReceiverLogEvent &event);

// Removes secrets from a connection string: password-family query values become ***, and userinfo
// in a turn/stun/turns URI is dropped entirely. The host and the non-secret parameters survive so
// the line still says which server and stream were involved.
std::string redactUrl(std::string_view url);

// A rotating logger for one worker log (4 x 16 MiB), flushed on warning and above.
// Never returns null: when the file cannot be opened the logger simply has no sinks and discards its
// lines, and the error out-parameter (when given) says why. A null logger would crash the first caller
// inside spdlog, which is exactly what t196 saw.
std::shared_ptr<spdlog::logger> makeReceiverLogger(const std::string &path, std::string_view name,
                                                   std::string *error = nullptr);

}  // namespace versus::receiver