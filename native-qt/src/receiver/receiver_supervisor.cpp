#include "versus/receiver/receiver_supervisor.h"

#include "versus/receiver/receiver_diagnostics.h"
#include "versus/receiver/receiver_log.h"


#include <QDateTime>
#include <QDebug>
#include <QProcess>
#include <chrono>
#include <QDir>
#include <QUuid>
#include <QTimer>

#include <utility>

#ifdef _WIN32
#include <windows.h>
#endif

namespace versus::receiver {

namespace {

// A worker that dies twice inside this window is treated as a crash loop rather than a transient
// fault, so the card latches Failed and stops respawning a process that cannot stay up.
constexpr qint64 kRestartWindowMs = 60000;

// How long a stopped worker is given to publish its clear frame and exit before it is killed.
constexpr int kStopGraceMs = 2000;
// Upper bound on waiting for a killed worker, so the GUI thread never blocks on a wedged child.
constexpr int kReapBoundMs = 5000;

// A worker that writes a line longer than this is not speaking the protocol; the bytes are counted
// as dropped and skipped up to the next newline so one bad line cannot grow the buffer without
// bound or wedge the supervisor.
constexpr int kMaxStdoutBufferBytes = 64 * 1024;

// Upper bound on how much stderr is logged per read, so a flooding worker cannot turn the parent log
// into the flood.
constexpr int kStderrLogLinesPerRead = 20;

// The stderr buffer gets the same cap as stdout, for the same reason: a worker that stops emitting
// newlines must not be able to grow it without bound. stderr is drained to keep the child's pipe
// moving even when nothing is emitted, so a delimiter-free run is discarded rather than held.
constexpr int kMaxStderrBufferBytes = 64 * 1024;

// Monotonic milliseconds for the crash-loop window: wall-clock time can jump (a time sync, a
// suspend/resume) and would either let a crash loop restart forever or fail a healthy card.
qint64 monotonicMs()
{
    return static_cast<qint64>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

}  // namespace

struct ReceiverSupervisor::Card {
    ReceiveCardConfig config;
    ReceiveCardState state = ReceiveCardState::Stopped;
    QString detail;
    int restartCount = 0;
    qint64 firstUnexpectedExitMs = 0;
    bool stopping = false;
    bool signalsConnected = false;
    bool failureReported = false;
    bool inJob = false;
    // Which process attempt the pending stop-grace timer belongs to, and which one armed it. The
    // QProcess object is reused across attempts, so binding the timer to the object would let a
    // stale timer kill a later, healthy worker; it is bound to the attempt instead.
    int attempt = 0;
    int stopAttempt = -1;
    QTimer *stopGrace = nullptr;
    QProcess *process = nullptr;
    QByteArray stdoutBuffer;
    bool overlongLine = false;
    qint64 droppedStdoutBytes = 0;
    qint64 consumedStderrBytes = 0;
    qint64 droppedStderrBytes = 0;
    // A stderr line can arrive in pieces: only complete lines are emitted, so the tail of the last
    // read waits here for the rest, exactly like stdoutBuffer above. overlongStderrLine is set while
    // the rest of a discarded delimiter-free run is skipped up to the next newline.
    QByteArray stderrBuffer;
    bool overlongStderrLine = false;

    // This card's own log file, created with the card so the path is stable for the whole run, plus
    // the few facts a support bundle needs that are not in the worker's events. The worker owns the
    // file; the parent only names it.
    QString logPath;
    std::string runId;
    std::uint64_t workerPid = 0;
    int totalRestarts = 0;
    std::optional<WorkerStats> lastStats;
    std::string redactedUrl;
    std::string senderName;

