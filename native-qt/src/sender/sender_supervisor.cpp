#include "versus/sender/sender_supervisor.h"

#include "versus/receiver/receiver_log.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QProcess>
#include <QTimer>
#include <QUuid>

#include <algorithm>
#include <chrono>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace versus::sender {

namespace {

constexpr qint64 kRestartWindowMs = 60000;
constexpr int kStopGraceMs = 5000;
constexpr int kReapBoundMs = 5000;
constexpr int kMaxStdoutBufferBytes = 256 * 1024;
constexpr int kMaxStderrBufferBytes = 64 * 1024;
constexpr int kStderrLogLinesPerRead = 20;

qint64 monotonicMs()
{
    return static_cast<qint64>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

std::string sanitizeId(std::string_view raw)
{
    std::string out;
    out.reserve(raw.size());
    for (const char ch : raw) {
        const bool safe = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                          (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.';
        out.push_back(safe ? ch : '_');
    }
    if (out.empty() || out == "." || out == "..") {
        return "default";
    }
    return out;
}

std::string defaultSlotLogPath(int slot, const std::string &runId, const QString &overrideDir)
{
    const std::string fileName =
        "sender-" + std::to_string(slot) + "-" + sanitizeId(runId) + ".log";
    if (!overrideDir.isEmpty()) {
        return QDir(overrideDir).filePath(QString::fromStdString(fileName)).toStdString();
    }
    const QString baseDir =
        QDir(QString::fromStdString(versus::receiver::logDirectory())).filePath(QStringLiteral("sender"));
    return QDir(baseDir).filePath(QString::fromStdString(fileName)).toStdString();
}

const char *slotStateName(SenderSlotState state)
{
    switch (state) {
        case SenderSlotState::Stopped: return "stopped";
        case SenderSlotState::Starting: return "starting";
        case SenderSlotState::Live: return "live";
        case SenderSlotState::Restarting: return "reconnecting";
        case SenderSlotState::Failed: return "failed";
    }
    return "stopped";
}

}  // namespace

struct SenderSupervisor::Slot {
    int index = 0;
    SenderStartConfig config;
    SenderSlotState state = SenderSlotState::Stopped;
    QString detail;
    int restartCount = 0;
    int totalRestarts = 0;
    qint64 firstUnexpectedExitMs = 0;
    bool stopping = false;
    bool signalsConnected = false;
    bool failureReported = false;
    bool inJob = false;
    int attempt = 0;
    int stopAttempt = -1;
    QTimer *stopGrace = nullptr;
    QProcess *process = nullptr;
    QByteArray stdoutBuffer;
    QByteArray stderrBuffer;
    bool stdoutDeferred = false;
    bool overlongStdoutLine = false;
    bool overlongStderrLine = false;
    QString logPath;
    std::string runId;
    std::uint64_t workerPid = 0;
    std::optional<SenderWorkerStats> lastStats;
    std::optional<SenderLiveStateInfo> lastLiveInfo;
    QByteArray lastDiagnosticsJson;

    QProcess *ensureProcess(SenderSupervisor *owner)
    {
        if (process == nullptr) {
            process = new QProcess(owner);
        }
        return process;
    }
};

struct SenderSupervisor::Private {
    QString workerExecutablePath;
    QStringList workerArguments;
    bool useDefaultExecutable = false;
    std::vector<std::unique_ptr<Slot>> entries;
    void *jobObject = nullptr;
    bool jobObjectValid = false;
    bool jobObjectEnabled = true;
    QString logDirectory;
};

SenderSupervisor::SenderSupervisor(const QString &workerExecutablePath,
                                   const QStringList &workerArguments,
                                   QObject *parent)
    : QObject(parent), d_(std::make_unique<Private>())
{
    if (workerExecutablePath.isEmpty()) {
        d_->useDefaultExecutable = true;
        d_->workerArguments = workerArguments.isEmpty()
                                  ? QStringList{QStringLiteral("--sender-worker")}
                                  : workerArguments;
    } else {
        d_->workerExecutablePath = workerExecutablePath;
        d_->workerArguments = workerArguments;
    }

    qRegisterMetaType<versus::sender::SenderSlotState>("versus::sender::SenderSlotState");
    qRegisterMetaType<versus::sender::SenderWorkerStats>("versus::sender::SenderWorkerStats");

#ifdef _WIN32
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) != FALSE) {
            d_->jobObject = job;
            d_->jobObjectValid = true;
        } else {
            qWarning("[SenderSupervisor] SetInformationJobObject(kill-on-close) failed: error %lu",
                     static_cast<unsigned long>(GetLastError()));
            CloseHandle(job);
        }
    } else {
        qWarning("[SenderSupervisor] CreateJobObjectW failed: error %lu",
                 static_cast<unsigned long>(GetLastError()));
    }
