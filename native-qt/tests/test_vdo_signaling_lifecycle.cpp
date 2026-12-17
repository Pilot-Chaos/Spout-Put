#include <QCoreApplication>
#include <QProcess>
#include <QTemporaryDir>
#include <QStringList>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <sstream>
#include <thread>
#include <vector>

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/spdlog.h>

#include "signaling_lifecycle/fake_websocket_control.h"
#include "versus/diagnostics/utf8_paths.h"
#include "versus/signaling/vdo_signaling.h"

namespace versus::signaling {

// Defined in vdo_signaling.cpp. It runs a hook from inside the payload parse, i.e. after the credential
// snapshot was taken, which is the one point where the snapshot and unlocked field reads differ. The
// gate compiles that source directly instead of exposing a test header.
void setParseCredentialHookForTesting(std::function<void()> hook);

}  // namespace versus::signaling

namespace {

using namespace std::chrono_literals;
using versus::signaling::VdoSignaling;

constexpr const char *kAlertMessage = R"({"alert":"lifecycle-probe"})";

template <typename Predicate>
bool waitUntil(Predicate &&predicate, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return predicate();
}

int failScenario(const std::string &scenario, const std::string &reason) {
    std::cout << "SCENARIO_FAIL:" << scenario << ":" << reason << std::endl;
    rtc::signaling_lifecycle_test::joinCallbacks();
    return 2;
}

int passScenario(const std::string &scenario) {
    std::cout << "SCENARIO_PASS:" << scenario << std::endl;
    return 0;
}

int runSameThreadDisconnect() {
    const std::string scenario = "same-thread-disconnect";
    rtc::signaling_lifecycle_test::reset();
    std::atomic<bool> callbackEntered{false};
    std::atomic<bool> disconnectReturned{false};

    {
        VdoSignaling signaling;
        if (!signaling.connect("ws://lifecycle.test/initial")) {
            return failScenario(scenario, "initial-connect-failed");
        }
        signaling.onAlert([&](const std::string &) {
            callbackEntered.store(true, std::memory_order_release);
            std::cout << "LIFECYCLE_BRANCH:same-thread:callback-entered" << std::endl;
            signaling.disconnect();
            disconnectReturned.store(true, std::memory_order_release);
            std::cout << "LIFECYCLE_BRANCH:same-thread:disconnect-returned" << std::endl;
        });

        if (!rtc::signaling_lifecycle_test::emitTextOnLatest(kAlertMessage) ||
            !waitUntil(
                [&]() { return disconnectReturned.load(std::memory_order_acquire); },
                1500ms)) {
            return failScenario(scenario, "callback-did-not-return");
        }
        rtc::signaling_lifecycle_test::joinCallbacks();
        if (!callbackEntered.load(std::memory_order_acquire) || signaling.isConnected()) {
            return failScenario(scenario, "post-disconnect-state-invalid");
        }
    }

    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}

int runCrossThreadReconnect() {
    const std::string scenario = "cross-thread-reconnect";
    rtc::signaling_lifecycle_test::reset();

    std::atomic<bool> callbackEntered{false};
    std::atomic<bool> callbackExited{false};
    std::atomic<bool> disconnectReturned{false};
    std::atomic<bool> logicalDisconnectObserved{false};
    std::atomic<bool> firstReconnectResult{true};
    std::mutex completionMutex;
    std::condition_variable completionCv;
    bool reconnectComplete = false;
    std::thread reconnectThread;

    {
        VdoSignaling signaling;
        if (!signaling.connect("ws://lifecycle.test/initial")) {
            return failScenario(scenario, "initial-connect-failed");
        }

        signaling.onAlert([&](const std::string &) {
            reconnectThread = std::thread([&]() {
                std::cout << "LIFECYCLE_BRANCH:cross-thread:reconnect-started" << std::endl;
                signaling.disconnect();
                disconnectReturned.store(true, std::memory_order_release);
                std::cout << "LIFECYCLE_BRANCH:cross-thread:disconnect-returned" << std::endl;
                const bool logicallyDisconnected =
                    !signaling.isConnected() &&
                    !rtc::signaling_lifecycle_test::socketIsOpen(0);
                logicalDisconnectObserved.store(
                    logicallyDisconnected,
                    std::memory_order_release);
                std::cout << "LIFECYCLE_BRANCH:cross-thread:logical-disconnect="
                          << (logicallyDisconnected ? "true" : "false") << std::endl;
                firstReconnectResult.store(
                    signaling.connect("ws://lifecycle.test/reconnect-during-callback"),
                    std::memory_order_release);
                {
                    std::lock_guard<std::mutex> lock(completionMutex);
                    reconnectComplete = true;
                }
                completionCv.notify_all();
            });

            callbackEntered.store(true, std::memory_order_release);
            std::cout << "LIFECYCLE_BRANCH:cross-thread:callback-entered" << std::endl;
            std::unique_lock<std::mutex> lock(completionMutex);
            completionCv.wait(lock, [&]() { return reconnectComplete; });
            callbackExited.store(true, std::memory_order_release);
            std::cout << "LIFECYCLE_BRANCH:cross-thread:callback-exited" << std::endl;
        });

        if (!rtc::signaling_lifecycle_test::emitTextOnLatest(kAlertMessage) ||
            !waitUntil(
                [&]() { return callbackEntered.load(std::memory_order_acquire); },
                1500ms)) {
            return failScenario(scenario, "callback-did-not-enter");
        }

        if (!waitUntil(
                [&]() { return callbackExited.load(std::memory_order_acquire); },
                1500ms)) {
            std::cout << "LIFECYCLE_BRANCH:cross-thread:cycle-observed" << std::endl;
            // The supervisor owns the bound and reaps this expendable child.
            for (;;) {
                std::this_thread::sleep_for(1s);
            }
        }

        rtc::signaling_lifecycle_test::joinCallbacks();
        if (reconnectThread.joinable()) {
            reconnectThread.join();
        }
        if (!disconnectReturned.load(std::memory_order_acquire)) {
            return failScenario(scenario, "disconnect-did-not-return");
        }
        if (!logicalDisconnectObserved.load(std::memory_order_acquire)) {
            return failScenario(scenario, "disconnect-left-transport-active");
        }
        if (firstReconnectResult.load(std::memory_order_acquire)) {
            return failScenario(scenario, "reconnect-did-not-fail-fast");
        }

        signaling.onAlert(VdoSignaling::AlertCallback{});
        const bool externalReconnect =
            signaling.connect("ws://lifecycle.test/external-reconnect");
        std::cout << "LIFECYCLE_BRANCH:cross-thread:external-reconnect="
                  << (externalReconnect ? "true" : "false") << std::endl;
        if (!externalReconnect) {
            return failScenario(scenario, "external-reconnect-failed");
        }
        signaling.disconnect();
    }

    rtc::signaling_lifecycle_test::joinCallbacks();
    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}

int runPreAdmissionDestruction() {
    const std::string scenario = "pre-admission-destruction-waits";
    rtc::signaling_lifecycle_test::reset();

    auto signaling = std::make_unique<VdoSignaling>();
    if (!signaling->connect("ws://lifecycle.test/initial")) {
        return failScenario(scenario, "initial-connect-failed");
    }

    std::atomic<int> alertCallbacks{0};
    std::atomic<bool> destructionReturned{false};
    signaling->onAlert([&](const std::string &) {
        alertCallbacks.fetch_add(1, std::memory_order_acq_rel);
    });

    rtc::signaling_lifecycle_test::holdNextTextBeforeDispatch();
    if (!rtc::signaling_lifecycle_test::emitTextOnLatest(kAlertMessage) ||
        !rtc::signaling_lifecycle_test::waitForHeldText(1500)) {
        rtc::signaling_lifecycle_test::releaseHeldText();
        return failScenario(scenario, "transport-callback-did-not-hold");
    }
    std::cout << "LIFECYCLE_BRANCH:pre-admission:transport-callback-held" << std::endl;

    std::thread destroyer([&]() {
        signaling.reset();
        destructionReturned.store(true, std::memory_order_release);
        std::cout << "LIFECYCLE_BRANCH:pre-admission:destruction-returned" << std::endl;
    });

    std::this_thread::sleep_for(100ms);
    const bool returnedWhileHeld = destructionReturned.load(std::memory_order_acquire);
    rtc::signaling_lifecycle_test::releaseHeldText();
    rtc::signaling_lifecycle_test::joinCallbacks();
    destroyer.join();

    if (returnedWhileHeld || !destructionReturned.load(std::memory_order_acquire)) {
        rtc::signaling_lifecycle_test::reset();
        return failScenario(scenario, "destruction-did-not-wait-before-admission");
    }
    if (alertCallbacks.load(std::memory_order_acquire) != 0) {
        rtc::signaling_lifecycle_test::reset();
        return failScenario(scenario, "stale-user-callback-was-admitted");
    }

    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}

int runExternalDestruction() {
    const std::string scenario = "external-destruction-waits";
    rtc::signaling_lifecycle_test::reset();

    auto signaling = std::make_unique<VdoSignaling>();
    if (!signaling->connect("ws://lifecycle.test/initial")) {
        return failScenario(scenario, "initial-connect-failed");
    }

    std::mutex callbackMutex;
    std::condition_variable callbackCv;
    bool callbackEntered = false;
    bool releaseCallback = false;
    std::atomic<bool> destructionReturned{false};

    signaling->onAlert([&](const std::string &) {
        std::unique_lock<std::mutex> lock(callbackMutex);
        callbackEntered = true;
        std::cout << "LIFECYCLE_BRANCH:destruction:callback-entered" << std::endl;
        callbackCv.notify_all();
        callbackCv.wait(lock, [&]() { return releaseCallback; });
        std::cout << "LIFECYCLE_BRANCH:destruction:callback-released" << std::endl;
    });

    if (!rtc::signaling_lifecycle_test::emitTextOnLatest(kAlertMessage)) {
        return failScenario(scenario, "message-not-delivered");
    }
    {
        std::unique_lock<std::mutex> lock(callbackMutex);
        if (!callbackCv.wait_for(lock, 1500ms, [&]() { return callbackEntered; })) {
            return failScenario(scenario, "callback-did-not-enter");
        }
    }

    std::thread destroyer([&]() {
        signaling.reset();
        destructionReturned.store(true, std::memory_order_release);
        std::cout << "LIFECYCLE_BRANCH:destruction:returned" << std::endl;
    });

    std::this_thread::sleep_for(100ms);
    const bool returnedWhileHeld = destructionReturned.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(callbackMutex);
        releaseCallback = true;
    }
    callbackCv.notify_all();
    rtc::signaling_lifecycle_test::joinCallbacks();
    destroyer.join();