    QProcess *ensureProcess(ReceiverSupervisor *owner)
    {
        if (process == nullptr) {
            process = new QProcess(owner);
        }
        return process;
    }
};

struct ReceiverSupervisor::Private {
    QString workerExecutablePath;
    QStringList workerArguments;
    std::vector<std::unique_ptr<Card>> cards;
    void *jobObject = nullptr;
    bool jobObjectValid = false;
    std::function<void(int)> clearFrameHook;
    QString logDirectory;
    bool reapSurvivesKill = false;
    // False only when a test asks for it, or when CreateJobObject/its limit failed: the destructor
    // then has to kill each worker itself.
    bool jobObjectEnabled = true;
};

ReceiverSupervisor::ReceiverSupervisor(const QString &workerExecutablePath,
                                       const QStringList &workerArguments, QObject *parent)
    : QObject(parent), d_(std::make_unique<Private>())
{
    d_->workerExecutablePath = workerExecutablePath;
    d_->workerArguments = workerArguments;

    qRegisterMetaType<versus::receiver::ReceiveCardState>(
        "versus::receiver::ReceiveCardState");
    qRegisterMetaType<versus::receiver::WorkerStats>("versus::receiver::WorkerStats");

#ifdef _WIN32
    if (!d_->jobObjectEnabled) {
        return;
    }
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job != nullptr) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        const BOOL configured =
            SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits,
                                    sizeof(limits));
        if (configured != FALSE) {
            d_->jobObject = job;
            d_->jobObjectValid = true;
        } else {
            qWarning("[Receiver] SetInformationJobObject(kill-on-close) failed: error %lu; "
                     "workers will not be killed when the parent dies",
                     static_cast<unsigned long>(GetLastError()));
            CloseHandle(job);
        }
    } else {
        qWarning("[Receiver] CreateJobObject failed: error %lu; workers will not be killed when "
                 "the parent dies",
                 static_cast<unsigned long>(GetLastError()));
    }
#endif
}

ReceiverSupervisor::~ReceiverSupervisor()
{
    // Every card is stopping before the job handle closes. The job kill delivers finished() while
    // the card still looks Live, and a Live card would be read as an unexpected exit and restarted
    // inside the destructor - the new child is outside the (about to close) job and outlives us.
    for (auto &card : d_->cards) {
        if (card->stopGrace != nullptr) {
            card->stopGrace->stop();
        }
        card->stopping = true;
        card->stopAttempt = card->attempt;
    }

    // Closing the kill-on-close handle is the authoritative kill: it reaches every worker assigned
    // to the job, including grandchildren, and it works whether or not the child has a window to
    // receive WM_CLOSE. What it does not do is let QProcess notice, so one bounded wait per process
    // follows to reap it. No per-card terminate/kill escalation: it would duplicate the job's work
    // and could hand a new QProcess a stale exit.
    const bool hadJobObject = d_->jobObjectValid;
#ifdef _WIN32
    if (d_->jobObject != nullptr) {
        CloseHandle(static_cast<HANDLE>(d_->jobObject));
        d_->jobObject = nullptr;
        d_->jobObjectValid = false;
    }
#endif
    for (auto &card : d_->cards) {
        if (card->process == nullptr || card->process->state() == QProcess::NotRunning) {
            continue;
        }
        if (!hadJobObject) {
            // No job handle existed to close, so the only way to stop the child is to ask this
            // QProcess to kill it. Without this the worker outlives the parent and keeps owning the
            // Spout sender name.
            card->process->kill();
        }
        card->process->waitForFinished(2000);
    }
}

void ReceiverSupervisor::setJobObjectEnabled(bool enabled)
{
    // One-way test seam. Disabling it closes the handle this supervisor created, so the destructor
    // takes the same "no job object existed" path a machine where CreateJobObject fails would take.
    d_->jobObjectEnabled = enabled;
#ifdef _WIN32
    if (!enabled && d_->jobObject != nullptr) {
        CloseHandle(static_cast<HANDLE>(d_->jobObject));
        d_->jobObject = nullptr;
        d_->jobObjectValid = false;
    }
#endif
}

std::uint64_t ReceiverSupervisor::workerPid(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return 0;
    }
    return d_->cards[static_cast<std::size_t>(card)]->workerPid;
}

int ReceiverSupervisor::totalRestartCount(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return 0;
    }
    return d_->cards[static_cast<std::size_t>(card)]->totalRestarts;
}

std::optional<WorkerStats> ReceiverSupervisor::lastStats(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return std::nullopt;
    }
    return d_->cards[static_cast<std::size_t>(card)]->lastStats;
}

