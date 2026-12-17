#include <QtTest/QtTest>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTcpSocket>
#include <QThread>

#include <algorithm>

#include "versus/control/local_control_server.h"

namespace {

QByteArray httpRequest(quint16 port, const QByteArray &request) {
    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost, port);
    if (!socket.waitForConnected(1000)) {
        return {};
    }
    socket.write(request);
    socket.flush();

    QByteArray response;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 3000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        response += socket.readAll();
        if (socket.state() == QAbstractSocket::UnconnectedState && !response.isEmpty()) {
            break;
        }
        QThread::msleep(10);
    }
    response += socket.readAll();
    return response;
}

int statusCode(const QByteArray &response) {
    const QList<QByteArray> parts = response.left(response.indexOf("\r\n")).split(' ');
    return parts.size() >= 2 ? parts[1].toInt() : 0;
}

QByteArray responseBody(const QByteArray &response) {
    const qsizetype bodyStart = response.indexOf("\r\n\r\n");
    return bodyStart >= 0 ? response.mid(bodyStart + 4) : QByteArray{};
}

QJsonObject responseObject(const QByteArray &response) {
    return QJsonDocument::fromJson(responseBody(response)).object();
}

QByteArray authGet(const QString &path) {
    return QByteArray("GET ") + path.toUtf8() + " HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Authorization: Bearer test-token\r\n"
        "\r\n";
}

QByteArray authPost(const QString &path, const QByteArray &body) {
    return QByteArray("POST ") + path.toUtf8() + " HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Authorization: Bearer test-token\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: " + QByteArray::number(body.size()) + "\r\n"
        "\r\n" + body;
}

}  // namespace

class TestLocalControlServer : public QObject {
    Q_OBJECT

  private slots:
    void testHealthAndDiscovery();
    void testAuthAndDiagnostics();
    void testRoomQualityDiagnosticsPassThrough();
    void testSourcesAndIssueReport();
    void testRecentLogTailReadsFromEnd();
    void testIssueReportFailureReturnsServerError();
    void testIssueReportWithoutDiagnosticsProvider();
    void testIssueReportInvokesProviderOnceWithoutDuplicateDiagnostics();
    void testStopCommand();
    void testRefreshPeerTransportsCommand();
    void testFailedStartDoesNotRemoveDiscovery();
    void testExportDiagnosticsIsConfinedToReportDir();
    void testReceiveSchemaAndDiscovery();
    void testReceiveCommandsReachTheRuntime();
    void testReceiveWithoutARuntimeIsNamed();
    void testReceiveCommandErrorsAreNamed();
    void testDiagnosticsCarriesReceiveCards();
    void testDiagnosticsWithoutAReceiverListsAnEmptyArray();
    void testIssueReportKeepsItsShape();
    void testExportDiagnosticsCarriesTheReceiveEntries();
    void testPreservesEmbeddedReceiveDiagnostics();
    void testLegacyAuthAliasesStillWork();
};

void TestLocalControlServer::testHealthAndDiscovery() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    versus::control::LocalControlServer server;
    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    QVERIFY(server.start(config));

    const QByteArray response = httpRequest(server.port(), "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    QCOMPARE(statusCode(response), 200);
    const QJsonObject health = responseObject(response);
    QCOMPARE(health.value("schema").toString(), QString("spout-put-local-control-v1"));
    QCOMPARE(health.value("port").toInt(), static_cast<int>(server.port()));

    QFile discovery(config.discoveryPath);
    QVERIFY(discovery.open(QIODevice::ReadOnly));
    const QJsonObject discovered = QJsonDocument::fromJson(discovery.readAll()).object();
    QCOMPARE(discovered.value("token").toString(), QString("test-token"));
    QCOMPARE(discovered.value("port").toInt(), static_cast<int>(server.port()));
}

void TestLocalControlServer::testAuthAndDiagnostics() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    versus::control::LocalControlServer server;
    server.setDiagnosticsProvider([]() {
        return QByteArray(R"({"ok":true,"answer":42})");
    });

    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    QVERIFY(server.start(config));

    const QByteArray rejected = httpRequest(server.port(), "GET /diagnostics HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    QCOMPARE(statusCode(rejected), 401);

    const QByteArray accepted = httpRequest(server.port(), authGet("/diagnostics"));
    QCOMPARE(statusCode(accepted), 200);
    QCOMPARE(responseObject(accepted).value("answer").toInt(), 42);
}

void TestLocalControlServer::testRoomQualityDiagnosticsPassThrough() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    versus::control::LocalControlServer server;
    server.setDiagnosticsProvider([]() {
        return QByteArray(
            R"({"room_quality":{"requested":true,"effective":false,"reason":"codec-not-h264"}})");
    });

    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    QVERIFY(server.start(config));

    const QByteArray accepted = httpRequest(
        server.port(),
        authGet("/diagnostics"));
    QCOMPARE(statusCode(accepted), 200);
    const QJsonObject roomQuality =
        responseObject(accepted).value("room_quality").toObject();
    QCOMPARE(roomQuality.value("requested").toBool(), true);
    QCOMPARE(roomQuality.value("effective").toBool(), false);
    QCOMPARE(roomQuality.value("reason").toString(), QString("codec-not-h264"));
}