    if (returnedWhileHeld || !destructionReturned.load(std::memory_order_acquire)) {
        rtc::signaling_lifecycle_test::reset();
        return failScenario(scenario, "destruction-did-not-wait-for-callback");
    }

    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}

int runOldSocketIsolation() {
    const std::string scenario = "old-socket-isolation";
    rtc::signaling_lifecycle_test::reset();
    std::atomic<int> disconnectedCallbacks{0};

    {
        VdoSignaling signaling;
        signaling.onDisconnected([&]() {
            disconnectedCallbacks.fetch_add(1, std::memory_order_acq_rel);
        });
        if (!signaling.connect("ws://lifecycle.test/first")) {
            return failScenario(scenario, "first-connect-failed");
        }
        if (rtc::signaling_lifecycle_test::socketCount() != 1) {
            return failScenario(scenario, "first-socket-not-created");
        }

        signaling.disconnect();
        if (!signaling.connect("ws://lifecycle.test/second")) {
            return failScenario(scenario, "second-connect-failed");
        }
        if (rtc::signaling_lifecycle_test::socketCount() != 2 ||
            !rtc::signaling_lifecycle_test::latestSocketIsOpen()) {
            return failScenario(scenario, "replacement-socket-not-current");
        }

        if (!rtc::signaling_lifecycle_test::emitClosed(0)) {
            return failScenario(scenario, "old-close-not-delivered");
        }
        rtc::signaling_lifecycle_test::joinCallbacks();
        if (!signaling.isConnected() ||
            disconnectedCallbacks.load(std::memory_order_acquire) != 0) {
            return failScenario(scenario, "old-callback-mutated-current-state");
        }
        std::cout << "LIFECYCLE_BRANCH:old-socket:ignored" << std::endl;
        signaling.disconnect();
    }

    rtc::signaling_lifecycle_test::joinCallbacks();
    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}

