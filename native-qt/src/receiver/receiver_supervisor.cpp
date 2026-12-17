#include "versus/receiver/receiver_supervisor.h"

#include "versus/receiver/receiver_diagnostics.h"
#include "versus/receiver/receiver_log.h"


#include <QDateTime>
#include <QDebug>
#include <QElapsedTimer>
#include <QProcess>

#include <algorithm>
#include <limits>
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

namespace {

// The protocol ceiling for the operator buffer, and the range the supervisor will ever send. The worker
// and the pipeline clamp too, but a value outside this range is not a request to clamp: the worker
// protocol refuses it (decodeWorkerCommand), so sending one would make applyBuffer() a silent no-op.
constexpr int kMaxBufferMs = 250;
constexpr int kMinVolume = 0;
constexpr int kMaxVolume = 100;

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
    // Test seam: leave the worker's stdout unread until handleFinished drains it.
    bool stdoutDeferred = false;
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
    // In-process viewer reconnect attempts accumulated across this card's worker processes. The
    // current worker reports a cumulative count since its own start; reportedViewerReconnects is
    // that count as last observed, reset when a replacement worker process starts.
    std::uint64_t totalViewerReconnects = 0;
    std::uint64_t reportedViewerReconnects = 0;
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
    // Test seam: the worker is left out of the job object, as a failed assignment would leave it.
    bool skipJobAssignmentForTesting = false;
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
    // Detach all outgoing signals and child-process signals before waiting for workers to exit:
    // ReceiveTab owns this supervisor via unique_ptr and its destructor has already run, so a
    // synchronous QProcess::finished/readyRead inside waitForFinished() would otherwise call into
    // a partially destroyed UI owner (0xC0000005 on shutdown).
    QObject::disconnect(this, nullptr, nullptr, nullptr);

    // Every card is stopping before the job handle closes. The job kill delivers finished() while
    // the card still looks Live, and a Live card would be read as an unexpected exit and restarted
    // inside the destructor - the new child is outside the (about to close) job and outlives us.
    // Record which cards were already stopping before marking every card as stopping so the
    // destructor only waits for workers that were already told to stop, sharing one bounded
    // deadline instead of stalling kStopGraceMs per live card.
    std::vector<Card *> alreadyStopping;
    alreadyStopping.reserve(d_->cards.size());
    for (auto &card : d_->cards) {
        if (card->process != nullptr) {
            card->process->disconnect(this);
        }
        if (card->stopping) {
            alreadyStopping.push_back(card.get());
        }
        if (card->stopGrace != nullptr) {
            card->stopGrace->stop();
        }
        card->stopping = true;
        card->stopAttempt = card->attempt;
    }

    // Give workers that were already stopping their clear hold before the job handle closes,
    // bounded by a single shared kStopGraceMs deadline across all stopping cards.
    QElapsedTimer stopDeadline;
    stopDeadline.start();
    for (Card *card : alreadyStopping) {
        if (card->process == nullptr || card->process->state() == QProcess::NotRunning) {
            continue;
        }
        const qint64 remaining = static_cast<qint64>(kStopGraceMs) - stopDeadline.elapsed();
        if (remaining <= 0) {
            break;
        }
        card->process->waitForFinished(static_cast<int>(remaining));
    }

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
        if (!hadJobObject || !card->inJob) {
            // No job handle covered this worker - either none existed, or CreateJobObjectW worked and
            // AssignProcessToJobObject/OpenProcess failed for this card - so closing the handle cannot
            // reach it. The only way to stop the child is to ask this QProcess to kill it.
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
    // Clamp numeric fields to the worker protocol contract so a hand-edited setting cannot cause
    // the worker to refuse Start, SetAudio, or SetBuffer.
    card->config.volume = std::clamp(card->config.volume, 0, 100);
    card->config.bufferMs = std::clamp(card->config.bufferMs, 0, kMaxBufferMs);
    card->config.splitFraction = std::clamp(card->config.splitFraction, 0.40, 0.60);
    card->config.alphaGain = std::clamp(card->config.alphaGain, 0.0, 4.0);
    card->config.alphaLift = std::clamp(card->config.alphaLift, -1.0, 1.0);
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

bool ReceiverSupervisor::updateCardConfig(int card, const ReceiveCardConfig &config)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return false;
    }
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    target.config = config;
    target.config.volume = std::clamp(target.config.volume, 0, 100);
    target.config.bufferMs = std::clamp(target.config.bufferMs, 0, kMaxBufferMs);
    target.config.splitFraction = std::clamp(target.config.splitFraction, 0.40, 0.60);
    target.config.alphaGain = std::clamp(target.config.alphaGain, 0.0, 4.0);
    target.config.alphaLift = std::clamp(target.config.alphaLift, -1.0, 1.0);
    target.redactedUrl =
        redactUrl(config.redactedUrl.empty() ? config.streamId : config.redactedUrl);
    target.senderName = config.senderName;
    return true;
}