void TestLocalControlServer::testSourcesAndIssueReport() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString logPath = dir.filePath("spout-put-debug.log");
    {
        QFile log(logPath);
        QVERIFY(log.open(QIODevice::WriteOnly | QIODevice::Text));
        log.write("first\nsecond\n");
    }

    versus::control::LocalControlServer server;
    server.setDiagnosticsProvider([]() {
        return QByteArray(R"({"schema":"diagnostics","app":{"live":false}})");
    });
    server.setCameraSourcesProvider([]() {
        QJsonArray sources;
        sources.append(QJsonObject{{"id", "camera-a"}, {"name", "Camera A"}});
        return sources;
    });
    server.setSpoutSourcesProvider([]() {
        QJsonArray sources;
        sources.append(QJsonObject{{"id", "spout-a"}, {"name", "Spout A"}});
        return sources;
    });
    server.setAudioInputSourcesProvider([]() {
        QJsonArray sources;
        sources.append(QJsonObject{{"id", "mic-default"}, {"name", "Default Microphone"}, {"isDefault", true}});
        return sources;
    });

    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    config.reportDir = dir.filePath("reports");
    config.logPath = logPath;
    QVERIFY(server.start(config));

    const QByteArray sourcesResponse = httpRequest(server.port(), authGet("/sources/spout"));
    QCOMPARE(statusCode(sourcesResponse), 200);
    QCOMPARE(responseObject(sourcesResponse).value("sources").toArray().first().toObject().value("id").toString(),
             QString("spout-a"));

    const QByteArray cameraSourcesResponse = httpRequest(server.port(), authGet("/sources/cameras"));
    QCOMPARE(statusCode(cameraSourcesResponse), 200);
    QCOMPARE(
        responseObject(cameraSourcesResponse)
            .value("sources")
            .toArray()
            .first()
            .toObject()
            .value("id")
            .toString(),
        QString("camera-a"));

    const QByteArray audioSourcesResponse = httpRequest(server.port(), authGet("/sources/audio-inputs"));
    QCOMPARE(statusCode(audioSourcesResponse), 200);
    QCOMPARE(responseObject(audioSourcesResponse).value("sources").toArray().first().toObject().value("id").toString(),
             QString("mic-default"));

    const QByteArray schemaResponse = httpRequest(server.port(), authGet("/schema"));
    QCOMPARE(statusCode(schemaResponse), 200);
    QVERIFY(!responseObject(schemaResponse).value("commands").toArray().isEmpty());

    const QByteArray reportResponse = httpRequest(
        server.port(),
        authPost("/commands", R"({"command":"issue_report","notes":"local control test"})"));
    QCOMPARE(statusCode(reportResponse), 201);
    const QString reportPath = responseObject(reportResponse).value("path").toString();
    QVERIFY(QFile::exists(reportPath));

    QFile report(reportPath);
    QVERIFY(report.open(QIODevice::ReadOnly));
    const QJsonObject reportJson = QJsonDocument::fromJson(report.readAll()).object();
    QCOMPARE(reportJson.value("notes").toString(), QString("local control test"));
    QCOMPARE(reportJson.value("diagnostics").toObject().value("schema").toString(), QString("diagnostics"));
    QCOMPARE(reportJson.value("log_tail").toArray().last().toString(), QString("second"));
}

void TestLocalControlServer::testRecentLogTailReadsFromEnd() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString logPath = dir.filePath("large.log");
    QFile log(logPath);
    QVERIFY(log.open(QIODevice::WriteOnly));
    for (int i = 0; i < 10000; ++i) {
        const QByteArray line = QByteArray("line-") + QByteArray::number(i).rightJustified(5, '0') + "\n";
        QCOMPARE(log.write(line), line.size());
    }
    log.close();

    versus::control::LocalControlServer server;
    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    config.logPath = logPath;
    QVERIFY(server.start(config));

    const QByteArray response = httpRequest(server.port(), authGet("/logs/recent?lines=2"));
    QCOMPARE(statusCode(response), 200);
    const QJsonArray lines = responseObject(response).value("lines").toArray();
    QCOMPARE(lines.size(), 2);
    QCOMPARE(lines.at(0).toString(), QString("line-09998"));
    QCOMPARE(lines.at(1).toString(), QString("line-09999"));
    for (const QString &query : {QString("headlines=2"), QString("filter=lines=2")}) {
        const QByteArray ignored = httpRequest(server.port(), authGet("/logs/recent?" + query));
        QCOMPARE(statusCode(ignored), 200);
        const QJsonArray defaultLines = responseObject(ignored).value("lines").toArray();
        QCOMPARE(defaultLines.size(), 250);
        QCOMPARE(defaultLines.first().toString(), QString("line-09750"));
        QCOMPARE(defaultLines.last().toString(), QString("line-09999"));
    }
}

