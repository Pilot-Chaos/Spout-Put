#include <QtTest/QtTest>

#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/spdlog.h>

#include <string>

#if defined(_WIN32)
#include <windows.h>
#endif

#include "versus/diagnostics/parent_log_path.h"
#include "versus/receiver/receiver_log.h"

using namespace versus::receiver;

class TestReceiverLog : public QObject {
    Q_OBJECT

  private slots:
    void logDirectoryIsUnderSpoutPutLogs();
    void logDirectoryKeepsNonAsciiLocalAppData();
    void cardLogPathMatchesConvention();
    void redactsPasswordParameters();
    void redactsTurnCredentials();
    void redactsFragmentPassword();
    void redactsMixedQueryAndFragment();
    void redactsAPasswordContainingAQuestionMark();
    void redactsQuestionMarkDelimitedQuerySecret();
    void treatsQuestionMarkInsideFragmentAsSeparator();
    void redactsStunAndTurnUriCredentials();
    void keepsAtSignInPath();
    void keepsAtSignInQueryValue();
    // Review 01#2: whitespace-padded keys, salt, and a leading-whitespace ICE URI.
    void masksWhitespacePaddedSecretKeys();
    void masksSalt();
    void dropsCredentialsFromAWhitespacePrefixedTurnUri();
    void formatsOnlyCarriedFields();
    void openFailureYieldsAUsableLogger();
    void rotatingLoggerWritesTheLine();
    void infoLineFlushesWithoutClosingLogger();
    void wideLocalAppDataKeepsTheCardLog();
    void wideParentLogPathOpensTheExactFile();
    void runIdCannotEscapeTheLogDirectory();
};

void TestReceiverLog::logDirectoryIsUnderSpoutPutLogs()
{
    const QString dir = QString::fromStdString(logDirectory());
    QVERIFY2(dir.endsWith(QStringLiteral("SpoutPut/logs")) ||
                 dir.endsWith(QStringLiteral("SpoutPut\\logs")),
             qPrintable(dir));
    QVERIFY2(QString::fromStdString(receiverLogDirectory()).endsWith(QStringLiteral("receiver")),
             "worker logs live in a receiver subfolder of the log directory");
}

void TestReceiverLog::cardLogPathMatchesConvention()
{
    // One file per active card: card-<i>-<uuid>.log, so a support bundle can name the card it came
    // from and two runs of the same card never share a file.
    const QString path = QString::fromStdString(receiverLogPath(3, "0f0e0d0c-1111-2222-3333-444455556666"));
    QVERIFY2(path.endsWith(QStringLiteral("card-3-0f0e0d0c-1111-2222-3333-444455556666.log")),
             qPrintable(path));
    QVERIFY(path.contains(QStringLiteral("receiver")));
    QCOMPARE(QString::fromStdString(receiverLogPath(0, "")),
             QString::fromStdString(receiverLogPath(0, "default")));
}

void TestReceiverLog::logDirectoryKeepsNonAsciiLocalAppData()
{
#if defined(_WIN32)
    // %LOCALAPPDATA% is UTF-16. A profile name mixing an umlaut with CJK is the case an ANSI
    // getenv cannot represent at all, so the path is set in wide form and the result must be the
    // same text in UTF-8.
    wchar_t previous[32768] = {};
    const DWORD previousLength =
        GetEnvironmentVariableW(L"LOCALAPPDATA", previous, static_cast<DWORD>(std::size(previous)));
    QVERIFY2(SetEnvironmentVariableW(L"LOCALAPPDATA",
                                     L"C:\\Users\\J\u00F6rg-\u65E5\u672C\u8A9E\\AppData\\Local") != 0,
             "the test cannot set LOCALAPPDATA");

    const std::string directory = logDirectory();
    const std::string cardPath = receiverLogPath(2, "abc");

    if (previousLength > 0) {
        SetEnvironmentVariableW(L"LOCALAPPDATA", previous);
    } else {
        SetEnvironmentVariableW(L"LOCALAPPDATA", nullptr);
    }

    const QString expected = QString::fromUtf8(
        "C:\\Users\\J\xC3\xB6rg-\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E\\AppData\\Local\\SpoutPut\\logs");
    QCOMPARE(QString::fromStdString(directory), expected);
    const QString card = QString::fromStdString(cardPath);
    QVERIFY2(card.endsWith(QStringLiteral("card-2-abc.log")), qPrintable(card));
    QVERIFY2(card.startsWith(expected), qPrintable(card));
#else
    QSKIP("the Unicode %LOCALAPPDATA% lookup is the Win32 path");
#endif
}

