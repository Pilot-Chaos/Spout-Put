#include "versus/control/local_control_server.h"

#include "versus/receiver/support_bundle.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QRandomGenerator>
#include <QSaveFile>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>

#include <algorithm>
#include <utility>

#include <spdlog/spdlog.h>

namespace versus::control {

namespace {

constexpr qsizetype kMaxRequestBytes = 1024 * 1024;
constexpr qsizetype kMaxHeaderBytes = 16 * 1024;
constexpr qsizetype kMaxConnections = 32;
constexpr int kConnectionDeadlineMs = 10000;
constexpr int kDefaultLogLines = 250;

bool isHttpToken(const QByteArray &value) {
    return !value.isEmpty() && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               (c >= '0' && c <= '9') || QByteArray("!#$%&'*+-.^_`|~").contains(c);
    });
}

QByteArray reasonPhrase(int status) {
    switch (status) {
        case 200:
            return "OK";
        case 201:
            return "Created";
        case 400:
            return "Bad Request";
        case 401:
            return "Unauthorized";
        case 404:
            return "Not Found";
        case 409:
            return "Conflict";
        case 500:
            return "Internal Server Error";
        case 503:
            return "Service Unavailable";
        default:
            return "Error";
    }
}

QString appDataPath(const QString &leaf) {
#ifdef _WIN32
    const QString base = qEnvironmentVariable("LOCALAPPDATA");
    QDir dir(base.isEmpty() ? QDir::currentPath() : base);
#else
    QDir dir(QDir::homePath());
#endif
    if (!dir.exists("SpoutPut")) {
        dir.mkpath("SpoutPut");
    }
    dir.cd("SpoutPut");
    return dir.filePath(leaf);
}

bool ensureParentDir(const QString &path) {
    const QFileInfo info(path);
    const QDir parent = info.dir();
    return parent.exists() || QDir().mkpath(parent.absolutePath());
}

bool saveDocument(const QString &path, const QByteArray &bytes) {
    QSaveFile file(path);
    return file.open(QIODevice::WriteOnly) &&
           file.write(bytes) == bytes.size() && file.commit();
}

QJsonDocument jsonDocumentFromBytes(const QByteArray &bytes) {
    QJsonParseError error{};
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &error);
    if (error.error != QJsonParseError::NoError) {
        return {};
    }
    return doc;
}

QByteArray bearerValue(const QByteArray &value) {
    const QByteArray prefix = "Bearer ";
    if (value.size() >= prefix.size() &&
        value.left(prefix.size()).compare(prefix, Qt::CaseInsensitive) == 0) {
        return value.mid(prefix.size()).trimmed();
    }
    return {};
}

QString uniqueReportFileSuffix() {
    // Multiple requests (or publishers) can create reports in one millisecond.
    // Keep the readable timestamp without using it as the report's identity.
    return QDateTime::currentDateTimeUtc().toString("yyyyMMdd-HHmmss-zzz") +
           '-' + QUuid::createUuid().toString(QUuid::WithoutBraces);
}

QJsonArray readLogTail(const QString &path, int maxLines) {
    QJsonArray lines;
    if (path.isEmpty() || maxLines <= 0) {
        return lines;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return lines;
    }

    constexpr qint64 kReadChunkBytes = 64 * 1024;
    constexpr qint64 kMaximumTailBytes = 2 * 1024 * 1024;
    QByteArray tail;
    qint64 position = file.size();
    qsizetype newlineCount = 0;
    while (position > 0 && newlineCount <= maxLines && tail.size() < kMaximumTailBytes) {
        const qint64 remainingCapacity = kMaximumTailBytes - tail.size();
        const qint64 bytesToRead = std::min({position, kReadChunkBytes, remainingCapacity});
        position -= bytesToRead;
        if (!file.seek(position)) {
            return {};
        }
        const QByteArray chunk = file.read(bytesToRead);
        if (chunk.size() != bytesToRead) {
            return {};
        }
        newlineCount += chunk.count('\n');
        tail.prepend(chunk);
    }

    if (position > 0) {
        const qsizetype firstCompleteLine = tail.indexOf('\n');
        if (firstCompleteLine < 0) {
            return lines;
        }
        tail.remove(0, firstCompleteLine + 1);
    }

    QStringList tailLines = QString::fromUtf8(tail).split('\n');
    if (!tailLines.isEmpty() && tailLines.constLast().isEmpty()) {
        tailLines.removeLast();
    }
    const qsizetype firstLine = std::max<qsizetype>(0, tailLines.size() - maxLines);
    for (qsizetype i = firstLine; i < tailLines.size(); ++i) {
        QString line = tailLines.at(i);
        if (line.endsWith('\r')) {
            line.chop(1);
        }
        lines.append(line);
    }
    return lines;
}

}  // namespace