int ReceiverSupervisor::addCard(const ReceiveCardConfig &config)
{
    const int index = static_cast<int>(d_->cards.size());
    auto card = std::make_unique<Card>();
    card->config = config;
    card->runId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    const std::string runId = card->runId;
    // A caller that already decided where the worker log goes (a restored card, or a test) keeps
    // that path; otherwise the documented default under the configured directory.
    if (!config.logPath.empty()) {
        card->logPath = QString::fromStdString(config.logPath);
    } else {
        card->logPath = d_->logDirectory.isEmpty()
                            ? QString::fromStdString(receiverLogPath(index, runId))
                            : QDir(d_->logDirectory)
                                  .filePath(QStringLiteral("card-%1-%2.log")
                                                .arg(index)
                                                .arg(QString::fromStdString(runId)));
    }

    // Redact here even when the caller already did: this string ends up in every log line and in the
    // diagnostics document, so the supervisor is the last place that can guarantee it is clean.
    card->redactedUrl = redactUrl(config.redactedUrl.empty() ? config.streamId : config.redactedUrl);
    card->senderName = config.senderName;

    card->stopGrace = new QTimer(this);
    card->stopGrace->setSingleShot(true);
    card->stopGrace->setInterval(kStopGraceMs);
    connect(card->stopGrace, &QTimer::timeout, this, [this, index]() {
        Card &target = *d_->cards[static_cast<std::size_t>(index)];
        // The attempt must still be the one that armed the timer: anything else means the card was
        // reactivated (or restarted) and this timer is stale.
        if (!target.stopping || target.stopAttempt != target.attempt) {
            return;
        }
        if (target.process != nullptr && target.process->state() != QProcess::NotRunning) {
            // Kill, not terminate: a console worker has no window to receive WM_CLOSE, and a worker
            // that ignores the stop command is exactly the case this timer exists for.
            target.process->kill();
        }
    });

    d_->cards.push_back(std::move(card));
    return index;
}

void ReceiverSupervisor::setClearFrameHook(std::function<void(int)> hook)
{
    d_->clearFrameHook = std::move(hook);
}

void ReceiverSupervisor::setReapSimulationForTesting(bool processSurvivesKill)
{
    d_->reapSurvivesKill = processSurvivesKill;
}

void ReceiverSupervisor::setLogDirectory(const QString &directory)
{
    d_->logDirectory = directory;
}

QString ReceiverSupervisor::cardLogPath(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return {};
    }
    return d_->cards[static_cast<std::size_t>(card)]->logPath;
}

nlohmann::json ReceiverSupervisor::receiveDiagnostics() const
{
    std::vector<ReceiverCardDiagnostics> cards;
    cards.reserve(d_->cards.size());
    for (std::size_t i = 0; i < d_->cards.size(); ++i) {
        const Card &card = *d_->cards[i];
        ReceiverCardDiagnostics entry;
        entry.card = static_cast<int>(i);
        switch (card.state) {
            case ReceiveCardState::Stopped:
                entry.state = "stopped";
                break;
            case ReceiveCardState::Starting:
                entry.state = "starting";
                break;
            case ReceiveCardState::Live:
                entry.state = "live";
                break;
            case ReceiveCardState::Failed:
                entry.state = "failed";
                break;
        }
        entry.pid = card.workerPid;
        entry.logPath = card.logPath.toStdString();
        entry.url = card.redactedUrl;
        entry.senderName = card.senderName;
        entry.lastError =
            card.state == ReceiveCardState::Failed ? card.detail.toStdString() : std::string();
        entry.reconnects = card.totalRestarts;
        // The stats the worker last reported, not zeros: a diagnostics bundle is the only view a
        // remote tester has, and "0 fps, 0 kbps" reads as a dead stream rather than an unknown one.
        if (card.lastStats.has_value()) {
            entry.fps = card.lastStats->fps;
            entry.bitrateKbps = card.lastStats->bitrateKbps;
            entry.bufferMs = card.lastStats->bufferMs;
        }
        cards.push_back(std::move(entry));
    }
    return receiveDiagnosticsJson(cards);
}

ReceiveCardState ReceiverSupervisor::state(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return ReceiveCardState::Stopped;
    }
    return d_->cards[static_cast<std::size_t>(card)]->state;
}

QString ReceiverSupervisor::stateDetail(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return {};
    }
    return d_->cards[static_cast<std::size_t>(card)]->detail;
}

int ReceiverSupervisor::restartCount(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return 0;
    }
    return d_->cards[static_cast<std::size_t>(card)]->restartCount;
}

bool ReceiverSupervisor::jobObjectValid() const
{
    return d_->jobObjectValid;
}

bool ReceiverSupervisor::workerRunning(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return false;
    }
    const Card &target = *d_->cards[static_cast<std::size_t>(card)];
    return target.process != nullptr && target.process->state() != QProcess::NotRunning;
}

bool ReceiverSupervisor::processInJob(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return false;
    }
    const Card &target = *d_->cards[static_cast<std::size_t>(card)];