void TestReceiverLog::redactsPasswordParameters()
{
    const std::string redacted = redactUrl(
        "https://vdo.ninja/?view=abc123&room=studio&password=hunter2&salt=vdo.ninja");
    QVERIFY2(redacted.find("hunter2") == std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("view=abc123") != std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("room=studio") != std::string::npos, redacted.c_str());
    // The alias the service also accepts must be treated the same way.
    const std::string alias = redactUrl("https://vdo.ninja/?view=abc123&pw=hunter2");
    QVERIFY2(alias.find("hunter2") == std::string::npos, alias.c_str());
}

void TestReceiverLog::redactsQuestionMarkDelimitedQuerySecret()
{
    // parseReceiveUrl() accepts '?' as a separator inside the query as well as the fragment, so
    // redactUrl() must mask secrets after a second '?' in the query without breaking literal '?'
    // characters inside a password value.
    const std::string passwordUrl = redactUrl("https://vdo.ninja/?view=abc123?password=topsecret");
    QVERIFY2(passwordUrl.find("topsecret") == std::string::npos, passwordUrl.c_str());
    QVERIFY2(passwordUrl.find("view=abc123?password=***") != std::string::npos,
             passwordUrl.c_str());

    const std::string saltUrl = redactUrl("https://vdo.ninja/?view=abc123?salt=my-salt&room=r1");
    QVERIFY2(saltUrl.find("my-salt") == std::string::npos, saltUrl.c_str());
    QVERIFY2(saltUrl.find("room=r1") != std::string::npos, saltUrl.c_str());
}

void TestReceiverLog::redactsAPasswordContainingAQuestionMark()
{
    // R5: the query was split on '?' as if every '?' started a new parameter list, so a password
    // holding a literal '?' was masked only up to it and the remainder was printed in the clear.
    // Only the fragment treats '?' as a separator; a query is one list up to '#'.
    const std::string redacted =
        redactUrl("https://vdo.ninja/?view=abc123&password=part1?part2");
    QVERIFY2(redacted.find("part2") == std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("part1") == std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("password=***") != std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("view=abc123") != std::string::npos, redacted.c_str());

    // A '?' inside a fragment parameter list still starts a new list, and that list is redacted too.
    const std::string fragment =
        redactUrl("https://vdo.ninja/?view=abc123#password=part1?part2&room=studio");
    QVERIFY2(fragment.find("part1") == std::string::npos, fragment.c_str());
    QVERIFY2(fragment.find("part2") == std::string::npos, fragment.c_str());
    QVERIFY2(fragment.find("room=studio") != std::string::npos, fragment.c_str());

    // The query ends at '#', so a fragment password after a query is still masked on its own.
    const std::string both =
        redactUrl("https://vdo.ninja/?view=abc123#password=frag?tail");
    QVERIFY2(both.find("frag") == std::string::npos, both.c_str());
    QVERIFY2(both.find("tail") == std::string::npos, both.c_str());
}
void TestReceiverLog::redactsTurnCredentials()
{
    const std::string redacted =
        redactUrl("turn:alice:s3cret@turn.example.org:3478?transport=udp");
    QVERIFY2(redacted.find("s3cret") == std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("alice") == std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("turn.example.org") != std::string::npos, redacted.c_str());
}