LocalControlServer::LocalControlServer(QObject *parent)
    : QObject(parent),
      server_(new QTcpServer(this)) {
    connect(server_, &QTcpServer::newConnection, this, [this]() {
        while (server_->hasPendingConnections()) {
            QTcpSocket *socket = server_->nextPendingConnection();
            if (buffers_.size() >= kMaxConnections) {
                socket->abort();
                socket->deleteLater();
                continue;
            }
            socket->setReadBufferSize(64 * 1024);
            buffers_.insert(socket, {});
            // An absolute deadline also bounds slow trickles and stalled readers.
            // The timer belongs to this socket and is canceled when it is deleted.
            QTimer::singleShot(kConnectionDeadlineMs, socket, [socket]() { socket->abort(); });
            connect(socket, &QTcpSocket::readyRead, this, [this, socket]() {
                handleReadyRead(socket);
            });
            connect(socket, &QTcpSocket::disconnected, this, [this, socket]() {
                buffers_.remove(socket);
                socket->deleteLater();
            });
        }
    });
}

LocalControlServer::~LocalControlServer() {
    stop();
}

bool LocalControlServer::start(const LocalControlServerConfig &config) {
    if (server_->isListening()) {
        return true;
    }

    config_ = config;
    if (config_.token.isEmpty()) {
        config_.token = generateToken();
    }
    if (config_.discoveryPath.isEmpty()) {
        config_.discoveryPath = defaultDiscoveryPath();
    }
    if (config_.reportDir.isEmpty()) {
        config_.reportDir = defaultReportDir();
    }

    if (!server_->listen(QHostAddress::LocalHost, config_.port)) {
        spdlog::warn("[LocalControl] Failed to listen on 127.0.0.1:{} ({})",
                     config_.port,
                     server_->errorString().toStdString());
        return false;
    }

    discoveryFileWritten_ = writeDiscoveryFile();
    if (!discoveryFileWritten_) {
        spdlog::warn("[LocalControl] Started but failed to write discovery file");
    }
    spdlog::info("[LocalControl] Listening on http://127.0.0.1:{} discovery={}",
                 port(),
                 config_.discoveryPath.toStdString());
    return true;
}

void LocalControlServer::stop() {
    if (!server_) {
        return;
    }
    if (server_->isListening()) {
        server_->close();
    }
    const auto sockets = buffers_.keys();
    for (QTcpSocket *socket : sockets) {
        if (socket) {
            socket->abort();
        }
    }
    buffers_.clear();
    removeDiscoveryFile();
}

void LocalControlServer::setReceiveSnapshotProvider(ReceiveSnapshotProvider provider) {
    receiveSnapshotProvider_ = std::move(provider);
}

void LocalControlServer::setReceiveCommandHandler(ReceiveCommandHandler handler) {
    receiveCommandHandler_ = std::move(handler);
}

void LocalControlServer::setReceiveDiagnosticsProvider(ReceiveDiagnosticsProvider provider) {
    receiveDiagnosticsProvider_ = std::move(provider);
}


bool LocalControlServer::isRunning() const {
    return server_ && server_->isListening();
}

quint16 LocalControlServer::port() const {
    return server_ ? server_->serverPort() : 0;
}

QString LocalControlServer::token() const {
    return config_.token;
}

QString LocalControlServer::discoveryPath() const {
    return config_.discoveryPath;
}

void LocalControlServer::setDiagnosticsProvider(DiagnosticsProvider provider) {
    diagnosticsProvider_ = std::move(provider);
}

void LocalControlServer::setWindowSourcesProvider(SourcesProvider provider) {
    windowSourcesProvider_ = std::move(provider);
}

void LocalControlServer::setCameraSourcesProvider(SourcesProvider provider) {
    cameraSourcesProvider_ = std::move(provider);
}