#endif
}

SenderSupervisor::~SenderSupervisor()
{
    QObject::disconnect(this, nullptr, nullptr, nullptr);

    std::vector<Slot *> alreadyStopping;
    alreadyStopping.reserve(d_->entries.size());
    for (auto &slot : d_->entries) {
        if (!slot) continue;
        if (slot->process != nullptr) {
            slot->process->disconnect(this);
        }
        if (slot->stopping) {
            alreadyStopping.push_back(slot.get());
        } else if (slot->process != nullptr && slot->process->state() != QProcess::NotRunning) {
            SenderCommand stopCmd;
            stopCmd.kind = SenderCommandKind::Stop;
            const std::string line = encodeSenderCommand(stopCmd) + "\n";
            slot->process->write(line.c_str(), static_cast<qint64>(line.size()));
            slot->process->waitForBytesWritten(100);
            alreadyStopping.push_back(slot.get());
        }
        if (slot->stopGrace != nullptr) {
            slot->stopGrace->stop();
        }
        slot->stopping = true;
        slot->stopAttempt = slot->attempt;
    }

    QElapsedTimer stopDeadline;
    stopDeadline.start();
    for (Slot *slot : alreadyStopping) {
        if (slot->process == nullptr || slot->process->state() == QProcess::NotRunning) {
            continue;
        }
        const qint64 remaining = static_cast<qint64>(kStopGraceMs) - stopDeadline.elapsed();
        if (remaining <= 0) {
            break;
        }
        slot->process->waitForFinished(static_cast<int>(remaining));
    }

    const bool hadJobObject = d_->jobObjectValid;
#ifdef _WIN32
    if (d_->jobObject != nullptr) {
        CloseHandle(static_cast<HANDLE>(d_->jobObject));
        d_->jobObject = nullptr;
        d_->jobObjectValid = false;
    }
#endif
    for (auto &slot : d_->entries) {
        if (!slot || slot->process == nullptr || slot->process->state() == QProcess::NotRunning) {
            continue;
        }
        if (!hadJobObject || !slot->inJob) {
            slot->process->kill();
        }
        slot->process->waitForFinished(2000);
    }
}

SenderSupervisor::Slot *SenderSupervisor::slotPtr(int slot)
{
    if (slot < 0 || slot >= static_cast<int>(d_->entries.size())) {
        return nullptr;
    }
    return d_->entries[static_cast<std::size_t>(slot)].get();
}

const SenderSupervisor::Slot *SenderSupervisor::slotPtr(int slot) const
{
    if (slot < 0 || slot >= static_cast<int>(d_->entries.size())) {
        return nullptr;
    }
    return d_->entries[static_cast<std::size_t>(slot)].get();
}