void TestReceiverLog::redactsFragmentPassword() {
    // VDO.Ninja links often carry their parameters after '#', so a fragment password is just as
    // exposed as a query one and must be masked the same way.
    const std::string redacted =
        redactUrl("https://vdo.ninja/?room=studio#view=abc123&password=hunter2");
    QVERIFY2(redacted.find("hunter2") == std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("view=abc123") != std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("room=studio") != std::string::npos, redacted.c_str());
}

void TestReceiverLog::redactsMixedQueryAndFragment() {
    const std::string redacted =
        redactUrl("https://vdo.ninja/?password=query-secret&room=studio#password=fragment-secret");
    QVERIFY2(redacted.find("query-secret") == std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("fragment-secret") == std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("room=studio") != std::string::npos, redacted.c_str());
}

void TestReceiverLog::treatsQuestionMarkInsideFragmentAsSeparator() {
    const std::string redacted =
        redactUrl("https://vdo.ninja/#?password=hunter2&view=abc123");
    QVERIFY2(redacted.find("hunter2") == std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("view=abc123") != std::string::npos, redacted.c_str());
}

void TestReceiverLog::redactsStunAndTurnUriCredentials() {
    const std::string turn =
        redactUrl("turn:alice:s3cret@turn.example.org:3478?transport=udp&credential=cred-secret");
    QVERIFY2(turn.find("s3cret") == std::string::npos, turn.c_str());
    QVERIFY2(turn.find("alice") == std::string::npos, turn.c_str());
    QVERIFY2(turn.find("cred-secret") == std::string::npos, turn.c_str());
    QVERIFY2(turn.find("turn.example.org") != std::string::npos, turn.c_str());

    const std::string stuns = redactUrl("stuns:bob:stun-secret@stun.example.org:5349");
    QVERIFY2(stuns.find("stun-secret") == std::string::npos, stuns.c_str());
    QVERIFY2(stuns.find("bob") == std::string::npos, stuns.c_str());
    QVERIFY2(stuns.find("stun.example.org") != std::string::npos, stuns.c_str());
}

void TestReceiverLog::keepsAtSignInPath() {
    // An '@' after the authority is data, not userinfo: dropping everything before it would mangle
    // the path and hide which link was opened.
    const std::string redacted = redactUrl("https://vdo.ninja/path@name/?view=abc123");
    QVERIFY2(redacted.find("path@name") != std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("vdo.ninja") != std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("view=abc123") != std::string::npos, redacted.c_str());
}

void TestReceiverLog::keepsAtSignInQueryValue() {
    const std::string redacted =
        redactUrl("https://vdo.ninja/?email=someone@example.com&view=abc123&password=hunter2");
    QVERIFY2(redacted.find("someone@example.com") != std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("view=abc123") != std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("hunter2") == std::string::npos, redacted.c_str());
}