void LocalControlServer::setSpoutSourcesProvider(SourcesProvider provider) {
    spoutSourcesProvider_ = std::move(provider);
}

void LocalControlServer::setAudioInputSourcesProvider(SourcesProvider provider) {
    audioInputSourcesProvider_ = std::move(provider);
}

void LocalControlServer::setStopCallback(StopCallback callback) {
    stopCallback_ = std::move(callback);
}

void LocalControlServer::setQuitCallback(QuitCallback callback) {
    quitCallback_ = std::move(callback);
}

void LocalControlServer::setRefreshPeerTransportsCallback(RefreshPeerTransportsCallback callback) {
    refreshPeerTransportsCallback_ = std::move(callback);
}

QString LocalControlServer::defaultDiscoveryPath() {
    return appDataPath("control.json");
}

QString LocalControlServer::defaultReportDir() {
    return appDataPath("reports");
}

QString LocalControlServer::generateToken() {
    QByteArray bytes;
    bytes.reserve(32);
    for (int i = 0; i < 4; ++i) {
        const quint64 value = QRandomGenerator::global()->generate64();
        bytes.append(QByteArray::number(static_cast<qulonglong>(value), 16).rightJustified(16, '0'));
    }
    return QString::fromLatin1(bytes);
}

void LocalControlServer::handleReadyRead(QTcpSocket *socket) {
    if (!socket) {
        return;
    }
    auto buffer = buffers_.find(socket);
    if (buffer == buffers_.end()) {
        return;
    }
    buffer->append(socket->read(kMaxRequestBytes - buffer->size() + 1));
    if (buffer->size() > kMaxRequestBytes) {
        sendError(socket, 400, "Request too large");
        return;
    }

    HttpRequest request;
    if (!tryParseRequest(socket, request)) {
        return;
    }
    routeRequest(socket, request);
}

bool LocalControlServer::tryParseRequest(QTcpSocket *socket, HttpRequest &request) {
    QByteArray &buffer = buffers_[socket];
    const qsizetype headerEnd = buffer.indexOf("\r\n\r\n");
    if (headerEnd > kMaxHeaderBytes || (headerEnd < 0 && buffer.size() > kMaxHeaderBytes)) {
        sendError(socket, 400, "Headers too large");
        return false;
    }
    if (headerEnd < 0) {
        return false;
    }

    const QByteArray headerBytes = buffer.left(headerEnd);
    QList<QByteArray> lines = headerBytes.split('\n');
    if (lines.empty()) {
        sendError(socket, 400, "Malformed HTTP request");
        return false;
    }

    for (qsizetype i = 0; i < lines.size(); ++i) {
        if (i < lines.size() - 1) {
            if (!lines[i].endsWith('\r')) {
                sendError(socket, 400, "Malformed HTTP line ending");
                return false;
            }
            lines[i].chop(1);
        }
    }
    const QList<QByteArray> requestLine = lines[0].split(' ');
    if (requestLine.size() != 3 || !isHttpToken(requestLine[0]) ||
        !requestLine[1].startsWith('/') ||
        std::any_of(requestLine[1].begin(), requestLine[1].end(), [](unsigned char c) { return c <= 0x20 || c == 0x7f; }) ||
        (requestLine[2] != "HTTP/1.1" && requestLine[2] != "HTTP/1.0")) {
        sendError(socket, 400, "Malformed HTTP request line");
        return false;
    }

    request.method = requestLine[0];
    request.path = QString::fromUtf8(requestLine[1]);
    for (int i = 1; i < lines.size(); ++i) {
        const QByteArray &line = lines[i];
        const qsizetype colon = line.indexOf(':');
        if (colon <= 0 || !isHttpToken(line.left(colon)) ||
            std::any_of(line.begin() + colon + 1, line.end(), [](unsigned char c) {
                return (c < 0x20 && c != '\t') || c == 0x7f;
            })) {
            sendError(socket, 400, "Malformed HTTP header");
            return false;
        }
        const QByteArray name = line.left(colon).toLower();
        if ((name == "content-length" || name == "authorization" || name == "x-spout-put-token" || name == "x-game-capture-token" || name == "host") &&
            request.headers.contains(name)) {
            sendError(socket, 400, "Duplicate HTTP framing or authentication header");
            return false;
        }
        request.headers.insert(name, line.mid(colon + 1).trimmed());
    }

    // This API accepts fixed-length bodies only. Never interpret unsupported
    // transfer coding or invalid lengths as an empty request body.
    if (request.headers.contains("transfer-encoding")) {
        sendError(socket, 400, "Transfer-Encoding is not supported");
        return false;
    }
    qint64 contentLength = 0;
    if (request.headers.contains("content-length")) {
        const QByteArray value = request.headers.value("content-length");
        bool valid = false;
        contentLength = value.toLongLong(&valid);
        if (!valid || value.isEmpty() ||
            !std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; })) {
            sendError(socket, 400, "Invalid Content-Length");
            return false;
        }
    }
    if (contentLength > kMaxRequestBytes - headerEnd - 4) {
        sendError(socket, 400, "Request too large");
        return false;
    }
    const qsizetype totalNeeded = headerEnd + 4 + static_cast<qsizetype>(contentLength);
    if (buffer.size() < totalNeeded) {
        return false;
    }
    request.body = buffer.mid(headerEnd + 4, static_cast<qsizetype>(contentLength));
    buffer.remove(0, totalNeeded);
    return true;
}