void SenderSupervisor::ensureSlot(int slot)
{
    if (slot < 0) {
        return;
    }
    while (static_cast<int>(d_->entries.size()) <= slot) {
        const int idx = static_cast<int>(d_->entries.size());
        auto entry = std::make_unique<Slot>();
        entry->index = idx;
        entry->runId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        entry->logPath = QString::fromStdString(defaultSlotLogPath(idx, entry->runId, d_->logDirectory));
        entry->stopGrace = new QTimer(this);
        entry->stopGrace->setSingleShot(true);
        entry->stopGrace->setInterval(kStopGraceMs);
        connect(entry->stopGrace, &QTimer::timeout, this, [this, idx]() {
            Slot *target = slotPtr(idx);
            if (!target || !target->stopping || target->stopAttempt != target->attempt) {
                return;
            }
            if (target->process != nullptr && target->process->state() != QProcess::NotRunning) {
                qWarning("[SenderSupervisor] slot %d stop grace elapsed; killing worker", idx);
                target->process->kill();
            }
        });
        d_->entries.push_back(std::move(entry));
    }
}

bool SenderSupervisor::start(int slot, const SenderStartConfig &config)
{
    if (slot < 0) {
        return false;
    }
    ensureSlot(slot);
    Slot *target = slotPtr(slot);
    if (!target) {
        return false;
    }
    if (!target->stopping &&
        (target->state == SenderSlotState::Starting ||
         target->state == SenderSlotState::Live ||
         target->state == SenderSlotState::Restarting)) {
        return false;
    }

    target->config = config;
    target->config.slot = slot;
    if (!config.logPath.empty()) {
        target->logPath = QString::fromStdString(config.logPath);
    } else if (target->logPath.isEmpty()) {
        target->logPath = QString::fromStdString(
            defaultSlotLogPath(slot, target->runId, d_->logDirectory));
    }
    target->config.logPath = target->logPath.toStdString();

    target->restartCount = 0;
    target->firstUnexpectedExitMs = 0;
    target->stopping = false;
    target->lastStats.reset();
    target->lastLiveInfo.reset();
    target->lastDiagnosticsJson.clear();
    startProcess(slot, /*isRestart=*/false);
    return target->state != SenderSlotState::Failed;
}

void SenderSupervisor::stop(int slot)
{
    Slot *target = slotPtr(slot);
    if (!target) {
        return;
    }
    if (target->stopping ||
        (target->state == SenderSlotState::Stopped && !workerRunning(slot))) {
        return;
    }
    if (target->state == SenderSlotState::Failed && !workerRunning(slot)) {
        return;
    }

    target->stopping = true;
    target->stopAttempt = target->attempt;

    if (workerRunning(slot)) {
        SenderCommand cmd;
        cmd.kind = SenderCommandKind::Stop;
        writeCommand(slot, cmd);
        if (target->stopGrace != nullptr) {
            target->stopGrace->start();
        }
    } else {
        target->stopping = false;
        target->workerPid = 0;
        transition(slot, SenderSlotState::Stopped, QString());
    }
}

void SenderSupervisor::stopAll()
{
    for (std::size_t i = 0; i < d_->entries.size(); ++i) {
        stop(static_cast<int>(i));
    }
}

void SenderSupervisor::setLiveBitrate(int slot, int kbps)
{
    Slot *target = slotPtr(slot);
    if (target == nullptr || kbps <= 0 || !workerRunning(slot)) {
        return;
    }
    // Keep the slot config in step with the live encoder so the supervisor's one crash restart
    // re-applies the operator's bitrate. Same clamp and derived min/ceiling as the app's
    // applyRuntimeVideoControl().
    const int clamped = std::clamp(kbps, 250, 100000);
    target->config.encoderConfig.bitrate = clamped;
    target->config.encoderConfig.minBitrate = std::max(250, clamped / 2);
    target->config.encoderConfig.maxBitrate = clamped;
    SenderCommand cmd;
    cmd.kind = SenderCommandKind::SetLiveBitrate;
    cmd.liveBitrateKbps = kbps;
    writeCommand(slot, cmd);
}