void TestLocalControlServer::testIssueReportWithoutDiagnosticsProvider() {
    // A server without a diagnostics provider must still write the report: invoking an empty
    // std::function throws std::bad_function_call and takes the process down with it.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString logPath = dir.filePath("spout-put-debug.log");
    {
        QFile log(logPath);
        QVERIFY(log.open(QIODevice::WriteOnly | QIODevice::Text));
        log.write("only-line\n");
    }

    versus::control::LocalControlServer server;
    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    config.reportDir = dir.filePath("reports");
    config.logPath = logPath;
    QVERIFY(server.start(config));

    const QByteArray response =
        httpRequest(server.port(), authPost("/commands", R"({"command":"issue_report"})"));
    QCOMPARE(statusCode(response), 201);
    const QJsonObject object = responseObject(response);
    QVERIFY(object.value("ok").toBool());
    const QString path = object.value("path").toString();
    QVERIFY2(QFile::exists(path), qPrintable(path));

    QFile report(path);
    QVERIFY(report.open(QIODevice::ReadOnly));
    const QJsonObject reportObject = QJsonDocument::fromJson(report.readAll()).object();
    QCOMPARE(reportObject.value("schema").toString(), QString("spout-put-issue-report-v1"));
    QVERIFY(reportObject.contains("log_tail"));
    QVERIFY2(!reportObject.contains("diagnostics"), "no provider means no diagnostics block");
}

void TestLocalControlServer::testIssueReportInvokesProviderOnceWithoutDuplicateDiagnostics() {
    // One provider call, one diagnostics document, one parent tail: the report used to call the
    // provider twice (once for "support", once for "diagnostics") and repeat the parent log in both.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString logPath = dir.filePath("spout-put-debug.log");
    {
        QFile log(logPath);
        QVERIFY(log.open(QIODevice::WriteOnly | QIODevice::Text));
        log.write("alpha\nbeta\n");
    }

    int providerCalls = 0;
    versus::control::LocalControlServer server;
    server.setDiagnosticsProvider([&providerCalls]() {
        ++providerCalls;
        return QByteArray(R"({"schema":"spout-put-diagnostics-v1","receive":[]})");
    });
    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    config.reportDir = dir.filePath("reports");
    config.logPath = logPath;
    QVERIFY(server.start(config));

    const QByteArray response =
        httpRequest(server.port(), authPost("/commands", R"({"command":"issue_report"})"));
    QCOMPARE(statusCode(response), 201);
    QCOMPARE(providerCalls, 1);

    QFile report(responseObject(response).value("path").toString());
    QVERIFY(report.open(QIODevice::ReadOnly));
    const QJsonObject reportObject = QJsonDocument::fromJson(report.readAll()).object();
    QCOMPARE(reportObject.value("schema").toString(), QString("spout-put-issue-report-v1"));
    QCOMPARE(reportObject.value("diagnostics").toObject().value("schema").toString(),
             QString("spout-put-diagnostics-v1"));
    // The parent tail appears exactly once, and the diagnostics document is not embedded a second
    // time under another key.
    QCOMPARE(reportObject.value("log_tail").toArray().size(), 2);
    QVERIFY2(!reportObject.contains("support"), "the bundle duplicated the diagnostics document");
}

void TestLocalControlServer::testIssueReportFailureReturnsServerError() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString blockedPath = dir.filePath("not-a-directory");
    QFile blocker(blockedPath);
    QVERIFY(blocker.open(QIODevice::WriteOnly));
    blocker.write("blocked");
    blocker.close();

    versus::control::LocalControlServer server;
    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    config.reportDir = blockedPath;
    QVERIFY(server.start(config));

    const QByteArray response = httpRequest(
        server.port(),
        authPost("/commands", R"({"command":"issue_report"})"));
    QCOMPARE(statusCode(response), 500);
    QVERIFY(!responseObject(response).value("ok").toBool());
}

void TestLocalControlServer::testStopCommand() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    bool stopped = false;
    bool quit = false;
    versus::control::LocalControlServer server;
    server.setStopCallback([&stopped]() {
        stopped = true;
    });
    server.setQuitCallback([&quit]() {
        quit = true;
    });

    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    QVERIFY(server.start(config));

    const QByteArray response = httpRequest(server.port(), authPost("/commands", R"({"command":"stop"})"));
    QCOMPARE(statusCode(response), 200);
    QVERIFY(responseObject(response).value("ok").toBool());
    QVERIFY(stopped);

    const QByteArray quitResponse = httpRequest(server.port(), authPost("/commands", R"({"command":"quit"})"));
    QCOMPARE(statusCode(quitResponse), 200);
    QVERIFY(responseObject(quitResponse).value("ok").toBool());
    QTRY_VERIFY_WITH_TIMEOUT(quit, 1000);
}