void LocalControlServer::routeRequest(QTcpSocket *socket, const HttpRequest &request) {
    const QUrl url(request.path);
    const QString path = url.path();

    if (request.method == "GET" && path == "/health") {
        sendJson(socket, 200, healthJson());
        return;
    }

    if (!isAuthorized(request)) {
        sendError(socket, 401, "Missing or invalid local control token");
        return;
    }

    if (request.method == "GET" && path == "/diagnostics") {
        if (!diagnosticsProvider_) {
            sendError(socket, 500, "Diagnostics provider unavailable");
            return;
        }
        sendJson(socket, 200, mergedDiagnostics());
        return;
    }

    if (request.method == "GET" && path == "/receive") {
        if (!receiveSnapshotProvider_) {
            sendError(socket, 503, "Receive runtime is not available in this mode");
            return;
        }
        // The provider owns the schema; the server owns only the envelope, so the card fields stay in
        // one place instead of being re-derived here.
        QJsonObject payload = receiveSnapshotProvider_();
        payload["ok"] = true;
        payload["schema"] = "spout-put-receive-v1";
        sendJson(socket, 200, QJsonDocument(payload).toJson(QJsonDocument::Compact));
        return;
    }

    if (request.method == "GET" && path == "/schema") {
        sendJson(socket, 200, schemaJson());
        return;
    }

    if (request.method == "GET" && path == "/sources/windows") {
        sendJson(socket, 200, sourcesJson(windowSourcesProvider_));
        return;
    }
    if (request.method == "GET" && path == "/sources/cameras") {
        sendJson(socket, 200, sourcesJson(cameraSourcesProvider_));
        return;
    }
    if (request.method == "GET" && path == "/sources/spout") {
        sendJson(socket, 200, sourcesJson(spoutSourcesProvider_));
        return;
    }
    if (request.method == "GET" && path == "/sources/audio-inputs") {
        sendJson(socket, 200, sourcesJson(audioInputSourcesProvider_));
        return;
    }
    if (request.method == "GET" && path == "/logs/recent") {
        const QUrlQuery query(url);
        const int lines = std::clamp(query.hasQueryItem("lines")
                                         ? query.queryItemValue("lines").toInt()
                                         : kDefaultLogLines,
                                     1,
                                     2000);
        sendJson(socket, 200, recentLogJson(lines));
        return;
    }
    if (request.method == "POST" && path == "/commands") {
        const QJsonDocument doc = jsonDocumentFromBytes(request.body);
        if (!doc.isObject()) {
            sendError(socket, 400, "Expected JSON object command body");
            return;
        }
        const QJsonObject body = doc.object();
        const QString command = body.value("command").toString().trimmed();
        if (command == "stop") {
            if (stopCallback_) {
                stopCallback_();
            }
            sendJson(socket, 200, R"({"ok":true,"command":"stop"})");
            return;
        }
        if (command == "quit") {
            sendJson(socket, 200, R"({"ok":true,"command":"quit"})");
            QTimer::singleShot(100, this, [this]() {
                if (quitCallback_) {
                    quitCallback_();
                } else {
                    QCoreApplication::quit();
                }
            });
            return;
        }
        if (command == "receive_start" || command == "receive_stop" || command == "receive_restart") {
            if (!receiveCommandHandler_) {
                sendError(socket, 503, "Receive runtime is not available in this mode");
                return;
            }
            // `card` names which receive card; absent means the first one, which is the only one a
            // headless run creates. A non-number is refused rather than silently treated as 0.
            int cardIndex = 0;
            if (body.contains("card")) {
                const QJsonValue cardValue = body.value("card");
                if (!cardValue.isDouble()) {
                    sendError(socket, 400, "receive card must be a number");
                    return;
                }
                cardIndex = cardValue.toInt(-1);
                if (cardIndex < 0) {
                    sendError(socket, 400, "receive card must be zero or greater");
                    return;
                }
            }
            const QString url = body.value("url").toString().trimmed();
            // Start needs a link; stop and restart act on a card that already exists.
            if (command == "receive_start" && url.isEmpty()) {
                sendError(socket, 400, "receive_start requires a url");
                return;
            }
            const QString error = receiveCommandHandler_(command, cardIndex, url);
            if (!error.isEmpty()) {
                sendError(socket, 400, error);
                return;
            }
            QJsonObject response{{"ok", true}, {"command", command}, {"card", cardIndex}};
            sendJson(socket, 200, QJsonDocument(response).toJson(QJsonDocument::Compact));
            return;
        }
        if (command == "export_diagnostics") {
            if (!diagnosticsProvider_) {
                sendError(socket, 500, "Diagnostics provider unavailable");
                return;
            }
            // Confine output to config_.reportDir. This command creates parent
            // directories and overwrites the target, so a caller-supplied path
            // with a separator or ".." would write anywhere the user can.
            const QString requested = body.value("path").toString().trimmed();
            QString pathOut;
            if (requested.isEmpty()) {
                QDir().mkpath(config_.reportDir);
                pathOut = QDir(config_.reportDir).filePath(QString("diagnostics-%1.json").arg(uniqueReportFileSuffix()));
            } else if (requested != QFileInfo(requested).fileName() ||
                       !requested.endsWith(".json", Qt::CaseInsensitive)) {
                sendError(socket, 400, "Diagnostics path must be a plain .json file name inside the report directory");
                return;
            } else {
                QDir().mkpath(config_.reportDir);
                pathOut = QDir(config_.reportDir).filePath(requested);
            }
            if (!ensureParentDir(pathOut)) {
                sendError(socket, 500, "Could not create diagnostics output directory");
                return;
            }
            // The export is a support bundle: receive state plus bounded tails of the parent log
            // and of every worker log the diagnostics name, so one file is enough to send back.
            const QJsonObject bundle =
                QJsonDocument::fromJson(versus::diagnostics::buildSupportBundle(
                                            mergedDiagnostics(), config_.logPath, 500))
                    .object();
            if (!saveDocument(pathOut,
                    QJsonDocument(bundle).toJson(QJsonDocument::Indented) + '\n')) {
                sendError(socket, 500, "Could not write diagnostics file");
                return;
            }
            QJsonObject response{{"ok", true}, {"command", command}, {"path", pathOut}};
            sendJson(socket, 200, QJsonDocument(response).toJson(QJsonDocument::Compact));
            return;
        }
        if (command == "refresh_peer_transports") {
            if (!refreshPeerTransportsCallback_) {
                sendError(socket, 500, "Peer transport refresh callback unavailable");
                return;
            }
            const int acceptedPeerCount = refreshPeerTransportsCallback_();
            QJsonObject response{
                {"ok", acceptedPeerCount > 0},
                {"command", command},
                {"accepted_peer_count", acceptedPeerCount},
            };
            sendJson(socket,
                     acceptedPeerCount > 0 ? 200 : 409,
                     QJsonDocument(response).toJson(QJsonDocument::Compact));
            return;
        }
        if (command == "issue_report") {
            const QByteArray response = issueReportJson(request.body);
            const QJsonDocument responseDoc = jsonDocumentFromBytes(response);
            const bool created = responseDoc.isObject() && responseDoc.object().value("ok").toBool();
            sendJson(socket, created ? 201 : 500, response);
            return;
        }
        sendError(socket, 400, "Unknown command");
        return;
    }

    sendError(socket, 404, "Unknown local control endpoint");
}

