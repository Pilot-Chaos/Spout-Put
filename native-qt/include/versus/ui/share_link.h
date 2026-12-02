#pragma once

#include <QString>

namespace versus::ui::share {

struct Link {
    QString streamId;
    QString room;
    QString password;
    bool isUrl = false;
    bool valid = false;
};

struct AudioParams {
    int channels = 2;
    bool red = false;
    bool pcm = false;
};

struct PushLink {
    QString url;
    QString name;
    QString error;
};

// Matches VDO.Ninja wire stream ID rules (trimmed, non-[A-Za-z0-9_] -> '_', max 64 chars).
QString sanitizeStreamId(const QString &value);

// Same URL rules as the Stream/URL field: push, view or streamid, plus room/password.
Link parseLink(const QString &text);

// The viewer URL the signaling layer would produce, built from the fields before going live.
QString viewerUrlFor(const Link &link, const AudioParams &audio);

// Parses a collab link (typically from the clipboard) and returns a push URL under a new
// unique name, reusing room and password. Invalid input yields an empty url and an error.
PushLink pushUrlFromLink(const QString &clipboardText);

QString uniqueStreamName();  // "gc_" + 8 lowercase hex characters

}  // namespace versus::ui::share
