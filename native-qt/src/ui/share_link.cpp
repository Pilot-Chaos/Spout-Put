#include "versus/ui/share_link.h"

#include "versus/signaling/vdo_signaling.h"

#include <QUrl>
#include <QUrlQuery>
#include <QUuid>

namespace versus::ui::share {

namespace {

QString encode(const QString &value)
{
    return QString::fromLatin1(QUrl::toPercentEncoding(value));
}

bool looksLikeVdoHost(const QUrl &url)
{
    const QString host = url.host();
    return host.compare(QStringLiteral("vdo.ninja"), Qt::CaseInsensitive) == 0 ||
           host.endsWith(QStringLiteral(".vdo.ninja"), Qt::CaseInsensitive);
}

}  // namespace

QString sanitizeStreamId(const QString &value)
{
    return QString::fromStdString(
        versus::signaling::VdoSignaling::sanitizeStreamId(value.toStdString()));
}

Link parseLink(const QString &text)
{
    Link link;
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) return link;

    const bool looksLikeUrl = trimmed.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive) ||
                              trimmed.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive) ||
                              trimmed.contains(QStringLiteral("vdo.ninja/"), Qt::CaseInsensitive);
    if (!looksLikeUrl) {
        link.streamId = trimmed;
        link.valid = true;
        return link;
    }

    QUrl url(trimmed);
    if (!url.isValid() || !looksLikeVdoHost(url)) return link;

    link.isUrl = true;
    const QUrlQuery query(url.query(QUrl::FullyEncoded).replace(QLatin1Char('+'),
                                                               QStringLiteral("%20")));
    const auto value = [&query](const char *key) {
        return query.queryItemValue(QString::fromLatin1(key), QUrl::FullyDecoded).trimmed();
    };

    link.streamId = value("push");
    if (link.streamId.isEmpty()) link.streamId = value("view");
    if (link.streamId.isEmpty()) link.streamId = value("streamid");
    link.room = value("room");
    link.password = value("password");
    link.valid = !link.streamId.isEmpty();
    return link;
}

QString viewerUrlFor(const Link &link, const AudioParams &audio)
{
    const QString sanitizedId = sanitizeStreamId(link.streamId);
    if (sanitizedId.isEmpty()) return {};

    QString url = QStringLiteral("https://vdo.ninja/?view=") + encode(sanitizedId);
    if (!link.room.isEmpty()) {
        url += QStringLiteral("&room=") + encode(link.room) + QStringLiteral("&solo");
    }
    if (link.password == QStringLiteral("false")) {
        url += QStringLiteral("&password=false");
    } else if (!link.password.isEmpty()) {
        url += QStringLiteral("&password=") + encode(link.password);
    }

    url += audio.channels == 1
        ? QStringLiteral("&stereo=0")
        : audio.channels == 6 ? QStringLiteral("&stereo=4") : QStringLiteral("&stereo=1");
    url += QStringLiteral("&ab=510");
    // VDO.Ninja now shows a spinner page to a viewer that is not live yet;
    // cleanoutput keeps a dedicated OBS source transparent instead.
    url += QStringLiteral("&cleanoutput");
    if (audio.channels != 6) {
        if (audio.pcm) {
            url += QStringLiteral("&audiocodec=pcm");
        } else if (audio.red) {
            url += QStringLiteral("&audiocodec=red");
        }
    }
    return url;
}

PushLink pushUrlFromLink(const QString &clipboardText)
{
    PushLink result;
    const Link link = parseLink(clipboardText);
    if (!link.valid || !link.isUrl) {
        result.error = QStringLiteral("Clipboard has no VDO.Ninja link");
        return result;
    }

    result.name = uniqueStreamName();
    result.url = QStringLiteral("https://vdo.ninja/?push=") + result.name;
    if (!link.room.isEmpty()) {
        result.url += QStringLiteral("&room=") + encode(link.room);
    }
    if (link.password == QStringLiteral("false")) {
        result.url += QStringLiteral("&password=false");
    } else if (!link.password.isEmpty()) {
        result.url += QStringLiteral("&password=") + encode(link.password);
    }
    return result;
}

QString uniqueStreamName()
{
    const QString suffix = QUuid::createUuid().toString(QUuid::Id128).left(8).toLower();
    return QStringLiteral("gc_") + suffix;
}

}  // namespace versus::ui::share