bool LocalControlServer::isAuthorized(const HttpRequest &request) const {
    if (config_.token.isEmpty()) {
        return false;
    }
    const QByteArray authToken = bearerValue(request.headers.value("authorization"));
    if (QString::fromUtf8(authToken) == config_.token) {
        return true;
    }
    // Primary credential header. X-Game-Capture-Token is the pre-Spout-Put name and stays accepted so
    // an existing script keeps working; it is documented as a compatibility alias, not the way in.
    const QByteArray tokenHeader = request.headers.value("x-spout-put-token");
    const QByteArray legacyTokenHeader = request.headers.value("x-game-capture-token");
    return QString::fromUtf8(tokenHeader.isEmpty() ? legacyTokenHeader : tokenHeader) ==
           config_.token;
}

void LocalControlServer::sendJson(QTcpSocket *socket, int status, const QByteArray &body) {
    // Exactly one request per connection, including while a response drains.
    disconnect(socket, &QTcpSocket::readyRead, this, nullptr);
    buffers_[socket].clear();
    const QByteArray response =
        "HTTP/1.1 " + QByteArray::number(status) + " " + reasonPhrase(status) + "\r\n"
        "Content-Type: application/json; charset=utf-8\r\n"
        "Cache-Control: no-store\r\n"
        "Connection: close\r\n"
        "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" +
        body;
    socket->write(response);
    socket->disconnectFromHost();
}