// A pending viewer play belongs to the socket it was sent on. After a reconnect, asking for the
// same stream again must reach the new socket instead of being suppressed as a duplicate of a play
// the old socket carried.
int runViewerPendingReset() {
    const std::string scenario = "viewer-pending-reset";
    rtc::signaling_lifecycle_test::reset();

    VdoSignaling signaling;
    signaling.disableEncryption();
    if (!signaling.connect("ws://lifecycle.test/viewer-one")) {
        return failScenario(scenario, "first-connect-failed");
    }
    if (!signaling.requestStream("guest7")) {
        return failScenario(scenario, "first-play-not-sent");
    }
    const std::size_t firstSocketPlays = rtc::signaling_lifecycle_test::sentMessageCount();
    const std::string firstPending = signaling.pendingViewerStreamId();
    if (firstPending.empty()) {
        return failScenario(scenario, "first-play-not-recorded");
    }

    signaling.disconnect();
    if (!signaling.pendingViewerStreamId().empty()) {
        return failScenario(scenario, "pending-survived-disconnect");
    }

    if (!signaling.connect("ws://lifecycle.test/viewer-two")) {
        return failScenario(scenario, "second-connect-failed");
    }
    if (!signaling.requestStream("guest7")) {
        return failScenario(scenario, "second-play-not-sent");
    }
    if (signaling.pendingViewerStreamId() != firstPending) {
        return failScenario(scenario, "second-play-not-recorded");
    }
    // One play per socket. sentMessageCount() reports the latest socket only, so the check is one
    // play on this socket and one on the previous one - two plays total, never one suppressed.
    const std::size_t playsOnSecondSocket = rtc::signaling_lifecycle_test::sentMessageCount();
    if (playsOnSecondSocket != 1) {
        return failScenario(scenario, "second-socket-did-not-carry-one-play");
    }
    const std::size_t playsTotal = firstSocketPlays + playsOnSecondSocket;
    if (playsTotal != 2) {
        return failScenario(scenario, "expected-two-plays-one-per-socket");
    }
    // A repeat on the same socket is the duplicate case and must not send a third.
    if (!signaling.requestStream("guest7")) {
        return failScenario(scenario, "repeat-play-reported-failure");
    }
    if (rtc::signaling_lifecycle_test::sentMessageCount() != playsOnSecondSocket) {
        return failScenario(scenario, "duplicate-play-was-sent");
    }
    std::cout << "LIFECYCLE_BRANCH:viewer-pending:resent-on-new-socket" << std::endl;

    // joinRoom is the other way a play goes stale: the room change lands on a new socket, so the
    // pending play from the old one must not suppress the next requestStream.
    versus::signaling::RoomConfig room;
    room.room = "lifecycle-room";
    room.encryptionDisabled = true;
    signaling.joinRoom(room);
    if (!signaling.pendingViewerStreamId().empty()) {
        return failScenario(scenario, "pending-survived-joinroom");
    }
    std::cout << "LIFECYCLE_BRANCH:viewer-pending:cleared-by-joinroom" << std::endl;
    signaling.disconnect();
    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}