void TestLocalControlServer::testRefreshPeerTransportsCommand() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    int callbackCount = 0;
    versus::control::LocalControlServer server;
    server.setRefreshPeerTransportsCallback([&callbackCount]() {
        ++callbackCount;
        return 2;
    });

    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    QVERIFY(server.start(config));

    const QByteArray rejected = httpRequest(
        server.port(),
        QByteArray("POST /commands HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: 37\r\n\r\n") +
            R"({"command":"refresh_peer_transports"})");
    QCOMPARE(statusCode(rejected), 401);
    QCOMPARE(callbackCount, 0);

    const QByteArray accepted = httpRequest(
        server.port(),
        authPost("/commands", R"({"command":"refresh_peer_transports"})"));
    QCOMPARE(statusCode(accepted), 200);
    const QJsonObject response = responseObject(accepted);
    QVERIFY(response.value("ok").toBool());
    QCOMPARE(response.value("command").toString(), QString("refresh_peer_transports"));
    QCOMPARE(response.value("accepted_peer_count").toInt(), 2);
    QCOMPARE(callbackCount, 1);

    server.setRefreshPeerTransportsCallback([]() {
        return 0;
    });
    const QByteArray noOp = httpRequest(
        server.port(),
        authPost("/commands", R"({"command":"refresh_peer_transports"})"));
    QCOMPARE(statusCode(noOp), 409);
    QVERIFY(!responseObject(noOp).value("ok").toBool());
    QCOMPARE(responseObject(noOp).value("accepted_peer_count").toInt(), 0);

    const QJsonObject schema = responseObject(httpRequest(server.port(), authGet("/schema")));
    const QJsonArray commands = schema.value("commands").toArray();
    QVERIFY(std::any_of(commands.begin(), commands.end(), [](const QJsonValue &value) {
        return value.toObject().value("command").toString() == "refresh_peer_transports";
    }));
}

void TestLocalControlServer::testFailedStartDoesNotRemoveDiscovery() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const QString discoveryPath = dir.filePath("control.json");
    versus::control::LocalControlServer first;
    versus::control::LocalControlServerConfig firstConfig;
    firstConfig.token = "test-token";
    firstConfig.discoveryPath = discoveryPath;
    QVERIFY(first.start(firstConfig));
    QVERIFY(QFile::exists(discoveryPath));

    {
        versus::control::LocalControlServer second;
        versus::control::LocalControlServerConfig secondConfig;
        secondConfig.token = "other-token";
        secondConfig.port = first.port();
        secondConfig.discoveryPath = discoveryPath;
        QVERIFY(!second.start(secondConfig));
    }

    QVERIFY(QFile::exists(discoveryPath));
}

// export_diagnostics accepted an arbitrary absolute "path" from the request and
// created its parent directory before overwriting the file, so any local client
// holding the token could write anywhere the user can. Diagnostics output must
// stay inside reportDir, exactly as issue_report already does.
void TestLocalControlServer::testExportDiagnosticsIsConfinedToReportDir() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    versus::control::LocalControlServer server;
    server.setDiagnosticsProvider([]() {
        return QByteArray(R"({"schema":"diagnostics"})");
    });

    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    config.reportDir = dir.filePath("reports");
    QVERIFY(server.start(config));

    const QString victim = dir.filePath("outside/victim.json");
    QVERIFY(!QFile::exists(victim));

    const QByteArray traversal =
        httpRequest(server.port(),
                    authPost("/commands",
                             QJsonDocument(QJsonObject{{"command", "export_diagnostics"}, {"path", victim}})
                                 .toJson(QJsonDocument::Compact)));
    Q_UNUSED(traversal);
    QVERIFY2(!QFile::exists(victim), "export_diagnostics must not write outside reportDir");
    QVERIFY2(!QFileInfo(victim).dir().exists(), "export_diagnostics must not create directories outside reportDir");
}