void ReceiverSupervisor::setClearFrameHook(std::function<void(int)> hook)
{
    d_->clearFrameHook = std::move(hook);
}

void ReceiverSupervisor::skipJobAssignmentForTesting(bool skip)
{
    // Not a flag on inJob: the assignment itself is skipped, so the job handle genuinely cannot reach
    // the worker and the destructor's own kill is the only thing that can stop it.
    d_->skipJobAssignmentForTesting = skip;
}

void ReceiverSupervisor::setStdoutDeferredForTesting(int card, bool deferred)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return;
    }
    d_->cards[static_cast<std::size_t>(card)]->stdoutDeferred = deferred;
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
            case ReceiveCardState::Reconnecting:
                entry.state = "reconnecting";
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
        // Worker-process restarts plus in-process viewer reconnect attempts from every worker this
        // card has run. Saturate at int because the diagnostics field is an int.
        const std::uint64_t reconnects =
            static_cast<std::uint64_t>(card.totalRestarts) + card.totalViewerReconnects;
        entry.reconnects =
            reconnects > static_cast<std::uint64_t>(std::numeric_limits<int>::max())
                ? std::numeric_limits<int>::max()
                : static_cast<int>(reconnects);
        // The stats the worker last reported, not zeros: a diagnostics bundle is the only view a
        // remote tester has, and "0 fps, 0 kbps" reads as a dead stream rather than an unknown one.
        if (card.lastStats.has_value()) {
            entry.fps = card.lastStats->fps;
            entry.bitrateKbps = card.lastStats->bitrateKbps;
            entry.bufferMs = card.lastStats->bufferMs;
            // The codec/decoder/geometry the worker reported. Left empty/zero when the worker has not
            // decoded yet (or the card is stopped), which the diagnostics show as unknown.
            entry.codec = card.lastStats->codec;
            entry.decoderBackend = card.lastStats->decoderBackend;
            entry.codedWidth = card.lastStats->codedWidth;
            entry.codedHeight = card.lastStats->codedHeight;
            entry.displayWidth = card.lastStats->displayWidth;
            entry.displayHeight = card.lastStats->displayHeight;
            entry.decodeMs = card.lastStats->decodeMs;
            entry.avOffsetMs = card.lastStats->avOffsetMs;
            entry.rttMs = card.lastStats->rttMs;
            // late_drops used to be published as a permanent 0: the field existed, the worker counted
            // it, and the wiring stopped one line short. A bundle that says "0 late drops" while the
            // worker reports thousands is worse than no field at all.
            const std::uint64_t dropped = card.lastStats->framesDropped;
            entry.lateDrops =
                dropped > static_cast<std::uint64_t>(std::numeric_limits<int>::max())
                    ? std::numeric_limits<int>::max()
                    : static_cast<int>(dropped);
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
    target.config.volume = std::clamp(volume, kMinVolume, kMaxVolume);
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
    const int clamped = std::clamp(bufferMs, 0, kMaxBufferMs);
    target.config.bufferMs = clamped;
    if (workerRunning(card)) {
        WorkerCommand buffer;
        buffer.kind = WorkerCommandKind::SetBuffer;
        buffer.bufferMs = clamped;
        writeCommand(card, buffer);
    }
}
void ReceiverSupervisor::applyUnpack(int card, double splitFraction, bool limitedRange, double alphaGain,
                                    double alphaLift)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return;
    }
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    // Clamped at the producer: the decoder refuses anything outside these bands, so a supervisor that
    // forwarded a raw spinbox value could make the command vanish silently.
    target.config.splitFraction = std::clamp(splitFraction, 0.40, 0.60);
    target.config.limitedRange = limitedRange;
    target.config.alphaGain = std::clamp(alphaGain, 0.0, 4.0);
    target.config.alphaLift = std::clamp(alphaLift, -1.0, 1.0);
    if (workerRunning(card)) {
        WorkerCommand unpack;
        unpack.kind = WorkerCommandKind::SetUnpack;
        unpack.splitFraction = target.config.splitFraction;
        unpack.limitedRange = target.config.limitedRange;
        unpack.alphaGain = target.config.alphaGain;
        unpack.alphaLift = target.config.alphaLift;
        writeCommand(card, unpack);
    }
}