void TestReceiverLog::formatsOnlyCarriedFields()
{
    ReceiverLogEvent event;
    event.card = 2;
    event.code = std::string(event::kStart);
    event.pid = 4242;
    event.url = "https://vdo.ninja/?view=abc123&password=hunter2";
    event.sender = "SpoutPut: Guest 1";
    event.codec = "h264";
    event.decoderBackend = "mf";
    event.resolution = "1920x1080";
    event.fps = 30;
    event.bufferMs = 60;

    const QString line = QString::fromStdString(formatReceiverLogLine(event));
    QVERIFY2(line.contains(QStringLiteral("card=2")), qPrintable(line));
    QVERIFY2(line.contains(QStringLiteral("code=receiver.start")), qPrintable(line));
    QVERIFY2(line.contains(QStringLiteral("pid=4242")), qPrintable(line));
    QVERIFY2(line.contains(QStringLiteral("codec=h264")), qPrintable(line));
    QVERIFY2(line.contains(QStringLiteral("decoder=mf")), qPrintable(line));
    QVERIFY2(line.contains(QStringLiteral("resolution=1920x1080")), qPrintable(line));
    QVERIFY2(line.contains(QStringLiteral("fps=30")), qPrintable(line));
    QVERIFY2(line.contains(QStringLiteral("buffer_ms=60")), qPrintable(line));
    QVERIFY2(line.contains(QStringLiteral("sender=SpoutPut: Guest 1")), qPrintable(line));
    QVERIFY2(!line.contains(QStringLiteral("hunter2")), qPrintable(line));

    // A field with no value is simply absent, so a line stays short and greppable.
    ReceiverLogEvent bare;
    bare.card = 0;
    bare.code = std::string(event::kStop);
    const QString shortLine = QString::fromStdString(formatReceiverLogLine(bare));
    QVERIFY2(!shortLine.contains(QStringLiteral("codec=")), qPrintable(shortLine));
    QVERIFY2(!shortLine.contains(QStringLiteral("error_code=")), qPrintable(shortLine));
}

void TestReceiverLog::openFailureYieldsAUsableLogger()
{
    // t196: a sink that cannot open used to make the factory return nullptr, and installing that as
    // spdlog's default logger crashed the first caller inside logger::log_. The factory now answers
    // with a sink-less logger plus the reason, so the failure is survivable and still nameable.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString blocker = QDir(dir.path()).filePath(QStringLiteral("blocker"));
    QFile file(blocker);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write("not a directory");
    file.close();

    // The parent "directory" is a regular file, so neither create_directories nor the sink can
    // produce the log file.
    const std::string path =
        (QDir(blocker).filePath(QStringLiteral("card-0-impossible.log"))).toStdString();
    std::string error;
    auto logger = makeReceiverLogger(path, "receiver.card0", &error);
    QVERIFY2(logger != nullptr, "the factory must never return a null logger");
    QVERIFY2(!error.empty(), "the open failure must be named");

    // Usable: every call site works and nothing is written.
    logger->warn("{}", "discarded");
    logger->flush();
    QVERIFY2(!QFile::exists(QString::fromStdString(path)), qPrintable(QString::fromStdString(path)));
}
void TestReceiverLog::rotatingLoggerWritesTheLine()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const std::string path =
        (QDir(dir.path()).filePath(QStringLiteral("card-0-run.log"))).toStdString();

    auto logger = makeReceiverLogger(path, "receiver.card0");
    QVERIFY(logger != nullptr);
    logger->warn("{}", formatReceiverLogLine([] {
        ReceiverLogEvent event;
        event.card = 0;
        event.code = std::string(event::kFirstFrame);
        event.codec = "h264";
        return event;
    }()));
    logger->flush();

    QFile file(QString::fromStdString(path));
    QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(QString::fromStdString(path)));
    const QString contents = QString::fromUtf8(file.readAll());
    QVERIFY2(contents.contains(QStringLiteral("receiver.first_frame")), qPrintable(contents));
    QVERIFY2(contents.contains(QStringLiteral("codec=h264")), qPrintable(contents));
}