// A socket closing must forget the pending play: the play belonged to that socket, and a reused
// target would otherwise suppress the next request for the same stream.
int runViewerSocketCloseClears() {
    const std::string scenario = "viewer-socket-close-clears";
    rtc::signaling_lifecycle_test::reset();

    VdoSignaling signaling;
    signaling.disableEncryption();
    if (!signaling.connect("ws://lifecycle.test/viewer-close")) {
        return failScenario(scenario, "connect-failed");
    }
    if (!signaling.requestStream("guest7")) {
        return failScenario(scenario, "play-not-sent");
    }
    if (signaling.pendingViewerStreamId().empty()) {
        return failScenario(scenario, "play-not-recorded");
    }
    if (!rtc::signaling_lifecycle_test::emitClosed(0)) {
        return failScenario(scenario, "close-not-delivered");
    }
    if (!waitUntil([&]() { return signaling.pendingViewerStreamId().empty(); }, 2s)) {
        return failScenario(scenario, "pending-survived-socket-close");
    }
    std::cout << "LIFECYCLE_BRANCH:viewer-close:cleared-on-close" << std::endl;
    signaling.disconnect();
    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}

// The play id is derived from the password and salt, so the full id is a stream secret. The log
// must name the stream without printing the salted id, and the check has to run against the real
// log line, not a mock.
int runViewerLogMask() {
    const std::string scenario = "viewer-log-mask";
    rtc::signaling_lifecycle_test::reset();

    QTemporaryDir logDir;
    if (!logDir.isValid()) {
        return failScenario(scenario, "temp-log-dir-unavailable");
    }
    const std::string logPath = (logDir.path() + QStringLiteral("/signaling.log")).toStdString();
    // spdlog opens its sinks with spdlog::filename_t, which is a wide string in this project
    // (SPDLOG_WCHAR_FILENAMES), so the path goes through the same UTF-8 boundary the product uses.
    auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(
        versus::diagnostics::spdlogFilename(logPath), true);
    auto capture = std::make_shared<spdlog::logger>("lifecycle-capture", sink);
    auto previous = spdlog::default_logger();
    spdlog::set_default_logger(capture);

    VdoSignaling signaling;
    signaling.setPassword("hunter2");
    if (!signaling.connect("ws://lifecycle.test/viewer-log")) {
        spdlog::set_default_logger(previous);
        return failScenario(scenario, "connect-failed");
    }
    const std::string saltedId = signaling.plannedPlayStreamId("guest7");
    if (saltedId.size() <= std::string("guest7").size()) {
        spdlog::set_default_logger(previous);
        return failScenario(scenario, "play-id-not-salted");
    }
    if (!signaling.requestStream("guest7")) {
        spdlog::set_default_logger(previous);
        return failScenario(scenario, "play-not-sent");
    }
    spdlog::default_logger()->flush();
    spdlog::set_default_logger(previous);

    std::ifstream logFile(logPath);
    const std::string logged((std::istreambuf_iterator<char>(logFile)), std::istreambuf_iterator<char>());
    if (logged.find("guest7") == std::string::npos) {
        return failScenario(scenario, "stream-not-named-in-log");
    }
    if (logged.find(saltedId) != std::string::npos) {
        return failScenario(scenario, "salted-play-id-leaked");
    }
    std::cout << "LIFECYCLE_BRANCH:viewer-log:masked (salted id absent)" << std::endl;
    signaling.disconnect();
    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}

// requestStream and disconnect touch the pending target from two threads; the credentials mutex has
// to make that safe, and the target must not survive the close.
int runViewerConcurrentClose() {
    const std::string scenario = "viewer-concurrent-close";
    rtc::signaling_lifecycle_test::reset();

    VdoSignaling signaling;
    signaling.disableEncryption();
    if (!signaling.connect("ws://lifecycle.test/viewer-race")) {
        return failScenario(scenario, "connect-failed");
    }
    std::atomic<bool> stop{false};
    std::thread churn([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            signaling.requestStream("guest7");
            signaling.pendingViewerStreamId();
        }
    });
    std::this_thread::sleep_for(20ms);
    signaling.disconnect();
    stop.store(true, std::memory_order_relaxed);
    churn.join();

    if (!signaling.pendingViewerStreamId().empty()) {
        return failScenario(scenario, "pending-survived-concurrent-close");
    }
    std::cout << "LIFECYCLE_BRANCH:viewer-concurrent:cleared" << std::endl;
    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}
int runSendSuccessControl() {
    const std::string scenario = "send-success-control";
    rtc::signaling_lifecycle_test::reset();

    VdoSignaling signaling;
    signaling.disableEncryption();
    if (!signaling.connect("ws://lifecycle.test/send-success")) {
        return failScenario(scenario, "connect-failed");
    }
    const versus::signaling::SignalOffer offer{
        "viewer-success",
        "v=0\r\n",
        "session-success",
        "stream-success",
    };
    if (!signaling.publish("stream-success", "") || !signaling.sendOffer(offer)) {
        return failScenario(scenario, "successful-send-reported-failure");
    }
    if (rtc::signaling_lifecycle_test::sentMessageCount() != 2) {
        return failScenario(scenario, "successful-send-was-not-recorded");
    }

    signaling.disconnect();
    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}