void ReceiverSupervisor::applySenderPacksSbs(int card, bool senderPacksSbs)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return;
    }
    // The live session keeps the layout openVideoPath() fixed; only a restart reads this again. The
    // stored config still has to carry it, or a supervisor restart would fall back to opaque.
    d_->cards[static_cast<std::size_t>(card)]->config.senderPacksSbs = senderPacksSbs;
}

ReceiveCardConfig ReceiverSupervisor::cardConfig(int card) const
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return {};
    }
    return d_->cards[static_cast<std::size_t>(card)]->config;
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
    // A card that is stopping still reads Live until the worker has finished its clear hold, so the
    // guard has to look at `stopping` first: without that, a stop-then-start would be ignored and the
    // card would sit Live with no worker.
    if (!target.stopping &&
        (target.state == ReceiveCardState::Starting || target.state == ReceiveCardState::Live ||
         target.state == ReceiveCardState::Reconnecting)) {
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
    // A replacement worker starts its in-process reconnect count at zero; earlier processes'
    // attempts stay accumulated in totalViewerReconnects.
    target.reportedViewerReconnects = 0;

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
        // One bounded wait, and the number in the failure text below is the time this card
        // actually waited. It used to be two waits (2000 ms then a 5000 ms loop) reported as
        // "5000 ms", so a wedged worker could hold the GUI thread for seven seconds while the
        // log claimed five. The simulation does not wait at all: nothing to wait for.
        if (!d_->reapSurvivesKill) {
            process->waitForFinished(kReapBoundMs);
        }
        if (process->state() != QProcess::NotRunning || d_->reapSurvivesKill) {
            // Still running after the bound: the worker is wedged past saving. Fail the card
            // with a named reason and return - calling start() now would run a second process
            // behind a live one, and the old one's stdout would be read as the new attempt's.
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
    start.card = card;
    start.streamId = target.config.streamId;
    start.room = target.config.room;
    start.password = target.config.password;
    start.passwordDisabled = target.config.passwordDisabled;
    start.salt = target.config.salt;
    start.senderName = target.config.senderName;
    start.audioDeviceId = target.config.audioDeviceId;
    start.volume = target.config.volume;
    start.mute = target.config.mute;
    start.bufferMs = target.config.bufferMs;
    start.wss = target.config.wss;
    start.logPath = target.logPath.toStdString();
    start.splitFraction = target.config.splitFraction;
    start.limitedRange = target.config.limitedRange;
    start.alphaGain = target.config.alphaGain;
    start.alphaLift = target.config.alphaLift;
    start.senderPacksSbs = target.config.senderPacksSbs;
    start.allowedVideoCodecs = target.config.allowedVideoCodecs;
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
    if (d_->jobObject == nullptr || d_->skipJobAssignmentForTesting) {
        // A skipped assignment leaves inJob false without lying about it: the worker really is outside
        // the job, which is the state a failed AssignProcessToJobObject/OpenProcess produces, and the
        // destructor's own kill is then the only thing that can stop it.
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

void ReceiverSupervisor::handleStdout(int card, bool drainingAfterExit)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return;
    }
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    if (target.process == nullptr) {
        return;
    }
    if (target.stdoutDeferred && !drainingAfterExit) {
        // The test seam holds the read back so the bytes are still queued when finished() arrives.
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
        // The line's own length, not the offset of its newline: a trailing CR belongs to the
        // delimiter, so a line of exactly the cap used to be dropped for arriving with CRLF. Same
        // arithmetic as handleStderr.
        const bool hasCarriageReturn = newline > 0 && target.stdoutBuffer.at(newline - 1) == '\r';
        const int lineBytes = newline - (hasCarriageReturn ? 1 : 0);
        if (lineBytes > kMaxStdoutBufferBytes) {
            target.droppedStdoutBytes += newline + 1;
            target.stdoutBuffer.remove(0, newline + 1);
            qWarning("[Receiver] card %d: dropped a %d-byte stdout line", card, lineBytes);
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
                           (event->state == "starting" || event->state == "live" ||
                            event->state == "reconnecting")) {
                    // The card is leaving: a worker that claims to be starting or live on its way
                    // out must not put it back into a running state the user did not ask for.
                    qWarning("[Receiver] card %d: state '%s' ignored while stopping", card,
                             event->state.c_str());
                } else if (event->state == "starting") {
                    transition(card, ReceiveCardState::Starting, detail);
                } else if (event->state == "live") {
                    transition(card, ReceiveCardState::Live, detail);
                } else if (event->state == "reconnecting") {
                    transition(card, ReceiveCardState::Reconnecting, detail);
                } else if (event->state == "stopped" && target.stopping) {
                    // The worker says it is done: its clear hold is over. The card may say Stopped now,
                    // but the pid only goes when the process is actually gone (handleFinished), so a
                    // reader never sees Stopped naming a live pid - or a cleared pid before the exit.
                    transition(card, ReceiveCardState::Stopped, QString());
                    if (!workerRunning(card)) {
                        target.workerPid = 0;
                    }
                } else {
                    // Unknown or unsolicited: visible in the log, never silently dropped, and the
                    // card keeps the state its own lifecycle gave it.
                    qWarning("[Receiver] card %d: worker reported state '%s' (detail '%s')",
                             card, event->state.c_str(), event->detail.c_str());
                }
                break;
            }
            case WorkerEventKind::Stats:
                // The worker's count is cumulative since its own process started; fold the delta
                // into the card total so a worker respawn does not hide earlier in-process
                // reconnect attempts. A lower count means a new worker generation.
                if (event->stats.viewerReconnectAttempts >= target.reportedViewerReconnects) {
                    target.totalViewerReconnects += event->stats.viewerReconnectAttempts -
                                                    target.reportedViewerReconnects;
                } else {
                    target.totalViewerReconnects += event->stats.viewerReconnectAttempts;
                }
                target.reportedViewerReconnects = event->stats.viewerReconnectAttempts;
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
    // Record Failed before killing so a synchronous finished() inside waitForFinished() sees the
    // terminal state and does not trigger a restart, but defer emitting cardStateChanged until
    // the worker is reaped, workerPid is zeroed, and clearFrameHook has run.
    target.state = ReceiveCardState::Failed;
    target.detail = detail;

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
    emit cardStateChanged(card, ReceiveCardState::Failed, detail);
}

void ReceiverSupervisor::handleFinished(int card, int exitCode)
{
    if (card < 0 || card >= static_cast<int>(d_->cards.size())) {
        return;
    }
    Card &target = *d_->cards[static_cast<std::size_t>(card)];
    // Windows can deliver finished() before readyReadStandardOutput: a worker that reports "failed"
    // and exits at once would then be classified from a stale state as an unexpected crash, restarted,
    // and its real reason overwritten by the crash-loop text. Drain first, decide second.
    handleStdout(card, true);
    handleStderr(card);
    // The process is gone on every path through here, so the pid goes with it before any branch
    // decides what the card becomes - a stale number would name whatever the OS recycles it to.
    // The one reader that still needs it is the reconnect line below, which names the process that
    // exited: clearing first left that log saying pid=0.
    const std::uint64_t exitedPid = target.workerPid;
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

    const qint64 now = monotonicMs();
    if (target.restartCount == 0 || now - target.firstUnexpectedExitMs > kRestartWindowMs) {
        target.restartCount = 1;
        target.firstUnexpectedExitMs = now;
        ++target.totalRestarts;
        {
            ReceiverLogEvent event;
            event.card = card;
            event.code = event::kReconnect;
            event.pid = exitedPid;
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
    if (target.stopping || target.state == ReceiveCardState::Failed ||
        (target.state == ReceiveCardState::Stopped && !workerRunning(card))) {
        // Idempotent: a second Stop while the first is still in flight must not send another Stop,
        // restack the state or log the stop line twice. Failed is terminal too: failCard already
        // killed the worker and chose that state, and letting a later Stop rewrite it as Stopped
        // erased the named failure the card exists to report (and logged a stop nobody asked for).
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
    // The card becomes Stopped when the worker is actually gone, not when Stop was sent. The worker
    // holds its Spout sender for the 1000 ms clear frame before exiting; reporting Stopped (and
    // clearing the pid) here would let a caller that exits on that signal tear the job object down and
    // kill the worker mid-clear, which is exactly the transparent frame the stop exists to publish.
    // handleFinished() performs the transition and clears the pid.
    if (!workerRunning(card)) {
        target.stopping = false;
        target.workerPid = 0;
        transition(card, ReceiveCardState::Stopped, QString());
    }
    // No clear-frame hook here: on a user stop the worker publishes the final clear frame itself
    // before exiting. Two owners would risk a late frame landing after the sender was released.
}

}  // namespace versus::receiver