#ifdef _WIN32
    if (d_->jobObject == nullptr || target.process == nullptr ||
        target.process->state() == QProcess::NotRunning) {
        return false;
    }
    HANDLE child = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                               static_cast<DWORD>(target.process->processId()));
    if (child == nullptr) {
        return false;
    }
    BOOL inJob = FALSE;
    const BOOL queried =
        IsProcessInJob(child, static_cast<HANDLE>(d_->jobObject), &inJob);
    CloseHandle(child);
    return queried != FALSE && inJob != FALSE;
#else
    return target.inJob;
#endif
}

qint64 ReceiverSupervisor::consumedStderrBytes(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return 0;
    }
    return d_->cards[static_cast<std::size_t>(card)]->consumedStderrBytes;
}

qint64 ReceiverSupervisor::droppedStderrBytes(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return 0;
    }
    return d_->cards[static_cast<std::size_t>(card)]->droppedStderrBytes;
}

qint64 ReceiverSupervisor::pendingStderrBytes(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return 0;
    }
    return d_->cards[static_cast<std::size_t>(card)]->stderrBuffer.size();
}

qint64 ReceiverSupervisor::droppedStdoutBytes(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return 0;
    }
    return d_->cards[static_cast<std::size_t>(card)]->droppedStdoutBytes;
}

void ReceiverSupervisor::applyAudio(int card, const std::string &deviceId, int volume, bool mute)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return;
    }
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    target.config.audioDeviceId = deviceId;
    target.config.volume = volume;
    target.config.mute = mute;
    if (workerRunning(card)) {
        WorkerCommand audio;
        audio.kind = WorkerCommandKind::SetAudio;
        audio.audioDeviceId = target.config.audioDeviceId;
        audio.volume = target.config.volume;
        audio.mute = target.config.mute;
        writeCommand(card, audio);
    }
}

void ReceiverSupervisor::applyBuffer(int card, int bufferMs)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return;
    }
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    target.config.bufferMs = bufferMs;
    if (workerRunning(card)) {
        WorkerCommand buffer;
        buffer.kind = WorkerCommandKind::SetBuffer;
        buffer.bufferMs = bufferMs;
        writeCommand(card, buffer);
    }
}

void ReceiverSupervisor::writeCommand(int card, const WorkerCommand &command)
{
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    if (target.process == nullptr || target.process->state() == QProcess::NotRunning) {
        return;
    }
    const std::string line = encodeWorkerCommand(command) + "\n";
    target.process->write(line.c_str(), static_cast<qint64>(line.size()));
    target.process->waitForBytesWritten(200);
}

void ReceiverSupervisor::transition(int card, ReceiveCardState next, const QString &detail)
{
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    const bool changed = target.state != next || target.detail != detail;
    target.state = next;
    target.detail = detail;
    if (changed || next == ReceiveCardState::Starting) {
        emit cardStateChanged(card, next, detail);
    }
}

void ReceiverSupervisor::activate(int card)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return;
    }
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    if (target.state == ReceiveCardState::Starting || target.state == ReceiveCardState::Live) {
        return;
    }
    target.restartCount = 0;
    target.firstUnexpectedExitMs = 0;
    target.stopping = false;
    startProcess(card);
}