void SenderSupervisor::setMutes(int slot, bool primaryMuted, bool micMuted)
{
    Slot *target = slotPtr(slot);
    if (!target) {
        return;
    }
    target->config.primaryMuted = primaryMuted;
    target->config.microphoneMuted = micMuted;
    if (workerRunning(slot)) {
        SenderCommand cmd;
        cmd.kind = SenderCommandKind::SetMutes;
        cmd.primaryMuted = primaryMuted;
        cmd.microphoneMuted = micMuted;
        writeCommand(slot, cmd);
    }
}

void SenderSupervisor::setSendPacing(int slot, bool enabled, int maxQueueMs)
{
    Slot *target = slotPtr(slot);
    if (!target) {
        return;
    }
    target->config.sendPacingEnabled = enabled;
    target->config.sendPacingMaxQueueMs = maxQueueMs;
    if (workerRunning(slot)) {
        SenderCommand cmd;
        cmd.kind = SenderCommandKind::SetSendPacing;
        cmd.sendPacingEnabled = enabled;
        cmd.sendPacingMaxQueueMs = maxQueueMs;
        writeCommand(slot, cmd);
    }
}

void SenderSupervisor::setShoulderClamp(int slot, bool enabled)
{
    Slot *target = slotPtr(slot);
    if (!target) {
        return;
    }
    target->config.packedAlphaShoulderClamp = enabled;
    if (workerRunning(slot)) {
        SenderCommand cmd;
        cmd.kind = SenderCommandKind::SetShoulderClamp;
        cmd.packedAlphaShoulderClamp = enabled;
        writeCommand(slot, cmd);
    }
}

void SenderSupervisor::requestDiagnostics(int slot)
{
    if (!workerRunning(slot)) {
        return;
    }
    SenderCommand cmd;
    cmd.kind = SenderCommandKind::GetDiagnostics;
    writeCommand(slot, cmd);
}

void SenderSupervisor::refreshPeerTransportsAll()
{
    SenderCommand cmd;
    cmd.kind = SenderCommandKind::RefreshPeerTransports;
    for (std::size_t i = 0; i < d_->entries.size(); ++i) {
        if (workerRunning(static_cast<int>(i))) {
            writeCommand(static_cast<int>(i), cmd);
        }
    }
}

SenderSlotState SenderSupervisor::state(int slot) const
{
    const Slot *target = slotPtr(slot);
    return target ? target->state : SenderSlotState::Stopped;
}

QString SenderSupervisor::stateDetail(int slot) const
{
    const Slot *target = slotPtr(slot);
    return target ? target->detail : QString();
}

bool SenderSupervisor::workerRunning(int slot) const
{
    const Slot *target = slotPtr(slot);
    return target && target->process != nullptr &&
           target->process->state() != QProcess::NotRunning;
}

std::uint64_t SenderSupervisor::workerPid(int slot) const
{
    const Slot *target = slotPtr(slot);
    return target ? target->workerPid : 0;
}

int SenderSupervisor::restartCount(int slot) const
{
    const Slot *target = slotPtr(slot);
    return target ? target->restartCount : 0;
}

int SenderSupervisor::totalRestartCount(int slot) const
{
    const Slot *target = slotPtr(slot);
    return target ? target->totalRestarts : 0;
}

QString SenderSupervisor::slotLogPath(int slot) const
{
    const Slot *target = slotPtr(slot);
    return target ? target->logPath : QString();
}

std::optional<SenderWorkerStats> SenderSupervisor::lastStats(int slot) const
{
    const Slot *target = slotPtr(slot);
    return target ? target->lastStats : std::nullopt;
}

std::optional<SenderLiveStateInfo> SenderSupervisor::lastLiveInfo(int slot) const
{
    const Slot *target = slotPtr(slot);
    return target ? target->lastLiveInfo : std::nullopt;
}

QByteArray SenderSupervisor::lastDiagnosticsJson(int slot) const
{
    const Slot *target = slotPtr(slot);
    return target ? target->lastDiagnosticsJson : QByteArray();
}