int runSendFalseReportsFailure() {
    const std::string scenario = "send-false-reports-failure";
    rtc::signaling_lifecycle_test::reset();

    VdoSignaling signaling;
    if (!signaling.connect("ws://lifecycle.test/send-false")) {
        return failScenario(scenario, "connect-failed");
    }
    rtc::signaling_lifecycle_test::failNextSend();
    bool published = true;
    try {
        published = signaling.publish("stream-false", "");
    } catch (...) {
        return failScenario(scenario, "send-false-leaked-exception");
    }
    if (published) {
        return failScenario(scenario, "send-false-reported-success");
    }
    if (rtc::signaling_lifecycle_test::sentMessageCount() != 0) {
        return failScenario(scenario, "failed-send-was-recorded");
    }

    signaling.disconnect();
    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}

int runSendThrowIsContained() {
    const std::string scenario = "send-throw-is-contained";
    rtc::signaling_lifecycle_test::reset();

    VdoSignaling signaling;
    signaling.disableEncryption();
    if (!signaling.connect("ws://lifecycle.test/send-throw")) {
        return failScenario(scenario, "connect-failed");
    }
    const versus::signaling::SignalOffer offer{
        "viewer-throw",
        "v=0\r\n",
        "session-throw",
        "stream-throw",
    };
    rtc::signaling_lifecycle_test::throwNextSend();
    bool sent = true;
    try {
        sent = signaling.sendOffer(offer);
    } catch (...) {
        return failScenario(scenario, "send-exception-escaped");
    }
    if (sent) {
        return failScenario(scenario, "send-exception-reported-success");
    }
    if (rtc::signaling_lifecycle_test::sentMessageCount() != 0) {
        return failScenario(scenario, "throwing-send-was-recorded");
    }

    signaling.disconnect();
    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}

int runViewerCandidateTypeRemote() {
    const std::string scenario = "viewer-candidate-type-remote";
    rtc::signaling_lifecycle_test::reset();

    VdoSignaling signaling;
    signaling.disableEncryption();
    if (!signaling.connect("ws://lifecycle.test/viewer-candidate")) {
        return failScenario(scenario, "connect-failed");
    }
    // The viewer role: ICE travels viewer->publisher tagged "remote" (spec 5), which is exactly what
    // ViewerSignalingPort::configureCredentials sets before the answer.
    signaling.setCandidateType("remote");

    versus::signaling::SignalCandidate candidate;
    candidate.uuid = "publisher-uuid";
    candidate.candidate = "candidate:1 1 udp 2113937151 192.0.2.10 40000 typ host";
    candidate.mid = "video";
    candidate.mlineIndex = 0;
    if (!signaling.sendCandidate(candidate)) {
        return failScenario(scenario, "send-candidate-failed");
    }

    const std::size_t count = rtc::signaling_lifecycle_test::sentMessageCount();
    if (count == 0) {
        return failScenario(scenario, "nothing-was-sent");
    }
    bool sawRemote = false;
    bool sawLocal = false;
    for (std::size_t index = 0; index < count; ++index) {
        const std::string message = rtc::signaling_lifecycle_test::sentMessage(index);
        sawRemote = sawRemote || message.find("\"type\":\"remote\"") != std::string::npos;
        sawLocal = sawLocal || message.find("\"type\":\"local\"") != std::string::npos;
    }
    signaling.disconnect();
    rtc::signaling_lifecycle_test::joinCallbacks();

    if (!sawRemote) {
        return failScenario(scenario, "candidate-type-was-not-remote");
    }
    if (sawLocal) {
        return failScenario(scenario, "candidate-type-was-local");
    }
    return passScenario(scenario);
}

int runViewerAnswerOmitsAnEmptyStreamId() {
    const std::string scenario = "viewer-answer-empty-stream-id";
    rtc::signaling_lifecycle_test::reset();

    VdoSignaling signaling;
    signaling.disableEncryption();  // plaintext JSON, so the wire keys are readable
    if (!signaling.connect("ws://lifecycle.test/viewer-answer")) {
        return failScenario(scenario, "connect-failed");
    }

    // No session stream id at all, and the answer names none either: a viewer answering an offer has
    // nothing of its own to name, so the answer must carry no streamID key (review 02#11).
    versus::signaling::SignalAnswer answer;
    answer.uuid = "publisher-uuid";
    answer.session = "session-1";
    answer.sdp = "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=-\r\n";
    if (!signaling.sendAnswer(answer)) {
        return failScenario(scenario, "empty-send-answer-failed");
    }
    const std::size_t firstCount = rtc::signaling_lifecycle_test::sentMessageCount();
    if (firstCount == 0) {
        return failScenario(scenario, "nothing-was-sent");
    }
    const std::string emptyIdMessage = rtc::signaling_lifecycle_test::sentMessage(firstCount - 1);
    if (emptyIdMessage.find("\"streamID\"") != std::string::npos) {
        return failScenario(scenario, "empty-id-was-fabricated");
    }
    // The message really is the answer, or "no streamID" would be true of anything.
    if (emptyIdMessage.find("\"type\":\"answer\"") == std::string::npos) {
        return failScenario(scenario, "not-an-answer-message");
    }

    // A non-empty id the caller supplies is still named, unhashed when encryption is disabled.
    versus::signaling::SignalAnswer named = answer;
    named.streamId = "abc321";
    if (!signaling.sendAnswer(named)) {
        return failScenario(scenario, "named-send-answer-failed");
    }
    const std::size_t secondCount = rtc::signaling_lifecycle_test::sentMessageCount();
    if (secondCount <= firstCount) {
        return failScenario(scenario, "named-answer-not-sent");
    }
    const std::string namedMessage = rtc::signaling_lifecycle_test::sentMessage(secondCount - 1);
    if (namedMessage.find("\"streamID\":\"abc321\"") == std::string::npos) {
        return failScenario(scenario, "named-id-was-not-emitted");
    }

    signaling.disconnect();
    rtc::signaling_lifecycle_test::joinCallbacks();
    return passScenario(scenario);
}