void ReceiverSupervisor::startProcess(int card)
{
    Card &target = *d_->cards[static_cast<std::size_t>(card)];

    // Supersede anything left over from the previous attempt: a pending stop-grace timer belongs to
    // an attempt that no longer exists, and its callback would otherwise kill the process started
    // below.
    if (target.stopGrace != nullptr) {
        target.stopGrace->stop();
    }
    ++target.attempt;
    target.stopAttempt = -1;
    target.failureReported = false;
    target.inJob = false;

    // Kill and reap the old worker *while it still counts as stopping*. If the flags and buffers
    // were reset first, the finished() that the kill produces would look like an unexpected exit and
    // trigger a restart on top of a process that is already starting, and its buffered output would
    // be read as the new attempt's.
    QProcess *process = target.ensureProcess(this);
    // reapSurvivesKill is the test seam for "the old worker survived being killed": Windows cannot
    // produce that state on demand because TerminateProcess is immediate. The seam only widens the
    // condition the real failure branch tests - the branch itself, the failCard call and the early
    // return are the production code, not a copy of it.
    if (process->state() != QProcess::NotRunning || d_->reapSurvivesKill) {
        target.stopping = true;
        process->kill();
        process->waitForFinished(2000);
        // Only now, with the old process gone, is it safe to clear the per-attempt state. The wait is
        // bounded: this runs on the GUI thread, and a worker stuck in a driver call must not freeze
        // the window - after the bound the process is killed again and reported, not waited on. The
        // simulation does not wait at all: there is nothing to wait for.
        const int boundMs = d_->reapSurvivesKill ? 0 : kReapBoundMs;
        int waitedMs = 0;
        while (process->state() != QProcess::NotRunning && waitedMs < boundMs) {
            process->waitForFinished(500);
            waitedMs += 500;
        }
        if (process->state() != QProcess::NotRunning || d_->reapSurvivesKill) {
            // Still running after the bound and a second kill: the worker is wedged past saving.
            // Fail the card with a named reason and return - calling start() now would run a second
            // process behind a live one, and the old one's stdout would be read as the new attempt's.
            target.stopping = false;
            failCard(card, QStringLiteral("worker did not exit within %1 ms of kill")
                               .arg(kReapBoundMs));
            return;
        }
    }
    target.stopping = false;
    target.overlongLine = false;
    target.droppedStdoutBytes = 0;
    target.consumedStderrBytes = 0;
    target.droppedStderrBytes = 0;
    target.overlongStderrLine = false;
    target.stderrBuffer.clear();
    target.stdoutBuffer.clear();

    if (!target.signalsConnected) {
        target.signalsConnected = true;
        connect(process, &QProcess::readyReadStandardOutput, this,
                [this, card]() { handleStdout(card); });
        connect(process, &QProcess::readyReadStandardError, this,
                [this, card]() { handleStderr(card); });
        connect(process, &QProcess::finished, this,
                [this, card](int exitCode, QProcess::ExitStatus) {
                    handleFinished(card, exitCode);
                });
        connect(process, &QProcess::errorOccurred, this,
                [this, card](QProcess::ProcessError error) {
                    if (error != QProcess::FailedToStart) {
                        return;
                    }
                    failCard(card, QStringLiteral("worker did not start: %1")
                                      .arg(d_->workerExecutablePath));
                });
    }

    transition(card, ReceiveCardState::Starting, QStringLiteral("launching worker"));

    process->setProcessChannelMode(QProcess::SeparateChannels);
    process->setProgram(d_->workerExecutablePath);
    process->setArguments(d_->workerArguments);
    process->start();
    if (!process->waitForStarted(5000)) {
        failCard(card, QStringLiteral("worker did not start: %1").arg(d_->workerExecutablePath));
        return;
    }

    assignToJob(card, process);
    target.workerPid = static_cast<std::uint64_t>(process->processId());
    // The parent records the lifecycle in its own log; the card file belongs to the worker, which
    // owns and rotates it. Two rotating sinks on one file lose lines.
    {
        ReceiverLogEvent startEvent;
        startEvent.card = card;
        startEvent.code = event::kStart;
        startEvent.pid = target.workerPid;
        startEvent.url = target.redactedUrl;
        startEvent.sender = target.config.senderName;
        startEvent.note = target.logPath.toStdString();
        qInfo("%s", formatReceiverLogLine(startEvent).c_str());
    }

    WorkerCommand start;
    start.kind = WorkerCommandKind::Start;
    start.streamId = target.config.streamId;
    start.room = target.config.room;
    start.password = target.config.password;
    start.passwordDisabled = target.config.passwordDisabled;
    start.salt = target.config.salt;
    start.senderName = target.config.senderName;
    start.wss = target.config.wss;
    start.logPath = target.logPath.toStdString();
    writeCommand(card, start);

    // The card's audio and buffer settings are part of starting the stream, not a later adjustment:
    // a worker that waits for them would publish its first frames with the wrong gain.
    WorkerCommand audio;
    audio.kind = WorkerCommandKind::SetAudio;
    audio.audioDeviceId = target.config.audioDeviceId;
    audio.volume = target.config.volume;
    audio.mute = target.config.mute;
    writeCommand(card, audio);

    WorkerCommand buffer;
    buffer.kind = WorkerCommandKind::SetBuffer;
    buffer.bufferMs = target.config.bufferMs;
    writeCommand(card, buffer);
}