nlohmann::json SenderSupervisor::senderDiagnostics() const
{
    nlohmann::json out = nlohmann::json::array();
    for (const auto &slot : d_->entries) {
        if (!slot) continue;
        nlohmann::json entry;
        entry["slot"] = slot->index;
        entry["state"] = slotStateName(slot->state);
        entry["detail"] = slot->detail.toStdString();
        entry["pid"] = slot->workerPid;
        entry["log_path"] = slot->logPath.toStdString();
        entry["stream_id"] = slot->config.startOptions.streamId;
        entry["room"] = slot->config.startOptions.room;
        entry["restarts"] = slot->totalRestarts;
        entry["last_error"] =
            slot->state == SenderSlotState::Failed ? slot->detail.toStdString() : std::string();
        if (slot->lastStats.has_value()) {
            const auto &st = *slot->lastStats;
            entry["codec"] = !st.codecName.empty() ? st.codecName : st.health.codec;
            entry["encoder"] = !st.encoderName.empty() ? st.encoderName : st.health.encoder;
            entry["fps"] = st.health.frameRate;
            entry["bitrate_kbps"] = st.health.videoBitrateKbps;
            entry["peers"] = st.health.peerCount;
            entry["width"] = st.health.width;
            entry["height"] = st.health.height;
        } else {
            entry["codec"] = slot->lastLiveInfo ? slot->lastLiveInfo->codecName : std::string();
            entry["encoder"] = slot->lastLiveInfo ? slot->lastLiveInfo->encoderName : std::string();
            entry["fps"] = 0.0;
            entry["bitrate_kbps"] = 0.0;
            entry["peers"] = 0;
            entry["width"] = 0;
            entry["height"] = 0;
        }
        out.push_back(std::move(entry));
    }
    return out;
}

bool SenderSupervisor::jobObjectValid() const
{
    return d_->jobObjectValid;
}

bool SenderSupervisor::processInJob(int slot) const
{
    const Slot *target = slotPtr(slot);
    if (!target) {
        return false;
    }
#ifdef _WIN32
    if (d_->jobObject == nullptr || target->process == nullptr ||
        target->process->state() == QProcess::NotRunning) {
        return false;
    }
    HANDLE child = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                               static_cast<DWORD>(target->process->processId()));
    if (child == nullptr) {
        return false;
    }
    BOOL inJob = FALSE;
    const BOOL queried = IsProcessInJob(child, static_cast<HANDLE>(d_->jobObject), &inJob);
    CloseHandle(child);
    return queried != FALSE && inJob != FALSE;
#else
    return target->inJob;
#endif
}

void SenderSupervisor::setJobObjectEnabled(bool enabled)
{
    d_->jobObjectEnabled = enabled;
#ifdef _WIN32
    if (!enabled && d_->jobObject != nullptr) {
        CloseHandle(static_cast<HANDLE>(d_->jobObject));
        d_->jobObject = nullptr;
        d_->jobObjectValid = false;
    }
#endif
}

void SenderSupervisor::setLogDirectory(const QString &directory)
{
    d_->logDirectory = directory;
    for (auto &slot : d_->entries) {
        if (slot && !workerRunning(slot->index)) {
            slot->logPath = QString::fromStdString(
                defaultSlotLogPath(slot->index, slot->runId, d_->logDirectory));
        }
    }
}

void SenderSupervisor::setStdoutDeferredForTesting(int slot, bool deferred)
{
    if (Slot *target = slotPtr(slot)) {
        target->stdoutDeferred = deferred;
    }
}

void SenderSupervisor::writeCommand(int slot, const SenderCommand &command)
{
    Slot *target = slotPtr(slot);
    if (!target || target->process == nullptr || target->process->state() == QProcess::NotRunning) {
        return;
    }
    const std::string line = encodeSenderCommand(command) + "\n";
    target->process->write(line.c_str(), static_cast<qint64>(line.size()));
    target->process->waitForBytesWritten(200);
}

