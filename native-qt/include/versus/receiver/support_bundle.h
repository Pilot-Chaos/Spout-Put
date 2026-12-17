#pragma once

#include <QByteArray>
#include <QString>

// One file a remote tester can send back: the diagnostics document plus bounded tails of the parent
// log and of every worker log it names. Worker logs are per card/slot, so the bundle walks the
// receive[] and senders[] entries and follows each log_path rather than guessing a filename.
namespace versus::diagnostics {

// `maxLinesPerLog` bounds each tail independently (default 500). A missing or unreadable log yields
// an empty tail and an "error" string on that entry: a broken path must never lose the rest of the
// bundle.
QByteArray buildSupportBundle(const QByteArray &diagnosticsJson, const QString &parentLogPath,
                              int maxLinesPerLog = 500);

}  // namespace versus::diagnostics