void TestLocalControlServer::testReceiveSchemaAndDiscovery() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    versus::control::LocalControlServer server;
    // Two cards, so the schema check cannot pass on a hard-coded single card.
    server.setReceiveSnapshotProvider([]() {
        return QJsonObject{
            {"cards", QJsonArray{
                 QJsonObject{{"card", 0},
                             {"index", 0},
                             {"label", "Studio A"},
                             {"state", "live"},
                             {"detail", ""},
                             {"spout_name", "SpoutPut: Studio A"},
                             {"audio_device", "{0.0.0.00000000}.{device}"},
                             {"buffer_ms", 120},
                             {"redacted_url", "https://vdo.ninja/?view=abc123"},
                             {"auto_start", true},
                             {"congestion", QJsonObject{{"level", "ok"}}}},
                 QJsonObject{{"card", 1},
                             {"index", 1},
                             {"label", "Guest"},
                             {"state", "stopped"},
                             {"detail", "waiting"},
                             {"spout_name", "SpoutPut: Guest"},
                             {"audio_device", ""},
                             {"buffer_ms", 0},
                             {"redacted_url", ""},
                             {"auto_start", false},
                             {"congestion", QJsonObject{{"level", "ok"}}}},
             }}};
    });

    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    QVERIFY(server.start(config));

    const QByteArray response = httpRequest(server.port(), authGet("/receive"));
    QCOMPARE(statusCode(response), 200);
    const QJsonObject root = responseObject(response);
    QVERIFY(root.value("ok").toBool());
    QCOMPARE(root.value("schema").toString(), QString("spout-put-receive-v1"));
    const QJsonArray cards = root.value("cards").toArray();
    QCOMPARE(cards.size(), 2);

    // Every documented card field, on the first card.
    const QJsonObject first = cards.at(0).toObject();
    for (const auto &field : {"card", "index", "label", "state", "detail", "spout_name", "audio_device",
                              "buffer_ms", "redacted_url", "auto_start", "congestion"}) {
        QVERIFY2(first.contains(field), field);
    }
    QCOMPARE(first.value("label").toString(), QString("Studio A"));
    QCOMPARE(first.value("state").toString(), QString("live"));
    QCOMPARE(first.value("spout_name").toString(), QString("SpoutPut: Studio A"));
    QCOMPARE(first.value("buffer_ms").toInt(), 120);
    QVERIFY(first.value("auto_start").toBool());
    QCOMPARE(cards.at(1).toObject().value("state").toString(), QString("stopped"));

    // Discovery names the endpoint and the two live commands. receive_start is not advertised: the
    // headless run always owns card 0, so it could never succeed.
    QFile discovery(config.discoveryPath);
    QVERIFY(discovery.open(QIODevice::ReadOnly));
    const QJsonObject disco = QJsonDocument::fromJson(discovery.readAll()).object();
    QVERIFY(disco.value("endpoints").toArray().contains(QString("/receive")));
    const QJsonArray commands = disco.value("commands").toArray();
    for (const auto &command : {"receive_stop", "receive_restart"}) {
        QVERIFY2(commands.contains(QString::fromLatin1(command)), command);
    }
    QVERIFY2(!commands.contains(QString("receive_start")),
             "receive_start can never succeed and must not be advertised");
    QVERIFY(!disco.value("receive_schema").toObject().isEmpty());

    // And the schema endpoint documents it, including the field list.
    const QJsonObject schema = responseObject(httpRequest(server.port(), authGet("/schema")));
    const QJsonArray endpoints = schema.value("endpoints").toArray();
    bool documentsGetReceive = false;
    for (const auto &entry : endpoints) {
        if (entry.toObject().value("path").toString() == QString("/receive") &&
            entry.toObject().value("method").toString() == QString("GET")) {
            documentsGetReceive = true;
        }
    }
    QVERIFY2(documentsGetReceive, "GET /receive must be documented in /schema");
    const QJsonObject receiveSchema = schema.value("receive_schema").toObject();
    QCOMPARE(receiveSchema.value("schema").toString(), QString("spout-put-receive-v1"));
    // The schema the endpoint serves and the one discovery carries are the same document.
    QCOMPARE(disco.value("receive_schema").toObject(), receiveSchema);
    const QJsonArray cardFields = receiveSchema.value("card_fields").toArray();
    for (const auto &field : {"card", "index", "label", "state", "detail", "spout_name",
                              "audio_device", "buffer_ms", "redacted_url", "auto_start",
                              "congestion"}) {
        QVERIFY2(cardFields.contains(QString::fromLatin1(field)), field);
    }
    // The supervisor's Reconnecting state ("reconnecting") is a state /receive really returns.
    const QStringList states = [&receiveSchema]() {
        QStringList out;
        for (const QJsonValue &value : receiveSchema.value("states").toArray()) {
            out.append(value.toString());
        }
        return out;
    }();
    for (const auto &expected : {"stopped", "starting", "live", "reconnecting", "failed"}) {
        QVERIFY2(states.contains(QString::fromLatin1(expected)), expected);
    }
    // There must be no command documented that the server will reject as unknown.
    const QJsonArray documentedCommands = schema.value("commands").toArray();
    for (const QJsonValue &entry : documentedCommands) {
        QVERIFY2(entry.toObject().value("command").toString() != QString("receive_start"),
                 "receive_start is documented but removed");
    }
}

void TestLocalControlServer::testReceiveCommandsReachTheRuntime() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    struct Call {
        QString action;
        int card = -1;
    };
    QVector<Call> calls;
    versus::control::LocalControlServer server;
    server.setReceiveCommandHandler([&calls](const QString &action, int card) {
        calls.append({action, card});
        return QString();
    });

    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    QVERIFY(server.start(config));

    // The bodies live in variables: moc cannot parse a raw string inside a macro argument.
    // receive_start was removed: it could never succeed (the headless run always owns card 0) and
    // its url parameter was never read. The server must refuse it as an unknown command and must
    // not reach the runtime.
    const QByteArray startBody = R"({"command":"receive_start","url":"https://vdo.ninja/?view=abc"})";
    const QByteArray start = httpRequest(server.port(), authPost("/commands", startBody));
    QCOMPARE(statusCode(start), 400);
    QVERIFY(responseObject(start).value("error").toString().contains(QString("Unknown command")));
    QCOMPARE(calls.size(), 0);

    // An explicit card is passed through, not ignored.
    const QByteArray stopBody = R"({"command":"receive_stop","card":2})";
    QCOMPARE(statusCode(httpRequest(server.port(), authPost("/commands", stopBody))), 200);
    QCOMPARE(calls.size(), 1);
    QCOMPARE(calls.at(0).action, QString("receive_stop"));
    QCOMPARE(calls.at(0).card, 2);

    const QByteArray restartBody = R"({"command":"receive_restart","card":1})";
    QCOMPARE(statusCode(httpRequest(server.port(), authPost("/commands", restartBody))), 200);
    QCOMPARE(calls.size(), 2);
    QCOMPARE(calls.at(1).action, QString("receive_restart"));
    QCOMPARE(calls.at(1).card, 1);
}