// The credential snapshot (review 02#3 residual: the high had no proving test). dispatchMessage()
// copies the whole credential set under credentialMutex and parses the message from that copy, so the
// password and salt one message is decrypted with always come from the same configuration. The hook
// installed here mutates the live credentials from inside the parse: with the snapshot the message
// still decrypts, because the parser holds the copy. Revert the call site to unlocked field reads and
// this scenario fails - the parser would then hold references into the Impl fields, and the rotated
// password and salt would be the pair it decrypts with, so the offer never arrives.
int runViewerCredentialSnapshot() {
    const std::string scenario = "viewer-credential-snapshot";
    rtc::signaling_lifecycle_test::reset();

    VdoSignaling signaling;
    signaling.setPassword("snapshot-password");
    signaling.setSalt("snapshot-salt");
    if (!signaling.connect("ws://lifecycle.test/credential-snapshot")) {
        return failScenario(scenario, "connect-failed");
    }

    // An outbound offer is exactly the inbound payload a peer has to decrypt: the wire form carries
    // description and vector encrypted with the credentials that were live when it was built.
    const versus::signaling::SignalOffer offer{
        "publisher-uuid",
        "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=-\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\n",
        "session-snapshot",
        "stream-snapshot",
    };
    if (!signaling.sendOffer(offer)) {
        return failScenario(scenario, "offer-not-sent");
    }
    const std::size_t firstCount = rtc::signaling_lifecycle_test::sentMessageCount();
    if (firstCount == 0) {
        return failScenario(scenario, "nothing-was-sent");
    }
    const std::string encryptedMessage = rtc::signaling_lifecycle_test::sentMessage(firstCount - 1);
    if (encryptedMessage.find("\"description\"") == std::string::npos ||
        encryptedMessage.find("\"vector\"") == std::string::npos) {
        return failScenario(scenario, "payload-was-not-encrypted");
    }

    std::mutex offerMutex;
    std::vector<std::string> receivedSdps;
    signaling.onOffer([&](const versus::signaling::SignalOffer &received) {
        std::lock_guard<std::mutex> lock(offerMutex);
        receivedSdps.push_back(received.sdp);
    });

    const std::string playIdBefore = signaling.plannedPlayStreamId("guest7");
    std::atomic<int> hookRuns{0};
    versus::signaling::setParseCredentialHookForTesting([&]() {
        hookRuns.fetch_add(1, std::memory_order_acq_rel);
        signaling.setPassword("rotated-password");
        signaling.setSalt("rotated-salt");
    });

    if (!rtc::signaling_lifecycle_test::emitTextOnLatest(encryptedMessage)) {
        return failScenario(scenario, "message-not-delivered");
    }
    if (!waitUntil([&]() { return hookRuns.load(std::memory_order_acquire) > 0; }, 1500ms)) {
        return failScenario(scenario, "parse-never-ran-with-the-hook");
    }
    if (!waitUntil(
            [&]() {
                std::lock_guard<std::mutex> lock(offerMutex);
                return !receivedSdps.empty();
            },
            1500ms)) {
        return failScenario(scenario, "snapshot-parse-lost-the-encrypted-offer");
    }
    {
        std::lock_guard<std::mutex> lock(offerMutex);
        if (receivedSdps.front() != offer.sdp) {
            return failScenario(scenario, "offer-sdp-did-not-survive-the-parse");
        }
    }
    // The green above is the snapshot only if the hook really rotated the live credentials.
    if (signaling.plannedPlayStreamId("guest7") == playIdBefore) {
        return failScenario(scenario, "hook-did-not-change-the-live-credentials");
    }
    std::cout << "LIFECYCLE_BRANCH:credential-snapshot:parsed-with-the-pre-rotation-pair" << std::endl;

    // Control: a message built under the rotated pair still decrypts, so the mutation is live and an
    // implementation that ignored the credentials entirely could not pass this either.
    if (!signaling.sendOffer(offer)) {
        return failScenario(scenario, "rotated-offer-not-sent");
    }
    const std::size_t secondCount = rtc::signaling_lifecycle_test::sentMessageCount();
    if (secondCount <= firstCount) {
        return failScenario(scenario, "rotated-offer-not-recorded");
    }
    if (!rtc::signaling_lifecycle_test::emitTextOnLatest(
            rtc::signaling_lifecycle_test::sentMessage(secondCount - 1))) {
        return failScenario(scenario, "rotated-message-not-delivered");
    }
    if (!waitUntil(
            [&]() {
                std::lock_guard<std::mutex> lock(offerMutex);
                return receivedSdps.size() >= 2;
            },
            1500ms)) {
        return failScenario(scenario, "rotated-credentials-were-not-honoured");
    }

    versus::signaling::setParseCredentialHookForTesting({});
    rtc::signaling_lifecycle_test::joinCallbacks();
    signaling.disconnect();
    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}

