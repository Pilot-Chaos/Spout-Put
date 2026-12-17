#pragma once

#include <QObject>
#include <QMetaType>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <functional>
#include <optional>
#include <memory>
#include <vector>

#include <nlohmann/json.hpp>

#include "versus/receiver/worker_protocol.h"

class QProcess;

namespace versus::receiver {

enum class ReceiveCardState {
    Stopped,
    Starting,
    Live,
    Reconnecting,
    Failed,
};

// Worker event state -> card state. The worker's vocabulary is fixed by the protocol, the card's is
// what the UI renders, and this is the whole mapping:
//
//   worker "starting"     -> Starting     (including a restart: the card re-enters Starting)
//   worker "live"         -> Live
//   worker "reconnecting" -> Reconnecting (video stalled; worker is retrying the viewer session)
//   worker "stopped"      -> Stopped      only while the supervisor is stopping the card; otherwise
//                                         an unsolicited "stopped" is logged and does not move the card
//   worker "failed"       -> Failed       terminal, through failCard()
//   anything else         -> no state change, logged at warning level with the raw value, so a worker
//                                         that reports a state the parent does not know is visible in
//                                         the log instead of silently dropped

struct ReceiveCardConfig {
    std::string streamId;
    std::string room;
    std::string password;
    // A parsed link may say its password is disabled; that has to reach the worker, which cannot
    // infer it from an empty password string.
    bool passwordDisabled = false;
    std::string salt = "vdo.ninja";
    std::string senderName;
    // The handshake host, so a loopback or self-hosted server can use ws:// instead of wss://.
    std::string wss;
    // Where the worker writes its own rotating log. Empty means the documented default under
    // %LOCALAPPDATA%\SpoutPut\logs\receiver; the parent never opens this file itself.
    std::string logPath;
    // The url as it may be logged: password-family parameters and userinfo already masked by
    // redactUrl(). The supervisor masks streamId itself when this is empty, but the card already
    // knows the link it was built from, so it passes the redacted form and one place owns the text.
    std::string redactedUrl;
    std::string audioDeviceId;
    int volume = 100;
    bool mute = false;
    int bufferMs = 0;
    // The unpack shader controls, carried to the worker on Start and again on a live change. Defaults
    // are the conforming packed-sbs-v1 values, so a card that never touched the controls behaves
    // exactly as it did before they existed.
    double splitFraction = 0.5;
    bool limitedRange = true;
    double alphaGain = 1.0;
    double alphaLift = 0.0;
    // The card's explicit layout declaration: the publisher packs SBS (2W x H) but never sends the
    // packed-sbs-v1 announcement (the shipped 0.2.82). Off by default; the worker never guesses a
    // layout from geometry.
    bool senderPacksSbs = false;
    // Optional hardware-decode allowlist (from Compatibility Check). Empty probes live in worker.
    std::vector<std::string> allowedVideoCodecs;
};

// Owns one child process per active card and translates its JSON-lines events into card state.
//
// Isolation: the worker runs in a kill-on-close job object, so a crash in the receiver cannot take
// down the sending pipeline, and closing the parent cannot orphan a worker. A worker that dies
// unexpectedly is restarted once; a second unexpected exit within the window latches Failed so a
// crash loop does not spin.
//
// Clear frame, one owner per path. On a user stop the worker is responsible for publishing the
// final clear frame before it exits, so the parent hook does NOT run: two clear frames would let a
// stale one land after the sender was released. On a failure the worker could not clear (error
// event, reported failure, crash loop, failed start) the parent hook runs exactly once, which is
// what failCard() exists to guarantee.
class ReceiverSupervisor : public QObject {
    Q_OBJECT

  public:
    // workerExecutablePath is the Qt-free worker binary; workerArguments exist for tests that need
    // the same binary in a different mode.
    explicit ReceiverSupervisor(const QString &workerExecutablePath,
                                const QStringList &workerArguments = {},
                                QObject *parent = nullptr);
    ~ReceiverSupervisor() override;

    int addCard(const ReceiveCardConfig &config);
    // Updates an existing card's connection and media config in place (clamping numeric fields) so
    // editing a card's link does not abandon ghost slots in receiveDiagnostics().
    bool updateCardConfig(int card, const ReceiveCardConfig &config);
    void activate(int card);
    void deactivate(int card);

    ReceiveCardState state(int card) const;
    QString stateDetail(int card) const;
    int restartCount(int card) const;

    // The job object that every worker is assigned to. Valid means both the object exists and the
    // KILL_ON_JOB_CLOSE limit was accepted.
    bool jobObjectValid() const;

    // Called on a failure the worker could not clear (see the class comment). Never on a user stop.
    void setClearFrameHook(std::function<void(int)> hook);

    // Test seam for a machine where CreateJobObject or its kill-on-close limit fails: with the job
    // object disabled the destructor must kill each worker itself instead of relying on the handle.
    void setJobObjectEnabled(bool enabled);