void TestLocalControlServer::testReceiveWithoutARuntimeIsNamed() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    versus::control::LocalControlServer server;
    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    QVERIFY(server.start(config));

    // A GUI run without the headless path has no receive runtime; that is a named 503, not an empty
    // 200 that a script would read as "no cards".
    const QByteArray snapshot = httpRequest(server.port(), authGet("/receive"));
    QCOMPARE(statusCode(snapshot), 503);
    QVERIFY(responseObject(snapshot).value("error").toString().contains(QString("Receive runtime")));

    const QByteArray commandBody = R"({"command":"receive_stop","card":0})";
    const QByteArray command = httpRequest(server.port(), authPost("/commands", commandBody));
    QCOMPARE(statusCode(command), 503);
    QVERIFY(responseObject(command).value("error").toString().contains(QString("Receive runtime")));
}

void TestLocalControlServer::testReceiveCommandErrorsAreNamed() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    versus::control::LocalControlServer server;
    server.setReceiveCommandHandler([](const QString &, int card) {
        return card == 7 ? QStringLiteral("receive card 7 does not exist") : QString();
    });
    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    QVERIFY(server.start(config));

    // A card that is not a number is refused rather than treated as 0.
    const QByteArray badCardBody = R"({"command":"receive_stop","card":"two"})";
    const QByteArray badCard = httpRequest(server.port(), authPost("/commands", badCardBody));
    QCOMPARE(statusCode(badCard), 400);
    QVERIFY(responseObject(badCard).value("error").toString().contains(QString("must be a number")));

    // A runtime refusal is passed through with its own words.
    const QByteArray missingCardBody = R"({"command":"receive_stop","card":7})";
    const QByteArray missingCard = httpRequest(server.port(), authPost("/commands", missingCardBody));
    QCOMPARE(statusCode(missingCard), 400);
    QCOMPARE(responseObject(missingCard).value("error").toString(),
             QString("receive card 7 does not exist"));
}
void TestLocalControlServer::testDiagnosticsCarriesReceiveCards() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    versus::control::LocalControlServer server;
    server.setDiagnosticsProvider([]() {
        return QByteArray(R"({"ok":true,"schema":"spout-put-diagnostics-v1","stream":{"fps":60}})");
    });
    // Three cards, one per state the acceptance names.
    server.setReceiveDiagnosticsProvider([]() {
        return QJsonArray{
            QJsonObject{{"card", 0}, {"label", "Studio A"}, {"state", "live"}, {"detail", ""},
                        {"restarts", 1}, {"spout_name", "SpoutPut: Studio A"},
                        {"buffer_ms", 120}, {"fps", 59.9}, {"bitrate_kbps", 12000},
                        {"decode_ms", 3.5}, {"log_path", "receiver-0.log"}, {"last_error", ""}},
            QJsonObject{{"card", 1}, {"label", "Guest"}, {"state", "failed"},
                        {"detail", "no first frame within 8000 ms"}, {"restarts", 2},
                        {"last_error", "no first frame within 8000 ms"}},
            QJsonObject{{"card", 2}, {"label", "Idle"}, {"state", "stopped"}, {"detail", ""}},
        };
    });

    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    QVERIFY(server.start(config));

    const QByteArray response = httpRequest(server.port(), authGet("/diagnostics"));
    QCOMPARE(statusCode(response), 200);
    const QJsonObject root = responseObject(response);
    // The send-side document is untouched; only receive[] is added.
    QCOMPARE(root.value("schema").toString(), QString("spout-put-diagnostics-v1"));
    QCOMPARE(root.value("stream").toObject().value("fps").toInt(), 60);

    const QJsonArray cards = root.value("receive").toArray();
    QCOMPARE(cards.size(), 3);
    const QJsonObject live = cards.at(0).toObject();
    QCOMPARE(live.value("label").toString(), QString("Studio A"));
    QCOMPARE(live.value("state").toString(), QString("live"));
    QCOMPARE(live.value("restarts").toInt(), 1);
    QCOMPARE(live.value("spout_name").toString(), QString("SpoutPut: Studio A"));
    QCOMPARE(live.value("buffer_ms").toInt(), 120);
    QCOMPARE(live.value("bitrate_kbps").toInt(), 12000);
    QCOMPARE(live.value("log_path").toString(), QString("receiver-0.log"));

    const QJsonObject failed = cards.at(1).toObject();
    QCOMPARE(failed.value("state").toString(), QString("failed"));
    QCOMPARE(failed.value("detail").toString(), QString("no first frame within 8000 ms"));
    QCOMPARE(failed.value("last_error").toString(), QString("no first frame within 8000 ms"));

    QCOMPARE(cards.at(2).toObject().value("state").toString(), QString("stopped"));
}