void SenderSupervisor::transition(int slot, SenderSlotState next, const QString &detail)
{
    Slot *target = slotPtr(slot);
    if (!target) {
        return;
    }
    const bool changed = target->state != next || target->detail != detail;
    target->state = next;
    target->detail = detail;
    if (changed || next == SenderSlotState::Starting || next == SenderSlotState::Restarting) {
        emit slotStateChanged(slot, next, detail);
    }
}

void SenderSupervisor::startProcess(int slot, bool isRestart)
{
    Slot *target = slotPtr(slot);
    if (!target) {
        return;
    }
    if (target->stopGrace != nullptr) {
        target->stopGrace->stop();
    }
    ++target->attempt;
    target->stopAttempt = -1;
    target->failureReported = false;
    target->inJob = false;

    QProcess *process = target->ensureProcess(this);
    if (process->state() != QProcess::NotRunning) {
        target->stopping = true;
        process->kill();
        process->waitForFinished(kReapBoundMs);
        if (process->state() != QProcess::NotRunning) {
            target->stopping = false;
            failSlot(slot, QStringLiteral("worker did not exit within %1 ms of kill").arg(kReapBoundMs));
            return;
        }
    }

    target->stopping = false;
    target->overlongStdoutLine = false;
    target->overlongStderrLine = false;
    target->stdoutBuffer.clear();
    target->stderrBuffer.clear();

    if (!target->signalsConnected) {
        target->signalsConnected = true;
        connect(process, &QProcess::readyReadStandardOutput, this,
                [this, slot]() { handleStdout(slot); });
        connect(process, &QProcess::readyReadStandardError, this,
                [this, slot]() { handleStderr(slot); });
        connect(process, &QProcess::finished, this,
                [this, slot](int exitCode, QProcess::ExitStatus) { handleFinished(slot, exitCode); });
        connect(process, &QProcess::errorOccurred, this,
                [this, slot](QProcess::ProcessError error) {
                    if (error != QProcess::FailedToStart) {
                        return;
                    }
                    const QString exe = d_->useDefaultExecutable
                                            ? QCoreApplication::applicationFilePath()
                                            : d_->workerExecutablePath;
                    failSlot(slot, QStringLiteral("worker did not start: %1").arg(exe));
                });
    }

    transition(slot,
               isRestart ? SenderSlotState::Restarting : SenderSlotState::Starting,
               isRestart ? QStringLiteral("Restarting worker...")
                         : QStringLiteral("Starting..."));

    const QString exe = d_->useDefaultExecutable
                            ? QCoreApplication::applicationFilePath()
                            : d_->workerExecutablePath;
    process->setProcessChannelMode(QProcess::SeparateChannels);
#ifdef _WIN32
    process->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
#endif
    process->setProgram(exe);
    process->setArguments(d_->workerArguments);
    process->start();
    if (!process->waitForStarted(5000)) {
        failSlot(slot, QStringLiteral("worker did not start: %1").arg(exe));
        return;
    }

    assignToJob(slot, process);
    target->workerPid = static_cast<std::uint64_t>(process->processId());

    SenderCommand startCmd;
    startCmd.kind = SenderCommandKind::Start;
    startCmd.start = target->config;
    writeCommand(slot, startCmd);
}