void TestReceiverLog::wideLocalAppDataKeepsTheCardLog()
{
    // A profile folder outside the ANSI codepage is the case that breaks a narrow fopen: the
    // directory is created through the wide filesystem API, but spdlog's sink used to be handed the
    // raw UTF-8 std::string and mangled it (or failed), so the card silently lost its log.
    QTemporaryDir base;
    QVERIFY(base.isValid());
    const QString wideDir = base.filePath(QString::fromUtf8("résumé-テスト-プロファイル"));
    QVERIFY(QDir().mkpath(wideDir));

    // qputenv writes a narrow value, which cannot round-trip these characters; set the wide variable
    // the same way Windows and the app's own reader see it.
    std::wstring previous;
    wchar_t buffer[32768] = {};
    const DWORD previousLength = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, 32768);
    if (previousLength > 0 && previousLength < 32768) {
        previous.assign(buffer, previousLength);
    }
    const std::wstring wideValue = wideDir.toStdWString();
    QVERIFY(::SetEnvironmentVariableW(L"LOCALAPPDATA", wideValue.c_str()) != 0);

    const std::string directory = receiverLogDirectory();
    const std::string path = receiverLogPath(0, "wide-run");
    std::string openError;
    auto logger = makeReceiverLogger(path, "receiver.card0", &openError);
    logger->info("{}", "wide-line");
    logger->flush();

    // Restore before asserting, so a failure cannot leak a bogus profile into later slots.
    ::SetEnvironmentVariableW(L"LOCALAPPDATA", previous.empty() ? nullptr : previous.c_str());

    QVERIFY2(logger != nullptr, "the factory must never return a null logger");
    QVERIFY2(openError.empty(), qPrintable(QString::fromStdString(openError)));
    QVERIFY2(QString::fromStdString(directory).contains(QString::fromUtf8("テスト")),
             qPrintable(QString::fromStdString(directory)));

    const QString expected = QString::fromStdString(path);
    QVERIFY2(QFile::exists(expected), qPrintable(expected));
    QFile file(expected);
    QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(expected));
    QVERIFY2(QString::fromUtf8(file.readAll()).contains(QStringLiteral("wide-line")),
             qPrintable(expected));
}
void TestReceiverLog::wideParentLogPathOpensTheExactFile()
{
    // The parent debug log goes through the same wide boundary as the card log: resolveLogFilePath()
    // used to read LOCALAPPDATA with getenv and return path::string(), so a profile folder outside
    // the ANSI codepage arrived at the sink as '?' text and the parent lost its whole log.
    QTemporaryDir base;
    QVERIFY(base.isValid());
    const QString wideDir = base.filePath(QString::fromUtf8("résumé-テスト-parent"));
    QVERIFY(QDir().mkpath(wideDir));

    std::wstring previous;
    wchar_t buffer[32768] = {};
    const DWORD previousLength = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, 32768);
    if (previousLength > 0 && previousLength < 32768) {
        previous.assign(buffer, previousLength);
    }
    QVERIFY(::SetEnvironmentVariableW(L"LOCALAPPDATA", wideDir.toStdWString().c_str()) != 0);

    const std::string logPath = versus::diagnostics::parentLogFilePath();
    const std::string uniquePath =
        versus::diagnostics::uniqueParentLogFilePath(logPath, "second-instance");
    bool wrote = false;
    if (!logPath.empty() && !uniquePath.empty()) {
        auto sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
            versus::diagnostics::spdlogFilename(logPath), 1024 * 1024, 1, true);
        auto logger = std::make_shared<spdlog::logger>("parent-capture", sink);
        logger->info("parent-wide-line");
        logger->flush();
        wrote = true;
    }
    ::SetEnvironmentVariableW(L"LOCALAPPDATA", previous.empty() ? nullptr : previous.c_str());

    QVERIFY2(wrote, "the parent log path was empty");
    const QString expected = QString::fromStdString(logPath);
    QVERIFY2(expected.contains(QString::fromUtf8("テスト")), qPrintable(expected));
    QVERIFY2(QFile::exists(expected), qPrintable(expected));
    QFile file(expected);
    QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(expected));
    QVERIFY2(QString::fromUtf8(file.readAll()).contains(QStringLiteral("parent-wide-line")),
             qPrintable(expected));
    // The second-instance file also keeps the non-ASCII folder.
    QVERIFY2(QString::fromStdString(uniquePath).contains(QString::fromUtf8("テスト")),
             qPrintable(QString::fromStdString(uniquePath)));
    QVERIFY2(QString::fromStdString(uniquePath).endsWith(QStringLiteral("-second-instance.log")),
             qPrintable(QString::fromStdString(uniquePath)));
}
void TestReceiverLog::masksWhitespacePaddedSecretKeys()
{
    // parseReceiveUrl trims ASCII whitespace around a key, so "" password=secret"" IS the password.
    // Redaction that does not trim prints it in the clear.
    const std::string url = "https://vdo.ninja/?view=abc& password=hunter2&label=live";
    const std::string redacted = versus::receiver::redactUrl(url);
    QVERIFY2(redacted.find("hunter2") == std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("view=abc") != std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("label=live") != std::string::npos, redacted.c_str());

    // Tab and CRLF count as ASCII whitespace too.
    for (const auto &separator : {"\t", "\r\n"}) {
        const std::string padded =
            std::string("https://vdo.ninja/?") + separator + "token=abc123&x=1";
        const std::string masked = versus::receiver::redactUrl(padded);
        QVERIFY2(masked.find("abc123") == std::string::npos, masked.c_str());
    }
}