    // Test seam for a branch Windows cannot produce on demand: TerminateProcess is effectively
    // immediate, so "the old worker survived the kill" has to be simulated to exercise the reap
    // timeout. With it set, the reap reports the process as still running.
    void setReapSimulationForTesting(bool processSurvivesKill);

    // Test seam for the finished-before-readyRead ordering. Windows can deliver QProcess::finished
    // before readyReadStandardOutput; with deferral on, the readyRead-driven read of stdout is skipped
    // so the line a dying worker already wrote is still pending when handleFinished() runs. The drain in
    // handleFinished is what must pick it up, and it is deliberately not deferred.
    void setStdoutDeferredForTesting(int card, bool deferred);

    // Test seam for the destructor's per-card teardown. With the job object valid, a card whose
    // AssignProcessToJobObject failed is not covered by the handle's kill-on-close, so the destructor
    // must kill that QProcess itself. Real assignment failures need a denied handle, which a test
    // session cannot arrange on demand.
    void skipJobAssignmentForTesting(bool skip);

    // Where this supervisor writes its per-card logs. Unset means the documented default,
    // %LOCALAPPDATA%\SpoutPut\logs\receiver; tests point it at a temporary directory.
    void setLogDirectory(const QString &directory);
    // receiverLogPath() for one card, or empty when the card does not exist.
    [[nodiscard]] QString cardLogPath(int card) const;
    // The receive[] array the diagnostics document carries: one entry per card, every field present.
    [[nodiscard]] nlohmann::json receiveDiagnostics() const;

    // Later changes to a running card. The initial values are sent with Start, so a card that has
    // not been activated yet only stores them in its config.
    void applyAudio(int card, const std::string &deviceId, int volume, bool mute);
    void applyBuffer(int card, int bufferMs);
    // The card's SBS-packed declaration. A running session keeps the layout openVideoPath() fixed
    // from it; the stored config carries the new value so a supervisor restart rebuilds Start with it.
    void applySenderPacksSbs(int card, bool senderPacksSbs);
    // A live unpack-control change: the same four values Start carries, applied to a running worker
    // through a set_unpack command. Out-of-range values are clamped here, at the producer, so the
    // decoder never sees a message it would refuse.
    void applyUnpack(int card, double splitFraction, bool limitedRange, double alphaGain,
                     double alphaLift);
    // What the card was last configured with, so a diagnostics view or a test can read the values
    // the Supervisor would send without reaching into the private card list.
    [[nodiscard]] ReceiveCardConfig cardConfig(int card) const;

    // Observable facts the UI and the tests read back.
    bool workerRunning(int card) const;
    // The worker pid while one is running, 0 once it is gone (never a recycled pid).
    [[nodiscard]] std::uint64_t workerPid(int card) const;
    // Restarts in total, not just inside the crash-loop window: what a diagnostics bundle reports.
    [[nodiscard]] int totalRestartCount(int card) const;
    // The last stats event, kept so a UI that attaches after the card went Live still has numbers.
    [[nodiscard]] std::optional<WorkerStats> lastStats(int card) const;
    // True while the worker of this card is inside the supervisor's job object.
    bool processInJob(int card) const;
    qint64 consumedStderrBytes(int card) const;
    qint64 droppedStdoutBytes(int card) const;
    // stderr bytes discarded because a delimiter-free run passed the pipe buffer cap.
    qint64 droppedStderrBytes(int card) const;
    // stderr bytes held for a line that has not been terminated yet. A partial tail must survive an
    // overlong line before it, so this is how a test tells "retained" from "wiped".
    qint64 pendingStderrBytes(int card) const;

  signals:
    void cardStateChanged(int card, versus::receiver::ReceiveCardState state, QString detail);
    void cardStats(int card, versus::receiver::WorkerStats stats);
    // Every non-empty line the worker wrote to stderr. The parent forwards these into its own log;
    // the supervisor already logs them at warning level so they are never lost.
    void workerStderr(int card, QString line);

  private:
    struct Card;
    struct Private;

    void startProcess(int card);
    void handleStdout(int card, bool drainingAfterExit = false);
    void handleStderr(int card);
    void handleFinished(int card, int exitCode);
    void transition(int card, ReceiveCardState next, const QString &detail);
    // Every terminal failure goes through here: kill a still-running worker, transition Failed,
    // and call the clear-frame hook exactly once.
    void failCard(int card, const QString &detail);
    void writeCommand(int card, const WorkerCommand &command);
    void assignToJob(int card, QProcess *process);

    std::unique_ptr<Private> d_;
};

}  // namespace versus::receiver

Q_DECLARE_METATYPE(versus::receiver::ReceiveCardState)
Q_DECLARE_METATYPE(versus::receiver::WorkerStats)