// CRASH-1: a receive link without a wss= parameter handed an EMPTY endpoint to connect(), and
// rtc::WebSocket::open("") throws; the escaping throw terminated the worker (0xC0000409). An empty
// endpoint must be refused by name, before any socket exists (so the real library never judges the
// empty URL), with the reason logged, and the refusal must not poison the client.
int runConnectEmptyServerRefused() {
    const std::string scenario = "connect-empty-server-refused";
    rtc::signaling_lifecycle_test::reset();

    QTemporaryDir logDir;
    if (!logDir.isValid()) {
        return failScenario(scenario, "temp-log-dir-unavailable");
    }
    const std::string logPath = (logDir.path() + QStringLiteral("/signaling.log")).toStdString();
    auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(
        versus::diagnostics::spdlogFilename(logPath), true);
    auto capture = std::make_shared<spdlog::logger>("empty-server-capture", sink);
    auto previous = spdlog::default_logger();
    spdlog::set_default_logger(capture);

    VdoSignaling signaling;
    bool connected = true;
    bool threw = false;
    try {
        connected = signaling.connect("");
    } catch (...) {
        threw = true;
    }
    spdlog::default_logger()->flush();
    spdlog::set_default_logger(previous);

    const std::size_t sockets = rtc::signaling_lifecycle_test::socketCount();
    std::ifstream logFile(logPath);
    const std::string logged((std::istreambuf_iterator<char>(logFile)), std::istreambuf_iterator<char>());
    signaling.disconnect();

    if (threw) {
        return failScenario(scenario, "empty-endpoint-threw-out-of-connect");
    }
    if (connected) {
        return failScenario(scenario, "empty-endpoint-reported-success");
    }
    if (sockets != 0) {
        return failScenario(scenario, "a-socket-was-created-for-an-empty-endpoint");
    }
    if (logged.find("no handshake server was named") == std::string::npos) {
        return failScenario(scenario, "empty-endpoint-reason-not-logged");
    }
    std::cout << "LIFECYCLE_BRANCH:empty-server:refused-by-name" << std::endl;

    // A refusal must not poison the client: the next healthy connect still works.
    if (!signaling.connect("ws://lifecycle.test/empty-server-retry")) {
        return failScenario(scenario, "refusal-poisoned-the-client");
    }
    signaling.disconnect();
    rtc::signaling_lifecycle_test::joinCallbacks();
    rtc::signaling_lifecycle_test::reset();
    return passScenario(scenario);
}

int runChild(const QString &scenario) {
    if (scenario == QStringLiteral("cancel-pending-connect") ||
        scenario == QStringLiteral("close-during-connect")) {
        rtc::signaling_lifecycle_test::reset();
        const bool cancel = scenario == QStringLiteral("cancel-pending-connect");
        if (cancel) rtc::signaling_lifecycle_test::holdNextOpen();
        else rtc::signaling_lifecycle_test::closeNextOpen();
        VdoSignaling signaling;
        const auto start = std::chrono::steady_clock::now();
        const bool connected = signaling.connect("ws://lifecycle.test/pending", [&]() {
            return cancel && std::chrono::steady_clock::now() - start >= 50ms;
        });
        if (connected || signaling.isConnected() || std::chrono::steady_clock::now() - start > 1s) {
            return failScenario(scenario.toStdString(), "connect-did-not-abort-promptly");
        }
        // A cancelled/closed attempt must not poison a subsequent healthy one.
        if (!signaling.connect("ws://lifecycle.test/retry")) {
            return failScenario(scenario.toStdString(), "retry-failed");
        }
        signaling.disconnect();
        rtc::signaling_lifecycle_test::joinCallbacks();
        return passScenario(scenario.toStdString());
    }
    if (scenario == QStringLiteral("control-hang")) {
        std::cout << "CONTROL_HANG_ENTERED" << std::endl;
        for (;;) {
            std::this_thread::sleep_for(1s);
        }
    }
    if (scenario == QStringLiteral("control-abort")) {
        std::cout << "CONTROL_ABORT_ENTERED" << std::endl;
        std::abort();
    }
    if (scenario == QStringLiteral("same-thread-disconnect")) {
        return runSameThreadDisconnect();
    }
    if (scenario == QStringLiteral("cross-thread-reconnect")) {
        return runCrossThreadReconnect();
    }
    if (scenario == QStringLiteral("external-destruction-waits")) {
        return runExternalDestruction();
    }
    if (scenario == QStringLiteral("pre-admission-destruction-waits")) {
        return runPreAdmissionDestruction();
    }
    if (scenario == QStringLiteral("old-socket-isolation")) {
        return runOldSocketIsolation();
    }
    if (scenario == QStringLiteral("viewer-pending-reset")) {
        return runViewerPendingReset();
    }
    if (scenario == QStringLiteral("viewer-socket-close-clears")) {
        return runViewerSocketCloseClears();
    }
    if (scenario == QStringLiteral("viewer-answer-empty-stream-id")) {
        return runViewerAnswerOmitsAnEmptyStreamId();
    }
    if (scenario == QStringLiteral("viewer-candidate-type-remote")) {
        return runViewerCandidateTypeRemote();
    }
    if (scenario == QStringLiteral("connect-empty-server-refused")) {
        return runConnectEmptyServerRefused();
    }
    if (scenario == QStringLiteral("viewer-credential-snapshot")) {
        return runViewerCredentialSnapshot();
    }
    if (scenario == QStringLiteral("viewer-log-mask")) {
        return runViewerLogMask();
    }
    if (scenario == QStringLiteral("viewer-concurrent-close")) {
        return runViewerConcurrentClose();
    }
    if (scenario == QStringLiteral("send-success-control")) {
        return runSendSuccessControl();
    }
    if (scenario == QStringLiteral("send-false-reports-failure")) {
        return runSendFalseReportsFailure();
    }
    if (scenario == QStringLiteral("send-throw-is-contained")) {
        return runSendThrowIsContained();
    }
    std::cout << "UNKNOWN_SCENARIO:" << scenario.toStdString() << std::endl;
    return 64;
}