void TestReceiverLog::masksSalt()
{
    // The salt is what the derived stream id is built on: printing it is printing the password.
    const std::string redacted =
        versus::receiver::redactUrl("https://vdo.ninja/?view=abc&salt=pepper&room=r1");
    QVERIFY2(redacted.find("pepper") == std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("room=r1") != std::string::npos, redacted.c_str());
}

void TestReceiverLog::dropsCredentialsFromAWhitespacePrefixedTurnUri()
{
    // A pasted ICE server URL can start with whitespace; without trimming, the scheme check misses
    // turn: and the userinfo survives.
    const std::string redacted = versus::receiver::redactUrl("   turn:alice:s3cret@relay.example:3478");
    QVERIFY2(redacted.find("s3cret") == std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("alice") == std::string::npos, redacted.c_str());
    QVERIFY2(redacted.find("relay.example:3478") != std::string::npos, redacted.c_str());
}
void TestReceiverLog::runIdCannotEscapeTheLogDirectory()
{
    // Review 01#8: the run id is caller-supplied state that becomes a file name, so "../.." must not
    // aim the log outside receiver/logs. The safe alphabet survives; every separator becomes '_' and a
    // "." / ".." id is refused outright.
    const QString directory = QString::fromStdString(versus::receiver::receiverLogDirectory());
    for (const char *runId : {"../../evil", "..", ".", "C:\\Windows\\evil", "a/b\\c"}) {
        const QString path = QString::fromStdString(versus::receiver::receiverLogPath(3, runId));
        QVERIFY2(!path.contains(QStringLiteral("../")), qPrintable(path));
        QCOMPARE(QFileInfo(path).absolutePath(), QDir(directory).absolutePath());
        QVERIFY2(QFileInfo(path).fileName().startsWith(QStringLiteral("card-3-")), qPrintable(path));
    }
    // A legitimate id is untouched.
    const QString plain = QString::fromStdString(versus::receiver::receiverLogPath(0, "8f14e45f"));
    QCOMPARE(QFileInfo(plain).fileName(), QStringLiteral("card-0-8f14e45f.log"));
}
void TestReceiverLog::infoLineFlushesWithoutClosingLogger()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const std::string path =
        (QDir(dir.path()).filePath(QStringLiteral("card-0-flush.log"))).toStdString();

    auto logger = makeReceiverLogger(path, "receiver.card0.flush");
    QVERIFY(logger != nullptr);
    logger->info("{}", "info-flushed-immediately");

    QFile file(QString::fromStdString(path));
    QVERIFY2(file.open(QIODevice::ReadOnly), qPrintable(QString::fromStdString(path)));
    const QString contents = QString::fromUtf8(file.readAll());
    QVERIFY2(contents.contains(QStringLiteral("info-flushed-immediately")), qPrintable(contents));
}
QTEST_GUILESS_MAIN(TestReceiverLog)
#include "test_receiver_log.moc"