void TestLocalControlServer::testDiagnosticsWithoutAReceiverListsAnEmptyArray() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    versus::control::LocalControlServer server;
    server.setDiagnosticsProvider([]() {
        return QByteArray(R"({"ok":true,"schema":"spout-put-diagnostics-v1"})");
    });
    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    QVERIFY(server.start(config));

    // A send-only run still answers, and a consumer can tell "no receiver" from "no answer".
    const QJsonObject root = responseObject(httpRequest(server.port(), authGet("/diagnostics")));
    QVERIFY(root.contains("receive"));
    QCOMPARE(root.value("receive").toArray().size(), 0);
    QCOMPARE(root.value("schema").toString(), QString("spout-put-diagnostics-v1"));
}

void TestLocalControlServer::testIssueReportKeepsItsShape() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const QString logPath = dir.filePath("parent.log");
    QFile log(logPath);
    QVERIFY(log.open(QIODevice::WriteOnly));
    log.write("[info] hello\n[error] boom\n");
    log.close();

    const QString workerLogPath = dir.filePath("worker-0.log");
    QFile workerLog(workerLogPath);
    QVERIFY(workerLog.open(QIODevice::WriteOnly));
    workerLog.write("[info] worker-started\n");
    workerLog.close();

    const QString senderLogPath = dir.filePath("sender-0.log");
    QFile senderLog(senderLogPath);
    QVERIFY(senderLog.open(QIODevice::WriteOnly));
    senderLog.write("[info] sender-started\n");
    senderLog.close();

    versus::control::LocalControlServer server;
    server.setDiagnosticsProvider([senderLogPath]() {
        QJsonObject document{
            {"ok", true},
            {"schema", "spout-put-diagnostics-v1"},
            {"senders", QJsonArray{QJsonObject{{"slot", 0}, {"log_path", senderLogPath}}}},
        };
        return QJsonDocument(document).toJson(QJsonDocument::Compact);
    });
    server.setReceiveDiagnosticsProvider([workerLogPath]() {
        return QJsonArray{QJsonObject{{"card", 0}, {"state", "live"}, {"log_path", workerLogPath}}};
    });
    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    config.reportDir = dir.filePath("reports");
    config.logPath = logPath;
    QVERIFY(server.start(config));

    const QByteArray body = R"({"command":"issue_report","notes":"probe"})";
    const QByteArray response = httpRequest(server.port(), authPost("/commands", body));
    // 201 Created: the command writes a new report file.
    QCOMPARE(statusCode(response), 201);
    const QJsonObject root = responseObject(response);
    QCOMPARE(root.value("command").toString(), QString("issue_report"));

    // The report carries the diagnostics document (now with receive[] inside it) plus its own keys,
    // and it does not grow a second copy of the array at the top level.
    QVERIFY(root.contains("path"));
    // The response names the file; the body is in it.
    QFile written(root.value("path").toString());
    QVERIFY2(written.open(QIODevice::ReadOnly), qPrintable(written.fileName()));
    const QJsonObject report = QJsonDocument::fromJson(written.readAll()).object();
    for (const auto &key : {"schema", "log_tail", "diagnostics", "receiver_logs"}) {
        QVERIFY2(report.contains(key), key);
    }
    QVERIFY2(!report.contains("receive"), "the receive list lives inside diagnostics, not beside it");
    QCOMPARE(report.value("diagnostics").toObject().value("schema").toString(),
             QString("spout-put-diagnostics-v1"));
    const QJsonArray receive = report.value("diagnostics").toObject().value("receive").toArray();
    QCOMPARE(receive.size(), 1);
    QCOMPARE(receive.at(0).toObject().value("state").toString(), QString("live"));
    const QJsonArray receiverLogs = report.value("receiver_logs").toArray();
    QCOMPARE(receiverLogs.size(), 1);
    QVERIFY(receiverLogs.at(0).toObject().value("lines").toArray().last().toString().contains(
        QString("worker-started")));
    // Sender worker logs travel in the same report: the bundle builds logs.senders and a report
    // that keeps only logs.receivers drops the send side on a receive issue.
    const QJsonArray senderLogs = report.value("sender_logs").toArray();
    QCOMPARE(senderLogs.size(), 1);
    QVERIFY(senderLogs.at(0).toObject().value("lines").toArray().last().toString().contains(
        QString("sender-started")));
    // log_tail is the JSON array of lines the report always wrote, not a string.
    const QJsonArray tail = report.value("log_tail").toArray();
    QVERIFY(!tail.isEmpty());
    QVERIFY(tail.last().toString().contains(QString("boom")));
}