void ReceiverSupervisor::assignToJob(int card, QProcess *process)
{
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
#ifdef _WIN32
    if (d_->jobObject == nullptr) {
        return;
    }
    const qint64 pid = process->processId();
    HANDLE child = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE,
                               static_cast<DWORD>(pid));
    if (child == nullptr) {
        // Reported through transition(), not by writing detail behind the signals: the card keeps
        // its state, the detail is visible to whoever renders it, and the UI is told to re-read.
        transition(card, target.state,
                   QStringLiteral("could not open worker pid %1: error %2")
                       .arg(pid)
                       .arg(static_cast<unsigned long>(GetLastError())));
        qWarning("[Receiver] card %d: %s", card, qUtf8Printable(target.detail));
        return;
    }
    const BOOL assigned = AssignProcessToJobObject(static_cast<HANDLE>(d_->jobObject), child);
    const unsigned long error = assigned != FALSE ? 0ul : static_cast<unsigned long>(GetLastError());
    CloseHandle(child);
    if (assigned == FALSE) {
        transition(card, target.state,
                   QStringLiteral("worker pid %1 could not join the job object: error %2")
                       .arg(pid)
                       .arg(error));
        qWarning("[Receiver] card %d: %s", card, qUtf8Printable(target.detail));
        return;
    }
    target.inJob = true;
#else
    Q_UNUSED(process);
    target.inJob = true;
#endif
}

void ReceiverSupervisor::handleStderr(int card)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return;
    }
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    if (target.process == nullptr) {
        return;
    }
    const QByteArray chunk = target.process->readAllStandardError();
    if (chunk.isEmpty()) {
        return;
    }
    target.consumedStderrBytes += chunk.size();
    target.stderrBuffer.append(chunk);

    // Same for(;;) shape as handleStdout: the newline index is recomputed at the top of every
    // iteration. The old while() loop reused the index it had just consumed, so dropping an
    // overlong line left a stale index behind: the rest of the buffer was sliced as one mangled
    // line and the partial tail was wiped with it.
    int emitted = 0;
    for (;;) {
        if (target.overlongStderrLine) {
            // Still inside a run that already blew the cap: skip everything up to its newline.
            const int end = target.stderrBuffer.indexOf('\n');
            if (end < 0) {
                target.droppedStderrBytes += target.stderrBuffer.size();
                target.stderrBuffer.clear();
                break;
            }
            target.droppedStderrBytes += end + 1;
            target.stderrBuffer.remove(0, end + 1);
            target.overlongStderrLine = false;
            continue;
        }

        const int newline = target.stderrBuffer.indexOf('\n');
        if (newline < 0) {
            // Delimiter-free run, capped inside the loop: complete lines consumed earlier in this
            // read must not let the remainder grow past the cap. The partial tail is kept.
            if (target.stderrBuffer.size() > kMaxStderrBufferBytes) {
                target.droppedStderrBytes += target.stderrBuffer.size();
                target.stderrBuffer.clear();
                target.overlongStderrLine = true;
                qWarning("[Receiver] card %d: stderr line exceeded %d bytes; discarding up to the "
                         "next newline",
                         card, kMaxStderrBufferBytes);
            }
            break;
        }

        // A delimited line can still be oversized: one read can deliver 96 KiB plus its newline,
        // which the delimiter-free guard never sees. A trailing CR is not part of the line.
        const bool hasCarriageReturn = newline > 0 && target.stderrBuffer.at(newline - 1) == '\r';
        const int lineBytes = newline - (hasCarriageReturn ? 1 : 0);
        if (lineBytes > kMaxStderrBufferBytes) {
            target.droppedStderrBytes += newline + 1;
            target.stderrBuffer.remove(0, newline + 1);
            qWarning("[Receiver] card %d: stderr line of %lld bytes exceeded %d bytes; discarding it",
                     card, static_cast<long long>(lineBytes), kMaxStderrBufferBytes);
            continue;  // the next iteration recomputes the newline
        }

        const QByteArray raw = target.stderrBuffer.left(newline);
        target.stderrBuffer.remove(0, newline + 1);
        const QString line = QString::fromUtf8(raw).trimmed();
        if (!line.isEmpty()) {
            emit workerStderr(card, line);
            if (emitted < kStderrLogLinesPerRead) {
                qWarning("[Receiver] card %d stderr: %s", card, qUtf8Printable(line));
                ++emitted;
            }
        }
    }
    if (emitted >= kStderrLogLinesPerRead) {
        qWarning("[Receiver] card %d: further stderr line(s) on this read were not logged", card);
    }
}