void SenderSupervisor::assignToJob(int slot, QProcess *process)
{
    Slot *target = slotPtr(slot);
    if (!target) {
        return;
    }
#ifdef _WIN32
    if (d_->jobObject == nullptr || !d_->jobObjectEnabled) {
        return;
    }
    const qint64 pid = process->processId();
    HANDLE child = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE,
                               static_cast<DWORD>(pid));
    if (child == nullptr) {
        qWarning("[SenderSupervisor] slot %d: OpenProcess(%lld) failed: error %lu",
                 slot, static_cast<long long>(pid), static_cast<unsigned long>(GetLastError()));
        return;
    }
    const BOOL assigned = AssignProcessToJobObject(static_cast<HANDLE>(d_->jobObject), child);
    const unsigned long err = assigned != FALSE ? 0ul : static_cast<unsigned long>(GetLastError());
    CloseHandle(child);
    if (assigned == FALSE) {
        qWarning("[SenderSupervisor] slot %d: AssignProcessToJobObject(%lld) failed: error %lu",
                 slot, static_cast<long long>(pid), err);
        return;
    }
    target->inJob = true;
#else
    Q_UNUSED(process);
    target->inJob = true;
#endif
}

void SenderSupervisor::handleStderr(int slot)
{
    Slot *target = slotPtr(slot);
    if (!target || target->process == nullptr) {
        return;
    }
    const QByteArray chunk = target->process->readAllStandardError();
    if (chunk.isEmpty()) {
        return;
    }
    target->stderrBuffer.append(chunk);

    int emitted = 0;
    for (;;) {
        if (target->overlongStderrLine) {
            const int end = target->stderrBuffer.indexOf('\n');
            if (end < 0) {
                target->stderrBuffer.clear();
                break;
            }
            target->stderrBuffer.remove(0, end + 1);
            target->overlongStderrLine = false;
            continue;
        }
        const int newline = target->stderrBuffer.indexOf('\n');
        if (newline < 0) {
            if (target->stderrBuffer.size() > kMaxStderrBufferBytes) {
                target->stderrBuffer.clear();
                target->overlongStderrLine = true;
            }
            break;
        }
        const bool hasCr = newline > 0 && target->stderrBuffer.at(newline - 1) == '\r';
        const int lineBytes = newline - (hasCr ? 1 : 0);
        if (lineBytes > kMaxStderrBufferBytes) {
            target->stderrBuffer.remove(0, newline + 1);
            continue;
        }
        const QByteArray raw = target->stderrBuffer.left(newline);
        target->stderrBuffer.remove(0, newline + 1);
        const QString line = QString::fromUtf8(raw).trimmed();
        if (!line.isEmpty()) {
            emit workerStderr(slot, line);
            if (emitted < kStderrLogLinesPerRead) {
                qWarning("[SenderSupervisor] slot %d stderr: %s", slot, qUtf8Printable(line));
                ++emitted;
            }
        }
    }
}

