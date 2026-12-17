#pragma once

#include <QByteArray>
#include <QMetaType>
#include <QObject>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <memory>
#include <optional>

#include <nlohmann/json.hpp>

#include "versus/sender/sender_worker_protocol.h"

class QProcess;

namespace versus::sender {

enum class SenderSlotState {
    Stopped,
    Starting,
    Live,
    Restarting,
    Failed,
};

// Owns one child worker process per active sender slot and translates its
// JSON-lines stdout/stderr into Qt signals and diagnostics snapshots.
class SenderSupervisor : public QObject {
    Q_OBJECT

  public:
    explicit SenderSupervisor(const QString &workerExecutablePath = {},
                              const QStringList &workerArguments = {},
                              QObject *parent = nullptr);
    ~SenderSupervisor() override;

    void ensureSlot(int slot);
    bool start(int slot, const SenderStartConfig &config);
    void stop(int slot);
    void stopAll();

    void setLiveBitrate(int slot, int kbps);
    void setMutes(int slot, bool primaryMuted, bool micMuted);
    void setSendPacing(int slot, bool enabled, int maxQueueMs);
    void setShoulderClamp(int slot, bool enabled);
    void requestDiagnostics(int slot);
    void refreshPeerTransportsAll();

    [[nodiscard]] SenderSlotState state(int slot) const;
    [[nodiscard]] QString stateDetail(int slot) const;
    [[nodiscard]] bool workerRunning(int slot) const;
    [[nodiscard]] std::uint64_t workerPid(int slot) const;
    [[nodiscard]] int restartCount(int slot) const;
    [[nodiscard]] int totalRestartCount(int slot) const;
    [[nodiscard]] QString slotLogPath(int slot) const;
    [[nodiscard]] std::optional<SenderWorkerStats> lastStats(int slot) const;
    [[nodiscard]] std::optional<SenderLiveStateInfo> lastLiveInfo(int slot) const;
    [[nodiscard]] QByteArray lastDiagnosticsJson(int slot) const;
    [[nodiscard]] nlohmann::json senderDiagnostics() const;

    [[nodiscard]] bool jobObjectValid() const;
    [[nodiscard]] bool processInJob(int slot) const;
    void setJobObjectEnabled(bool enabled);
    void setLogDirectory(const QString &directory);
    void setStdoutDeferredForTesting(int slot, bool deferred);

  signals:
    void slotStateChanged(int slot, versus::sender::SenderSlotState state, QString detail);
    void slotStatsUpdated(int slot, versus::sender::SenderWorkerStats stats);
    void slotRuntimeEvent(int slot, QString message, bool fatal);
    void slotDiagnosticsReady(int slot, QByteArray json);
    void workerStderr(int slot, QString line);

  private:
    struct Slot;
    struct Private;

    Slot *slotPtr(int slot);
    const Slot *slotPtr(int slot) const;
    void startProcess(int slot, bool isRestart);
    void handleStdout(int slot, bool drainingAfterExit = false);
    void handleStderr(int slot);
    void handleFinished(int slot, int exitCode);
    void transition(int slot, SenderSlotState next, const QString &detail);
    void failSlot(int slot, const QString &detail);
    void writeCommand(int slot, const SenderCommand &command);
    void assignToJob(int slot, ::QProcess *process);

    std::unique_ptr<Private> d_;
};

}  // namespace versus::sender

Q_DECLARE_METATYPE(versus::sender::SenderSlotState)
Q_DECLARE_METATYPE(versus::sender::SenderWorkerStats)