void ReceiverSupervisor::handleStdout(int card)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return;
    }
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    if (target.process == nullptr) {
        return;
    }
    target.stdoutBuffer.append(target.process->readAllStandardOutput());

    for (;;) {
        if (target.overlongLine) {
            const int end = target.stdoutBuffer.indexOf('\n');
            if (end < 0) {
                target.droppedStdoutBytes += target.stdoutBuffer.size();
                target.stdoutBuffer.clear();
                return;
            }
            target.droppedStdoutBytes += end + 1;
            target.stdoutBuffer.remove(0, end + 1);
            target.overlongLine = false;
            continue;
        }

        const int newline = target.stdoutBuffer.indexOf('\n');
        if (newline < 0) {
            if (target.stdoutBuffer.size() > kMaxStdoutBufferBytes) {
                // No newline in sight and already past the cap: drop what we have and skip
                // everything up to the next newline, so a worker that stops emitting delimiters
                // cannot grow this buffer without bound.
                target.droppedStdoutBytes += target.stdoutBuffer.size();
                target.stdoutBuffer.clear();
                target.overlongLine = true;
                qWarning("[Receiver] card %d: stdout line exceeded %d bytes; discarding up to the "
                         "next newline",
                         card, kMaxStdoutBufferBytes);
            }
            return;
        }
        if (newline > kMaxStdoutBufferBytes) {
            target.droppedStdoutBytes += newline + 1;
            target.stdoutBuffer.remove(0, newline + 1);
            qWarning("[Receiver] card %d: dropped a %d-byte stdout line", card, newline);
            continue;
        }

        QByteArray raw = target.stdoutBuffer.left(newline);
        target.stdoutBuffer.remove(0, newline + 1);
        if (raw.endsWith('\r')) {
            raw.chop(1);
        }
        const auto event = decodeWorkerEvent(std::string_view(raw.constData(),
                                                             static_cast<std::size_t>(raw.size())));
        if (!event.has_value()) {
            continue;
        }
        switch (event->kind) {
            case WorkerEventKind::State: {
                const QString detail = QString::fromStdString(event->detail);
                if (event->state == "failed") {
                    // Always routed through failCard, which is idempotent once the card has failed.
                    failCard(card, detail.isEmpty() ? QStringLiteral("worker reported failure")
                                                    : detail);
                } else if (target.failureReported ||
                           target.state == ReceiveCardState::Failed) {
                    // Failure is terminal: a worker that later claims to be Starting or Live is
                    // contradicting a settled outcome, so the claim is logged and ignored.
                    qWarning("[Receiver] card %d: state '%s' ignored after failure (detail '%s')",
                             card, event->state.c_str(), event->detail.c_str());
                } else if (target.stopping &&
                           (event->state == "starting" || event->state == "live")) {
                    // The card is leaving: a worker that claims to be starting or live on its way
                    // out must not put it back into a running state the user did not ask for.
                    qWarning("[Receiver] card %d: state '%s' ignored while stopping", card,
                             event->state.c_str());
                } else if (event->state == "starting") {
                    transition(card, ReceiveCardState::Starting, detail);
                } else if (event->state == "live") {
                    transition(card, ReceiveCardState::Live, detail);
                } else if (event->state == "stopped" && target.stopping) {
                    transition(card, ReceiveCardState::Stopped, QString());
                } else {
                    // Unknown or unsolicited: visible in the log, never silently dropped, and the
                    // card keeps the state its own lifecycle gave it.
                    qWarning("[Receiver] card %d: worker reported state '%s' (detail '%s')",
                             card, event->state.c_str(), event->detail.c_str());
                }
                break;
            }
            case WorkerEventKind::Stats:
                // Cached before the signal: a UI that subscribes after the first stats event still
                // gets the numbers, and the diagnostics read does not depend on signal timing.
                target.lastStats = event->stats;
                emit cardStats(card, event->stats);
                break;
            case WorkerEventKind::Error:
                failCard(card, event->detail.empty()
                                   ? QStringLiteral("worker reported an error")
                                   : QString::fromStdString(event->detail));
                break;
        }
    }
}