void SenderSupervisor::handleStdout(int slot, bool drainingAfterExit)
{
    Slot *target = slotPtr(slot);
    if (!target || target->process == nullptr) {
        return;
    }
    if (target->stdoutDeferred && !drainingAfterExit) {
        return;
    }
    target->stdoutBuffer.append(target->process->readAllStandardOutput());

    for (;;) {
        if (target->overlongStdoutLine) {
            const int end = target->stdoutBuffer.indexOf('\n');
            if (end < 0) {
                target->stdoutBuffer.clear();
                return;
            }
            target->stdoutBuffer.remove(0, end + 1);
            target->overlongStdoutLine = false;
            continue;
        }
        const int newline = target->stdoutBuffer.indexOf('\n');
        if (newline < 0) {
            if (target->stdoutBuffer.size() > kMaxStdoutBufferBytes) {
                target->stdoutBuffer.clear();
                target->overlongStdoutLine = true;
                qWarning("[SenderSupervisor] slot %d: stdout line exceeded %d bytes; discarding",
                         slot, kMaxStdoutBufferBytes);
            }
            return;
        }
        const bool hasCr = newline > 0 && target->stdoutBuffer.at(newline - 1) == '\r';
        const int lineBytes = newline - (hasCr ? 1 : 0);
        if (lineBytes > kMaxStdoutBufferBytes) {
            target->stdoutBuffer.remove(0, newline + 1);
            continue;
        }
        QByteArray raw = target->stdoutBuffer.left(newline);
        target->stdoutBuffer.remove(0, newline + 1);
        if (raw.endsWith('\r')) {
            raw.chop(1);
        }
        const auto event = decodeSenderEvent(
            std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())));
        if (!event.has_value()) {
            continue;
        }
        switch (event->kind) {
            case SenderEventKind::State: {
                const QString detail = QString::fromStdString(event->detail);
                if (event->state == "failed") {
                    failSlot(slot, detail.isEmpty() ? QStringLiteral("Worker reported failure") : detail);
                } else if (target->failureReported || target->state == SenderSlotState::Failed) {
                    // Ignore late state claims after failure.
                } else if (target->stopping &&
                           (event->state == "starting" || event->state == "live")) {
                    // Ignore late starting/live while stopping.
                } else if (event->state == "starting") {
                    if (target->state != SenderSlotState::Restarting) {
                        transition(slot, SenderSlotState::Starting, detail);
                    }
                } else if (event->state == "live") {
                    target->lastLiveInfo = event->liveInfo;
                    transition(slot, SenderSlotState::Live, detail);
                } else if (event->state == "stopped" && target->stopping) {
                    transition(slot, SenderSlotState::Stopped, QString());
                }
                break;
            }
            case SenderEventKind::Stats:
                target->lastStats = event->stats;
                emit slotStatsUpdated(slot, event->stats);
                break;
            case SenderEventKind::RuntimeEvent:
                emit slotRuntimeEvent(slot, QString::fromStdString(event->message), event->fatal);
                break;
            case SenderEventKind::Diagnostics:
                target->lastDiagnosticsJson = QByteArray::fromStdString(event->diagnosticsJson);
                emit slotDiagnosticsReady(slot, target->lastDiagnosticsJson);
                break;
        }
    }
}

void SenderSupervisor::failSlot(int slot, const QString &detail)
{
    Slot *target = slotPtr(slot);
    if (!target) {
        return;
    }
    if (target->stopping) {
        return;
    }
    if (target->failureReported || target->state == SenderSlotState::Failed) {
        return;
    }
    target->failureReported = true;
    target->stopping = false;
    if (target->stopGrace != nullptr) {
        target->stopGrace->stop();
    }
    target->state = SenderSlotState::Failed;
    target->detail = detail;
    qWarning("[SenderSupervisor] slot %d failed: %s", slot, qUtf8Printable(detail));

    if (target->process != nullptr && target->process->state() != QProcess::NotRunning) {
        target->process->kill();
        target->process->waitForFinished(1000);
    }
    target->workerPid = 0;
    emit slotStateChanged(slot, SenderSlotState::Failed, detail);
}

void SenderSupervisor::handleFinished(int slot, int exitCode)
{
    Slot *target = slotPtr(slot);
    if (!target) {
        return;
    }
    handleStdout(slot, /*drainingAfterExit=*/true);
    handleStderr(slot);
    target->workerPid = 0;

    if (target->stopping) {
        if (target->stopGrace != nullptr) {
            target->stopGrace->stop();
        }
        target->stopping = false;
        if (target->state != SenderSlotState::Stopped) {
            transition(slot, SenderSlotState::Stopped, QString());
        }
        return;
    }
    if (target->state == SenderSlotState::Failed || target->state == SenderSlotState::Stopped) {
        return;
    }

    const qint64 now = monotonicMs();
    if (target->restartCount == 0 || now - target->firstUnexpectedExitMs > kRestartWindowMs) {
        target->restartCount = 1;
        target->firstUnexpectedExitMs = now;
        ++target->totalRestarts;
        qWarning("[SenderSupervisor] slot %d exited unexpectedly (code %d); restarting once",
                 slot, exitCode);
        startProcess(slot, /*isRestart=*/true);
        return;
    }

    failSlot(slot, QStringLiteral("Worker crashed repeatedly (exit code %1; see log)").arg(exitCode));
}

}  // namespace versus::sender
