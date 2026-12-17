#include "versus/receiver/support_bundle.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>

#include <algorithm>
#include <deque>

namespace versus::diagnostics {

namespace {

// Last `maxLines` lines of a file, read from the end so a 512 MB parent log is not loaded whole.
QJsonArray readTail(const QString &path, int maxLines, QString *error)
{
    QJsonArray lines;
    if (path.isEmpty()) {
        return lines;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error != nullptr) {
            *error = QStringLiteral("cannot open %1").arg(path);
        }
        return lines;
    }
    const qint64 limit = qint64{512} * 1024;
    const qint64 size = file.size();
    const qint64 start = std::max<qint64>(0, size - limit);
    file.seek(start);
    QByteArray chunk = file.read(limit);
    if (start > 0) {
        // Drop the first, probably partial, line.
        const int newline = chunk.indexOf('\n');
        chunk = newline >= 0 ? chunk.mid(newline + 1) : QByteArray();
    }
    const QList<QByteArray> all = chunk.split('\n');
    std::deque<QByteArray> tail;
    for (QByteArray line : all) {
        // spdlog writes CRLF on Windows, and a tail that keeps the CR puts it inside every JSON
        // string a tester then reads.
        if (line.endsWith('\r')) {
            line.chop(1);
        }
        if (line.isEmpty()) {
            continue;
        }
        tail.push_back(line);
        while (static_cast<int>(tail.size()) > maxLines) {
            tail.pop_front();
        }
    }
    for (const QByteArray &line : tail) {
        lines.append(QString::fromUtf8(line));
    }
    return lines;
}

}  // namespace

QByteArray buildSupportBundle(const QByteArray &diagnosticsJson, const QString &parentLogPath,
                              int maxLinesPerLog)
{
    QJsonObject root = QJsonDocument::fromJson(diagnosticsJson).object();
    if (root.isEmpty()) {
        // Never silently produce a bundle without diagnostics: keep whatever came in as a string so
        // the report still carries it.
        root.insert(QStringLiteral("diagnostics_unparsed"),
                    QString::fromUtf8(diagnosticsJson.left(qsizetype{64} * 1024)));
    }
    const int bound = std::clamp(maxLinesPerLog, 1, 2000);

    QJsonObject logs;
    QString parentError;
    logs.insert(QStringLiteral("parent_path"), parentLogPath);
    logs.insert(QStringLiteral("parent"), readTail(parentLogPath, bound, &parentError));
    if (!parentError.isEmpty()) {
        logs.insert(QStringLiteral("parent_error"), parentError);
    }

    QJsonArray receivers;
    const QJsonArray receive = root.value(QStringLiteral("receive")).toArray();
    for (const QJsonValue value : receive) {
        const QJsonObject card = value.toObject();
        QJsonObject entry;
        entry.insert(QStringLiteral("card"), card.value(QStringLiteral("card")).toInt(-1));
        const QString logPath = card.value(QStringLiteral("log_path")).toString();
        entry.insert(QStringLiteral("path"), logPath);
        QString error;
        entry.insert(QStringLiteral("lines"), readTail(logPath, bound, &error));
        if (!error.isEmpty()) {
            entry.insert(QStringLiteral("error"), error);
        }
        receivers.append(entry);
    }
    logs.insert(QStringLiteral("receivers"), receivers);

    QJsonArray senders;
    const QJsonArray sendList = root.value(QStringLiteral("senders")).toArray();
    for (const QJsonValue value : sendList) {
        const QJsonObject sender = value.toObject();
        QJsonObject entry;
        entry.insert(QStringLiteral("slot"), sender.value(QStringLiteral("slot")).toInt(-1));
        const QString logPath = sender.value(QStringLiteral("log_path")).toString();
        entry.insert(QStringLiteral("path"), logPath);
        QString error;
        entry.insert(QStringLiteral("lines"), readTail(logPath, bound, &error));
        if (!error.isEmpty()) {
            entry.insert(QStringLiteral("error"), error);
        }
        senders.append(entry);
    }
    logs.insert(QStringLiteral("senders"), senders);

    root.insert(QStringLiteral("logs"), logs);
    return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

}  // namespace versus::diagnostics