void TestLocalControlServer::testPreservesEmbeddedReceiveDiagnostics() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const QString logPath = dir.filePath("parent.log");
    QFile log(logPath);
    QVERIFY(log.open(QIODevice::WriteOnly));
    log.write("[info] gui-parent\n");
    log.close();

    const QString workerLogPath = dir.filePath("gui-worker-0.log");
    QFile workerLog(workerLogPath);
    QVERIFY(workerLog.open(QIODevice::WriteOnly));
    workerLog.write("[info] gui-worker-line\n");
    workerLog.close();

    // GUI mode: VersusApp embeds receive[] directly in diagnosticsProvider_, and
    // receiveDiagnosticsProvider_ is left unset. None of the endpoints may wipe it to [].
    versus::control::LocalControlServer server;
    server.setDiagnosticsProvider([workerLogPath]() {
        QJsonObject doc{
            {"ok", true},
            {"schema", "spout-put-diagnostics-v1"},
            {"receive", QJsonArray{QJsonObject{
                            {"card", 0}, {"state", "live"}, {"log_path", workerLogPath}}}},
        };
        return QJsonDocument(doc).toJson(QJsonDocument::Compact);
    });
    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    config.reportDir = dir.filePath("reports");
    config.logPath = logPath;
    QVERIFY(server.start(config));

    const QJsonObject diag = responseObject(httpRequest(server.port(), authGet("/diagnostics")));
    QCOMPARE(diag.value("receive").toArray().size(), 1);
    QCOMPARE(diag.value("receive").toArray().at(0).toObject().value("state").toString(),
             QString("live"));

    const QJsonObject exportResp = responseObject(
        httpRequest(server.port(), authPost("/commands", R"({"command":"export_diagnostics"})")));
    QVERIFY(exportResp.value("ok").toBool());
    QFile exported(exportResp.value("path").toString());
    QVERIFY(exported.open(QIODevice::ReadOnly));
    const QJsonObject bundle = QJsonDocument::fromJson(exported.readAll()).object();
    QCOMPARE(bundle.value("receive").toArray().size(), 1);
    QCOMPARE(bundle.value("logs").toObject().value("receivers").toArray().size(), 1);

    const QJsonObject reportResp = responseObject(
        httpRequest(server.port(), authPost("/commands", R"({"command":"issue_report"})")));
    QVERIFY(reportResp.value("ok").toBool());
    QFile reportFile(reportResp.value("path").toString());
    QVERIFY(reportFile.open(QIODevice::ReadOnly));
    const QJsonObject report = QJsonDocument::fromJson(reportFile.readAll()).object();
    QCOMPARE(report.value("diagnostics").toObject().value("receive").toArray().size(), 1);
    QCOMPARE(report.value("receiver_logs").toArray().size(), 1);
}
void TestLocalControlServer::testLegacyAuthAliasesStillWork() {
    // The pre-rename credentials stay accepted: a script written before the Spout Put rename must not
    // break. X-Spout-Put-Token and the bearer form are the documented ways in.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    versus::control::LocalControlServer server;
    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    QVERIFY(server.start(config));

    const QByteArray legacyHeader = QByteArray("GET /schema HTTP/1.1\r\n"
                                               "Host: 127.0.0.1\r\n"
                                               "X-Game-Capture-Token: test-token\r\n\r\n");
    QCOMPARE(statusCode(httpRequest(server.port(), legacyHeader)), 200);

    const QByteArray bearer = QByteArray("GET /schema HTTP/1.1\r\n"
                                         "Host: 127.0.0.1\r\n"
                                         "Authorization: Bearer test-token\r\n\r\n");
    QCOMPARE(statusCode(httpRequest(server.port(), bearer)), 200);

    const QByteArray neither = QByteArray("GET /schema HTTP/1.1\r\n"
                                          "Host: 127.0.0.1\r\n"
                                          "X-Game-Capture-Token: wrong\r\n\r\n");
    QCOMPARE(statusCode(httpRequest(server.port(), neither)), 401);
}
void TestLocalControlServer::testExportDiagnosticsCarriesTheReceiveEntries()
{
    // Review 04#9: the export used to pass the app document straight through, so receive[] - and with
    // it every per-worker log tail - was missing from a bundle built while a receiver was running.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString logPath = dir.filePath("parent.log");
    QFile log(logPath);
    QVERIFY(log.open(QIODevice::WriteOnly));
    log.write("[info] hello\n");
    log.close();

    versus::control::LocalControlServer server;
    server.setDiagnosticsProvider(
        []() { return QByteArray(R"({"ok":true,"schema":"spout-put-diagnostics-v1"})"); });
    server.setReceiveDiagnosticsProvider([]() {
        return QJsonArray{QJsonObject{{"card", 0},
                                      {"state", "live"},
                                      {"log_path", "receiver-0.log"},
                                      {"redacted_url", "https://vdo.ninja/?view=probe123"}}};
    });
    versus::control::LocalControlServerConfig config;
    config.token = "test-token";
    config.discoveryPath = dir.filePath("control.json");
    config.reportDir = dir.filePath("reports");
    config.logPath = logPath;
    QVERIFY(server.start(config));

    const QByteArray exportBody = R"({"command":"export_diagnostics"})";
    const QByteArray response = httpRequest(server.port(), authPost("/commands", exportBody));
    QCOMPARE(statusCode(response), 200);
    const QString path = responseObject(response).value("path").toString();
    QVERIFY(!path.isEmpty());
    QFile written(path);
    QVERIFY2(written.open(QIODevice::ReadOnly), qPrintable(path));
    const QJsonObject bundle = QJsonDocument::fromJson(written.readAll()).object();
    QVERIFY2(bundle.contains("receive"), bundle.keys().join(',').toUtf8().constData());
    const QJsonArray receive = bundle.value("receive").toArray();
    QCOMPARE(receive.size(), 1);
    QCOMPARE(receive.at(0).toObject().value("log_path").toString(),
             QString("receiver-0.log"));
}
QTEST_MAIN(TestLocalControlServer)
#include "test_local_control_server.moc"