void ReceiverSupervisor::failCard(int card, const QString &detail)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return;
    }
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    if (target.stopping) {
        // The card is being stopped: the stop path owns the outcome. A failure reported on the way
        // out must not resurrect a Failed card, restack the detail, or fire the clear-frame hook the
        // worker is already handling itself.
        qWarning("[Receiver] card %d: failure after stop ignored: %s", card,
                 qUtf8Printable(detail));
        return;
    }
    if (target.failureReported || target.state == ReceiveCardState::Failed) {
        // Terminal already: a second failure must not fire the clear-frame hook again or restack
        // the detail, and it must not queue a restart.
        return;
    }
    target.failureReported = true;
    target.stopping = false;
    if (target.stopGrace != nullptr) {
        target.stopGrace->stop();
    }

    // Terminal state first, kill second. Killing waits on the process, that wait delivers the
    // finished() signal, and a card that was not already Failed there would be read as an
    // unexpected exit and restarted - which is exactly the crash loop this function exists to end.
    {
        ReceiverLogEvent event;
        event.card = card;
        event.code = event::kCrash;
        event.pid = target.workerPid;
        event.errorCode = "worker-failure";
        event.note = detail.toStdString() + " log=" + target.logPath.toStdString();
        qCritical("%s", formatReceiverLogLine(event).c_str());
    }
    qWarning("[Receiver] card %d failed: %s", card, qUtf8Printable(detail));
    transition(card, ReceiveCardState::Failed, detail);

    if (target.process != nullptr && target.process->state() != QProcess::NotRunning) {
        // The worker is still alive (error event, reported failure) or wedged; killing it here is
        // what makes "the child is gone" a property of failing rather than of the worker's mood.
        target.process->kill();
        target.process->waitForFinished(1000);
    }

    target.workerPid = 0;
    if (d_->clearFrameHook) {
        d_->clearFrameHook(card);
    }
}

void ReceiverSupervisor::handleFinished(int card, int exitCode)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return;
    }
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    // The process is gone on every path through here, so the pid goes with it before any branch
    // decides what the card becomes - a stale number would name whatever the OS recycles it to.
    target.workerPid = 0;
    if (target.stopping) {
        if (target.stopGrace != nullptr) {
            target.stopGrace->stop();
        }
        target.stopping = false;
        if (target.state != ReceiveCardState::Stopped) {
            transition(card, ReceiveCardState::Stopped, QString());
        }
        return;
    }
    if (target.state == ReceiveCardState::Failed || target.state == ReceiveCardState::Stopped) {
        return;
    }

    target.workerPid = 0;
    const qint64 now = monotonicMs();
    if (target.restartCount == 0 || now - target.firstUnexpectedExitMs > kRestartWindowMs) {
        target.restartCount = 1;
        target.firstUnexpectedExitMs = now;
        ++target.totalRestarts;
        {
            ReceiverLogEvent event;
            event.card = card;
            event.code = event::kReconnect;
            event.pid = target.workerPid;
            event.errorCode = "worker-exited";
            event.note = "restarting after exit code " + std::to_string(exitCode) +
                           " log=" + target.logPath.toStdString();
            qWarning("%s", formatReceiverLogLine(event).c_str());
        }
        transition(card, ReceiveCardState::Starting,
                   QStringLiteral("worker exited (code %1); restarting").arg(exitCode));
        startProcess(card);
        return;
    }

    failCard(card, QStringLiteral("worker exited again within 60 s (code %1)").arg(exitCode));
}

void ReceiverSupervisor::deactivate(int card)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return;
    }
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    if (target.stopping || (target.state == ReceiveCardState::Stopped && !workerRunning(card))) {
        // Idempotent: a second Stop while the first is still in flight must not send another Stop,
        // restack the state or log the stop line twice.
        return;
    }

    target.stopping = true;
    target.stopAttempt = target.attempt;

    if (workerRunning(card)) {
        WorkerCommand stop;
        stop.kind = WorkerCommandKind::Stop;
        writeCommand(card, stop);
        if (target.stopGrace != nullptr) {
            target.stopGrace->start();
        }
    }

    {
        ReceiverLogEvent event;
        event.card = card;
        event.code = event::kStop;
        event.pid = target.workerPid;
        event.note = "log=" + target.logPath.toStdString();
        qInfo("%s", formatReceiverLogLine(event).c_str());
    }
    // The process is still exiting; the pid must not survive the card as a name for whatever the OS
    // hands that number to next.
    target.workerPid = 0;
    transition(card, ReceiveCardState::Stopped, QString());
    // No clear-frame hook here: on a user stop the worker publishes the final clear frame itself
    // before exiting. Two owners would risk a late frame landing after the sender was released.
}

}  // namespace versus::receiver