void LocalControlServer::sendError(QTcpSocket *socket, int status, const QString &message) {
    QJsonObject error{{"ok", false}, {"error", message}};
    sendJson(socket, status, QJsonDocument(error).toJson(QJsonDocument::Compact));
}

QByteArray LocalControlServer::healthJson() const {
    QJsonObject health{
        {"ok", true},
        {"schema", "spout-put-local-control-v1"},
        {"pid", QCoreApplication::applicationPid()},
        {"version", QString(APP_VERSION)},
        {"port", static_cast<int>(port())},
        {"auth", "bearer"},
    };
    return QJsonDocument(health).toJson(QJsonDocument::Compact);
}

QByteArray LocalControlServer::mergedDiagnostics()
{
    // One document, one place that adds receive[]: the live route, the export and the issue report all
    // read this, so a worker's entry (and therefore its log tail) cannot be present in one and missing
    // from another. Preserve an existing receive[] array (e.g. GUI mode via VersusApp) when no
    // separate receiveDiagnosticsProvider_ is installed.
    QJsonObject document = QJsonDocument::fromJson(diagnosticsProvider_()).object();
    if (receiveDiagnosticsProvider_) {
        document["receive"] = receiveDiagnosticsProvider_();
    } else if (!document.contains("receive") || !document.value("receive").isArray()) {
        document["receive"] = QJsonArray{};
    }
    return QJsonDocument(document).toJson(QJsonDocument::Compact);
}
QByteArray LocalControlServer::schemaJson() const {
    QJsonObject root;
    root["ok"] = true;
    root["schema"] = "spout-put-local-control-v1";
    root["transport"] = "http-json-loopback";
    root["auth"] = "X-Spout-Put-Token: <token> (or Authorization: Bearer <token>)";
    root["notes"] = "Local control is opt-in, bound to 127.0.0.1, and intended for same-user automation.";
    root["endpoints"] = QJsonArray{
        QJsonObject{{"method", "GET"}, {"path", "/health"}, {"auth_required", false}},
        QJsonObject{{"method", "GET"}, {"path", "/schema"}, {"auth_required", true}},
        QJsonObject{{"method", "GET"}, {"path", "/diagnostics"}, {"auth_required", true}},
        QJsonObject{{"method", "GET"}, {"path", "/sources/windows"}, {"auth_required", true}},
        QJsonObject{{"method", "GET"}, {"path", "/sources/cameras"}, {"auth_required", true}},
        QJsonObject{{"method", "GET"}, {"path", "/sources/spout"}, {"auth_required", true}},
        QJsonObject{{"method", "GET"}, {"path", "/sources/audio-inputs"}, {"auth_required", true}},
        QJsonObject{{"method", "GET"}, {"path", "/logs/recent?lines=250"}, {"auth_required", true}},
        QJsonObject{{"method", "POST"}, {"path", "/commands"}, {"auth_required", true}},
        QJsonObject{{"method", "GET"}, {"path", "/receive"}, {"auth_required", true}},
    };
    root["commands"] = QJsonArray{
        QJsonObject{
            {"command", "stop"},
            {"description", "Stop the active stream and capture without closing the app."},
            {"body", QJsonObject{{"command", "stop"}}},
        },
        QJsonObject{
            {"command", "quit"},
            {"description", "Stop capture/stream state through the app callback, then quit the process."},
            {"body", QJsonObject{{"command", "quit"}}},
        },
        QJsonObject{
            {"command", "export_diagnostics"},
            {"description", "Write the current diagnostics JSON to the provided path or the default reports folder."},
            {"body", QJsonObject{{"command", "export_diagnostics"}, {"path", "<optional-path>"}}},
        },
        QJsonObject{
            {"command", "refresh_peer_transports"},
            {"description", "Rebuild each active peer transport while preserving its logical VDO.Ninja peer session."},
            {"body", QJsonObject{{"command", "refresh_peer_transports"}}},
        },
        QJsonObject{
            {"command", "issue_report"},
            {"description", "Write diagnostics, recent logs, and optional notes to a report JSON file."},
            {"body", QJsonObject{{"command", "issue_report"}, {"notes", "<optional-notes>"}}},
        },
        QJsonObject{
            {"command", "receive_start"},
            {"description", "Start the receive card at `card` with the given VDO.Ninja `url`."},
            {"body", QJsonObject{{"command", "receive_start"}, {"card", 0}, {"url", "https://vdo.ninja/?view=<id>"}}},
        },
        QJsonObject{
            {"command", "receive_stop"},
            {"description", "Stop the receive card at `card` through the supervisor."},
            {"body", QJsonObject{{"command", "receive_stop"}, {"card", 0}}},
        },
        QJsonObject{
            {"command", "receive_restart"},
            {"description", "Restart the receive card at `card` through the supervisor."},
            {"body", QJsonObject{{"command", "receive_restart"}, {"card", 0}}},
        },
    };
    root["receive_schema"] = QJsonObject{
        {"schema", "spout-put-receive-v1"},
        {"cards", "array"},
        {"card_fields", QJsonArray{"index", "label", "state", "detail", "spout_name",
                                   "audio_device", "buffer_ms", "redacted_url", "auto_start"}},
        {"states", QJsonArray{"stopped", "starting", "live", "failed"}},
    };
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

QByteArray LocalControlServer::sourcesJson(const SourcesProvider &provider) const {
    QJsonObject root{{"ok", true}, {"sources", provider ? provider() : QJsonArray{}}};
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

QByteArray LocalControlServer::recentLogJson(int maxLines) const {
    QJsonObject root{
        {"ok", true},
        {"path", config_.logPath},
        {"lines", readLogTail(config_.logPath, maxLines)},
    };
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

QByteArray LocalControlServer::issueReportJson(const QByteArray &requestBody) {
    const QJsonDocument commandDoc = jsonDocumentFromBytes(requestBody);
    const QJsonObject command = commandDoc.isObject() ? commandDoc.object() : QJsonObject{};
    if (!QDir(config_.reportDir).exists() && !QDir().mkpath(config_.reportDir)) {
        QJsonObject error{{"ok", false}, {"error", "Could not create issue report directory"}, {"path", config_.reportDir}};
        return QJsonDocument(error).toJson(QJsonDocument::Compact);
    }
    const QString reportPath = QDir(config_.reportDir).filePath(QString("issue-report-%1.json").arg(uniqueReportFileSuffix()));

    QJsonObject report;
    report["schema"] = "spout-put-issue-report-v1";
    report["generated_utc"] = QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    report["notes"] = command.value("notes").toString();
    report["log_path"] = config_.logPath;
    report["log_tail"] = readLogTail(config_.logPath, kDefaultLogLines);

    // One provider call, one diagnostics document, one copy of every log tail. Calling the empty
    // provider threw std::bad_function_call, and calling it twice embedded the whole document (and
    // the parent tail inside it) again under "support".
    if (diagnosticsProvider_) {
        const QByteArray diagnosticsBytes = mergedDiagnostics();
        const QJsonObject bundle =
            QJsonDocument::fromJson(
                versus::diagnostics::buildSupportBundle(diagnosticsBytes, config_.logPath, 500))
                .object();
        // The per-worker tails are the only part of the bundle this report does not already have:
        // log_tail carries the parent log, diagnostics carries the document.
        report["receiver_logs"] = bundle.value(QStringLiteral("logs"))
                                     .toObject()
                                     .value(QStringLiteral("receivers"))
                                     .toArray();
        const QJsonDocument diagnosticsDoc = jsonDocumentFromBytes(diagnosticsBytes);
        report["diagnostics"] =
            diagnosticsDoc.isObject() ? diagnosticsDoc.object() : QJsonObject{};
    }

    QFile file(reportPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        QJsonObject error{{"ok", false}, {"error", "Could not write issue report"}, {"path", reportPath}};
        return QJsonDocument(error).toJson(QJsonDocument::Compact);
    }
    const QByteArray reportBytes = QJsonDocument(report).toJson(QJsonDocument::Indented);
    if (file.write(reportBytes) != reportBytes.size() ||
        file.write("\n") != 1 ||
        !file.flush()) {
        file.close();
        QFile::remove(reportPath);
        QJsonObject error{{"ok", false}, {"error", "Could not write issue report"}, {"path", reportPath}};
        return QJsonDocument(error).toJson(QJsonDocument::Compact);
    }

    QJsonObject response{{"ok", true}, {"command", "issue_report"}, {"path", reportPath}};
    return QJsonDocument(response).toJson(QJsonDocument::Compact);
}

bool LocalControlServer::writeDiscoveryFile() {
    if (config_.discoveryPath.isEmpty() || !ensureParentDir(config_.discoveryPath)) {
        return false;
    }
    // Serialize replacement and ownership-checked cleanup across app instances.
    QLockFile lock(config_.discoveryPath + ".lock");
    if (!lock.tryLock(100)) {
        return false;
    }
    QJsonObject root{
        {"schema", "spout-put-local-control-v1"},
        {"pid", QCoreApplication::applicationPid()},
        {"version", QString(APP_VERSION)},
        {"host", "127.0.0.1"},
        {"port", static_cast<int>(port())},
        {"base_url", QString("http://127.0.0.1:%1").arg(port())},
        {"token", config_.token},
        {"auth_header", "X-Spout-Put-Token: <token> (or Authorization: Bearer <token>)"},
        {"legacy_auth_header", "X-Game-Capture-Token: <token>"},
        {"created_utc", QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)},
        {"endpoints", QJsonArray{
            "/health",
            "/diagnostics",
            "/schema",
            "/sources/windows",
            "/sources/cameras",
            "/sources/spout",
            "/sources/audio-inputs",
            "/receive",
            "/logs/recent",
            "/commands",
        }},
        {"commands", QJsonArray{"stop", "quit", "export_diagnostics", "refresh_peer_transports",
                                "issue_report", "receive_start", "receive_stop", "receive_restart"}},
        {"receive_schema", QJsonObject{
             {"schema", "spout-put-receive-v1"},
             {"cards", "array"},
             {"card_fields", QJsonArray{"index", "label", "state", "detail", "spout_name",
                                                "audio_device", "buffer_ms", "redacted_url",
                                                "auto_start"}},
             {"states", QJsonArray{"stopped", "starting", "live", "failed"}},
         }},
    };
    const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Indented) + '\n';
    if (!saveDocument(config_.discoveryPath, bytes)) {
        return false;
    }
    discoveryFileContents_ = bytes;
    return true;
}

void LocalControlServer::removeDiscoveryFile() {
    if (config_.discoveryPath.isEmpty() || !discoveryFileWritten_) {
        return;
    }
    discoveryFileWritten_ = false;
    QLockFile lock(config_.discoveryPath + ".lock");
    if (!lock.tryLock(100)) {
        return;
    }
    QFile file(config_.discoveryPath);
    if (!file.open(QIODevice::ReadOnly)) {
        return;
    }
    const bool ownsFile = file.readAll() == discoveryFileContents_;
    file.close();
    if (ownsFile) {
        QFile::remove(config_.discoveryPath);
    }
}

}  // namespace versus::control
