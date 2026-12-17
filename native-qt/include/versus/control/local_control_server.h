#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QObject>
#include <QString>

#include <functional>

class QTcpServer;
class QTcpSocket;

namespace versus::control {

struct LocalControlServerConfig {
    quint16 port = 0;
    QString token;
    QString discoveryPath;
    QString logPath;
    QString reportDir;
};

class LocalControlServer : public QObject {
    Q_OBJECT

  public:
    using DiagnosticsProvider = std::function<QByteArray()>;
    using SourcesProvider = std::function<QJsonArray()>;
    using StopCallback = std::function<void()>;
    using QuitCallback = std::function<void()>;
    using RefreshPeerTransportsCallback = std::function<int()>;
    // Receive runtime seam. The server owns no supervisor: the app supplies the /receive body and
    // performs start/stop/restart, which keeps the single supervisor instance in main.cpp. A handler
    // returns an empty string on success, or the named error to send back as a 400.
    using ReceiveSnapshotProvider = std::function<QJsonObject()>;
    using ReceiveCommandHandler =
        std::function<QString(const QString &action, int card, const QString &url)>;
    // The receive[] array for /diagnostics, built by the app from the supervisor. A separate provider
    // from the snapshot one because diagnostics carries stats the card view does not.
    using ReceiveDiagnosticsProvider = std::function<QJsonArray()>;

    explicit LocalControlServer(QObject *parent = nullptr);
    ~LocalControlServer() override;

    bool start(const LocalControlServerConfig &config);
    void stop();

    bool isRunning() const;
    quint16 port() const;
    QString token() const;
    QString discoveryPath() const;

    void setDiagnosticsProvider(DiagnosticsProvider provider);
    void setWindowSourcesProvider(SourcesProvider provider);
    void setCameraSourcesProvider(SourcesProvider provider);
    void setSpoutSourcesProvider(SourcesProvider provider);
    void setAudioInputSourcesProvider(SourcesProvider provider);
    void setStopCallback(StopCallback callback);
    void setQuitCallback(QuitCallback callback);
    void setRefreshPeerTransportsCallback(RefreshPeerTransportsCallback callback);
    void setReceiveSnapshotProvider(ReceiveSnapshotProvider provider);
    void setReceiveCommandHandler(ReceiveCommandHandler handler);
    void setReceiveDiagnosticsProvider(ReceiveDiagnosticsProvider provider);

    static QString defaultDiscoveryPath();
    static QString defaultReportDir();
    static QString generateToken();

  private:
    // The diagnostics document with receive[] merged in: the live route, export_diagnostics and
    // issue_report all read this one.
    QByteArray mergedDiagnostics();
    struct HttpRequest {
        QByteArray method;
        QString path;
        QHash<QByteArray, QByteArray> headers;
        QByteArray body;
    };

    void handleReadyRead(QTcpSocket *socket);
    bool tryParseRequest(QTcpSocket *socket, HttpRequest &request);
    void routeRequest(QTcpSocket *socket, const HttpRequest &request);
    bool isAuthorized(const HttpRequest &request) const;
    void sendJson(QTcpSocket *socket, int status, const QByteArray &body);
    void sendError(QTcpSocket *socket, int status, const QString &message);
    QByteArray healthJson() const;
    QByteArray schemaJson() const;
    QByteArray sourcesJson(const SourcesProvider &provider) const;
    QByteArray recentLogJson(int maxLines) const;
    QByteArray issueReportJson(const QByteArray &requestBody);
    bool writeDiscoveryFile();
    void removeDiscoveryFile();

    QTcpServer *server_ = nullptr;
    LocalControlServerConfig config_;
    DiagnosticsProvider diagnosticsProvider_;
    SourcesProvider windowSourcesProvider_;
    SourcesProvider cameraSourcesProvider_;
    SourcesProvider spoutSourcesProvider_;
    SourcesProvider audioInputSourcesProvider_;
    StopCallback stopCallback_;
    QuitCallback quitCallback_;
    RefreshPeerTransportsCallback refreshPeerTransportsCallback_;
    ReceiveSnapshotProvider receiveSnapshotProvider_;
    ReceiveCommandHandler receiveCommandHandler_;
    ReceiveDiagnosticsProvider receiveDiagnosticsProvider_;
    QHash<QTcpSocket*, QByteArray> buffers_;
    bool discoveryFileWritten_ = false;
    QByteArray discoveryFileContents_;
};

}  // namespace versus::control