enum class ChildDisposition {
    Normal,
    Crash,
    Timeout,
    StartFailure
};

struct ChildResult {
    ChildDisposition disposition = ChildDisposition::StartFailure;
    int exitCode = -1;
    QString output;
};

ChildResult supervise(const QString &scenario, int timeoutMs) {
    QProcess process;
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.start(
        QCoreApplication::applicationFilePath(),
        {QStringLiteral("--child"), scenario});
    if (!process.waitForStarted(2000)) {
        return {ChildDisposition::StartFailure, -1, process.errorString()};
    }
    if (!process.waitForFinished(timeoutMs)) {
        process.kill();
        process.waitForFinished(2000);
        return {
            ChildDisposition::Timeout,
            process.exitCode(),
            QString::fromUtf8(process.readAll())};
    }
    return {
        process.exitStatus() == QProcess::CrashExit
            ? ChildDisposition::Crash
            : ChildDisposition::Normal,
        process.exitCode(),
        QString::fromUtf8(process.readAll())};
}

bool outputContains(const ChildResult &result, const QString &sentinel) {
    return result.output.contains(sentinel, Qt::CaseSensitive);
}

int runSupervisor() {
    int accepted = 0;
    int rejected = 0;

    const auto record = [&](const QString &name, bool ok, const ChildResult &result) {
        std::cout << (ok ? "[LIFECYCLE GATE PASS] " : "[LIFECYCLE GATE FAIL] ")
                  << name.toStdString()
                  << " disposition=" << static_cast<int>(result.disposition)
                  << " exit=" << result.exitCode << std::endl;
        std::cout << result.output.toStdString();
        if (ok) {
            ++accepted;
        } else {
            ++rejected;
        }
    };

    const ChildResult hangControl = supervise(QStringLiteral("control-hang"), 400);
    record(
        QStringLiteral("control-hang"),
        hangControl.disposition == ChildDisposition::Timeout &&
            outputContains(hangControl, QStringLiteral("CONTROL_HANG_ENTERED")),
        hangControl);

    const ChildResult abortControl = supervise(QStringLiteral("control-abort"), 5000);
    record(
        QStringLiteral("control-abort"),
        abortControl.disposition == ChildDisposition::Crash &&
            outputContains(abortControl, QStringLiteral("CONTROL_ABORT_ENTERED")),
        abortControl);

    for (const QString &scenario : {
             QStringLiteral("cancel-pending-connect"),
             QStringLiteral("close-during-connect"),
             QStringLiteral("connect-empty-server-refused"),
             QStringLiteral("same-thread-disconnect"),
             QStringLiteral("external-destruction-waits"),
             QStringLiteral("pre-admission-destruction-waits"),
             QStringLiteral("old-socket-isolation"),
             QStringLiteral("send-success-control"),
             QStringLiteral("send-false-reports-failure"),
             QStringLiteral("send-throw-is-contained"),
             QStringLiteral("viewer-pending-reset"),
             QStringLiteral("viewer-socket-close-clears"),
             QStringLiteral("viewer-credential-snapshot"),
             QStringLiteral("viewer-log-mask"),
             QStringLiteral("viewer-concurrent-close"),
             QStringLiteral("viewer-candidate-type-remote"),
             QStringLiteral("viewer-answer-empty-stream-id"),
         }) {
        const ChildResult result = supervise(scenario, 4000);
        record(
            scenario,
            result.disposition == ChildDisposition::Normal &&
                result.exitCode == 0 &&
                outputContains(result, QStringLiteral("SCENARIO_PASS:") + scenario),
            result);
    }

    const QString cycleScenario = QStringLiteral("cross-thread-reconnect");
    const ChildResult cycle = supervise(cycleScenario, 4000);
    record(
        cycleScenario,
        cycle.disposition == ChildDisposition::Normal &&
            cycle.exitCode == 0 &&
            outputContains(cycle, QStringLiteral("SCENARIO_PASS:") + cycleScenario) &&
            outputContains(
                cycle,
                QStringLiteral("LIFECYCLE_BRANCH:cross-thread:disconnect-returned")) &&
            outputContains(
                cycle,
                QStringLiteral("LIFECYCLE_BRANCH:cross-thread:external-reconnect=true")),
        cycle);

    std::cout << "[LIFECYCLE GATE SUMMARY] accepted=" << accepted
              << " rejected=" << rejected << " total=" << (accepted + rejected)
              << std::endl;
    return rejected == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char **argv) {
    QCoreApplication application(argc, argv);
    const QStringList arguments = application.arguments();
    if (arguments.size() == 3 && arguments[1] == QStringLiteral("--child")) {
        return runChild(arguments[2]);
    }
    return runSupervisor();
}
