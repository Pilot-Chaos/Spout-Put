#include <QtTest/QtTest>

#include <optional>
#include <string>

#include "versus/receiver/receive_url.h"

using versus::receiver::ReceiveUrl;
using versus::receiver::desaltStreamId;
using versus::receiver::parseReceiveUrl;
using versus::receiver::playStreamId;
using versus::receiver::sanitizeStreamId;

// A receive card takes a pasted VDO.Ninja viewer/share link. Everything the card needs must come
// out of that one string, and anything it cannot resolve must be rejected rather than guessed:
// a wrong salt or password does not fail loudly on the live service, it simply never produces an
// offer (see .research/0.3-receiver/vdo-protocol.md and the P0-C probe note).
class TestReceiveUrl : public QObject {
    Q_OBJECT

  private slots:
    void parsesViewParameter();
    void parsesStreamIdAliases_data();
    void parsesStreamIdAliases();
    void parsesRoomAndPasswordAliases();
    void parsesPasswordTypoAlias();
    void parsesSaltAndWss();
    void parsesHandshakeHostAliases();
    void fragmentOverridesQuery();
    void keepsPlusLiteralInPassword();
    void decodesPercentEncoding();
    void rejectsNonHttpScheme();
    void rejectsForeignHost_data();
    void rejectsForeignHost();
    void acceptsSubdomainsAndSiblingHosts_data();
    void acceptsSubdomainsAndSiblingHosts();
    void rejectsUrlWithoutStreamOrRoom();
    void clearsHashPasswordDisableToken();
    void rejectsMultiStreamAndScreenshareForms();
    void acceptsLoopbackWsOnly();
    void rejectsEmptySchemeHost_data();
    void rejectsEmptySchemeHost();
    void fragmentViewIsTheViewAlias();
    void rejectsUnsupportedHandshakeSchemes_data();
    void rejectsUnsupportedHandshakeSchemes();
    void bareHandshakeHostIsValidated_data();
    void bareHandshakeHostIsValidated();
    void rejectsEmptyHostHandshakeUrl();
    void fragmentAliasBeatsQueryAlias();
    void parsedFragmentWithQueryMarkStaysIntact();
    void parseSurvivesPlayIdDerivation();
    void crossChecksPlayAndDesalt();
    void desaltHonoursDisabledPassword();
    void desaltSanitizesAndDoubleSuffixIsNotPossible();
    void desaltRoundTripsLongIds();
    void desaltStripsSixHexSuffix();
    void desaltLeavesUnsaltedIdAlone();
    void desaltLeavesMismatchedSuffixAlone();

  private:
    static std::string valueOf(const std::optional<ReceiveUrl> &parsed, std::string ReceiveUrl::*field)
    {
        return parsed ? (*parsed).*field : std::string();
    }
};

void TestReceiveUrl::parsesViewParameter()
{
    const auto parsed = parseReceiveUrl("https://vdo.ninja/?view=abc123");
    QVERIFY(parsed.has_value());
    QCOMPARE(QString::fromStdString(parsed->streamId), QStringLiteral("abc123"));
    QCOMPARE(QString::fromStdString(parsed->room), QString());
    QCOMPARE(QString::fromStdString(parsed->password), QString());
    QCOMPARE(QString::fromStdString(parsed->salt), QStringLiteral("vdo.ninja"));
    QCOMPARE(QString::fromStdString(parsed->wss), QString());
}

void TestReceiveUrl::parsesStreamIdAliases_data()
{
    QTest::addColumn<QString>("url");
    QTest::newRow("view") << "https://vdo.ninja/?view=abc123";
    QTest::newRow("streamid") << "https://vdo.ninja/?streamid=abc123";
    QTest::newRow("v") << "https://vdo.ninja/?v=abc123";
    QTest::newRow("pull") << "https://vdo.ninja/?pull=abc123";
}

void TestReceiveUrl::parsesStreamIdAliases()
{
    QFETCH(QString, url);
    const auto parsed = parseReceiveUrl(url.toStdString());
    QVERIFY(parsed.has_value());
    QCOMPARE(QString::fromStdString(parsed->streamId), QStringLiteral("abc123"));
}

void TestReceiveUrl::parsesRoomAndPasswordAliases()
{
    const auto byPassword =
        parseReceiveUrl("https://vdo.ninja/?room=myroom&password=secret1");
    QVERIFY(byPassword.has_value());
    QCOMPARE(QString::fromStdString(byPassword->room), QStringLiteral("myroom"));
    QCOMPARE(QString::fromStdString(byPassword->password), QStringLiteral("secret1"));

    QCOMPARE(QString::fromStdString(valueOf(parseReceiveUrl("https://vdo.ninja/?room=r&pass=secret1"),
                                            &ReceiveUrl::password)),
             QStringLiteral("secret1"));
    QCOMPARE(QString::fromStdString(valueOf(parseReceiveUrl("https://vdo.ninja/?room=r&pw=secret1"),
                                            &ReceiveUrl::password)),
             QStringLiteral("secret1"));
    QCOMPARE(QString::fromStdString(valueOf(parseReceiveUrl("https://vdo.ninja/?room=r&p=secret1"),
                                            &ReceiveUrl::password)),
             QStringLiteral("secret1"));

    // A stream link may carry the password too.
    const auto streamAndPassword =
        parseReceiveUrl("https://vdo.ninja/?view=abc123&password=secret1");
    QVERIFY(streamAndPassword.has_value());
    QCOMPARE(QString::fromStdString(streamAndPassword->streamId), QStringLiteral("abc123"));
    QCOMPARE(QString::fromStdString(streamAndPassword->password), QStringLiteral("secret1"));
}

void TestReceiveUrl::parsesPasswordTypoAlias()
{
    // The service accepts the misspelled alias the plugin documents (`pasword`), because links in
    // the wild carry it. A receiver that ignores it derives a different salted id and never gets an
    // offer, which is the failure mode with no error attached (.research/0.3-receiver/
    // vdo-protocol.md).
    const auto parsed = parseReceiveUrl("https://vdo.ninja/?room=myroom&pasword=secret1");
    QVERIFY(parsed.has_value());
    QCOMPARE(QString::fromStdString(parsed->room), QStringLiteral("myroom"));
    QCOMPARE(QString::fromStdString(parsed->password), QStringLiteral("secret1"));
}

void TestReceiveUrl::parsesHandshakeHostAliases()
{
    // A custom handshake host arrives under `wss`, `wss2`, `wss_host` or `signaling` depending on
    // which tool produced the link. Dropping either alias silently falls back to the public host,
    // which looks identical to a working link until no offer ever arrives.
    const auto underscored =
        parseReceiveUrl("https://vdo.ninja/?view=abc123&wss_host=wss.example.org");
    QVERIFY(underscored.has_value());
    QCOMPARE(QString::fromStdString(underscored->wss), QStringLiteral("wss://wss.example.org"));

    const auto signalling =
        parseReceiveUrl("https://vdo.ninja/?view=abc123&signaling=ws://127.0.0.1:9000");
    QVERIFY(signalling.has_value());
    QCOMPARE(QString::fromStdString(signalling->wss), QStringLiteral("ws://127.0.0.1:9000"));
}

void TestReceiveUrl::parsesSaltAndWss()
{
    const auto parsed =
        parseReceiveUrl("https://vdo.ninja/?view=abc123&salt=example.org&wss=wss://wss.example.org");
    QVERIFY(parsed.has_value());
    QCOMPARE(QString::fromStdString(parsed->salt), QStringLiteral("example.org"));
    QCOMPARE(QString::fromStdString(parsed->wss), QStringLiteral("wss://wss.example.org"));
}

void TestReceiveUrl::fragmentOverridesQuery()
{
    // VDO.Ninja merges fragment parameters into the query, and the fragment wins.
    const auto parsed = parseReceiveUrl("https://vdo.ninja/?view=fromquery#view=fromfragment");
    QVERIFY(parsed.has_value());
    QCOMPARE(QString::fromStdString(parsed->streamId), QStringLiteral("fromfragment"));
}

void TestReceiveUrl::keepsPlusLiteralInPassword()
{
    // A raw '+' in a query value is a literal character here, not a space: the service hashes
    // encodeURIComponent(password), so turning '+' into ' ' would derive a different stream id and
    // silently never connect. Only %2B decodes to '+'.
    const auto literal = parseReceiveUrl("https://vdo.ninja/?view=abc123&password=a+b");
    QVERIFY(literal.has_value());
    QCOMPARE(QString::fromStdString(literal->password), QStringLiteral("a+b"));

    const auto escaped = parseReceiveUrl("https://vdo.ninja/?view=abc123&password=a%2Bb");
    QVERIFY(escaped.has_value());
    QCOMPARE(QString::fromStdString(escaped->password), QStringLiteral("a+b"));
}

void TestReceiveUrl::decodesPercentEncoding()
{
    const auto parsed = parseReceiveUrl("https://vdo.ninja/?view=abc123&password=p%20w");
    QVERIFY(parsed.has_value());
    QCOMPARE(QString::fromStdString(parsed->password), QStringLiteral("p w"));
}

void TestReceiveUrl::rejectsNonHttpScheme()
{
    QVERIFY(!parseReceiveUrl("rtsp://vdo.ninja/?view=abc123").has_value());
    QVERIFY(!parseReceiveUrl("file://vdo.ninja/?view=abc123").has_value());
}

void TestReceiveUrl::rejectsForeignHost_data()
{
    QTest::addColumn<QString>("url");
    QTest::newRow("foreign") << "https://example.com/?view=abc123";
    QTest::newRow("suffix-trick") << "https://vdo.ninja.attacker.example/?view=abc123";
    QTest::newRow("prefix-trick") << "https://evildo.ninja/?view=abc123";
}

void TestReceiveUrl::rejectsForeignHost()
{
    QFETCH(QString, url);
    QVERIFY(!parseReceiveUrl(url.toStdString()).has_value());
}

void TestReceiveUrl::acceptsSubdomainsAndSiblingHosts_data()
{
    QTest::addColumn<QString>("url");
    QTest::newRow("subdomain") << "https://alpha.vdo.ninja/?view=abc123";
    QTest::newRow("obs.ninja") << "https://obs.ninja/?view=abc123";
    QTest::newRow("rtc.ninja") << "https://rtc.ninja/?view=abc123";
    QTest::newRow("socialstream") << "https://socialstream.ninja/?view=abc123";
}

void TestReceiveUrl::acceptsSubdomainsAndSiblingHosts()
{
    QFETCH(QString, url);
    QVERIFY(parseReceiveUrl(url.toStdString()).has_value());
}

void TestReceiveUrl::rejectsUrlWithoutStreamOrRoom()
{
    QVERIFY(!parseReceiveUrl("https://vdo.ninja/").has_value());
    QVERIFY(!parseReceiveUrl("https://vdo.ninja/?foo=bar").has_value());
    QVERIFY(!parseReceiveUrl("").has_value());
}

void TestReceiveUrl::clearsHashPasswordDisableToken()
{
    // &password=false means "this link is not password protected"; it is not a password. The card
    // must remember that, because an *absent* password means the service's default password and
    // derives a salt suffix, while an explicit false derives none.
    for (const char *token : {"false", "0", "off", "no", "FALSE"}) {
        const auto parsed = parseReceiveUrl(std::string("https://vdo.ninja/?view=abc123&password=") + token);
        QVERIFY2(parsed.has_value(), token);
        QVERIFY2(parsed->password.empty(), token);
        QVERIFY2(parsed->passwordDisabled, token);
    }

    const auto absent = parseReceiveUrl("https://vdo.ninja/?view=abc123");
    QVERIFY(absent.has_value());
    QVERIFY(!absent->passwordDisabled);
}

void TestReceiveUrl::rejectsMultiStreamAndScreenshareForms()
{
    // One card plays one stream. A multi-view link (comma) or a screenshare-qualified id (:s) would
    // silently pick something arbitrary, so it is refused rather than guessed at.
    QVERIFY(!parseReceiveUrl("https://vdo.ninja/?view=abc,def").has_value());
    QVERIFY(!parseReceiveUrl("https://vdo.ninja/?view=abc:s").has_value());
}

void TestReceiveUrl::acceptsLoopbackWsOnly()
{
    // A plaintext handshake is only ever legitimate against a local test server.
    const auto loopback = parseReceiveUrl("https://vdo.ninja/?view=abc123&wss=ws://127.0.0.1:9000");
    QVERIFY(loopback.has_value());
    QCOMPARE(QString::fromStdString(loopback->wss), QStringLiteral("ws://127.0.0.1:9000"));

    const auto localhost = parseReceiveUrl("https://vdo.ninja/?view=abc123&wss=ws://localhost:9000");
    QVERIFY(localhost.has_value());

    QVERIFY2(!parseReceiveUrl("https://vdo.ninja/?view=abc123&wss=ws://example.com:9000").has_value(),
             "a non-loopback ws:// link must be rejected, not quietly upgraded or accepted");
}

void TestReceiveUrl::rejectsEmptySchemeHost_data()
{
    QTest::addColumn<QString>("url");
    QTest::newRow("bare-scheme") << "https://";
    QTest::newRow("empty-host-path") << "https:///?view=abc123";
    QTest::newRow("empty-host-query") << "https://?view=abc123";
    QTest::newRow("empty-host-fragment") << "https://#view=abc123";
    QTest::newRow("empty-host-port") << "https://:443/?view=abc123";
    QTest::newRow("empty-scheme") << "://vdo.ninja/?view=abc123";
}

void TestReceiveUrl::rejectsEmptySchemeHost()
{
    // The credential-stripping bounds are derived from the scheme offset, so a link with no scheme
    // or no host must be refused before any substring arithmetic runs on it.
    QFETCH(QString, url);
    QVERIFY2(!parseReceiveUrl(url.toStdString()).has_value(), qPrintable(url));
}

void TestReceiveUrl::fragmentViewIsTheViewAlias()
{
    // VDO.Ninja share links put parameters in the fragment, and the drag-off-address-bar form often
    // carries the question mark with them. A 'view' there is the same alias as a query one.
    const auto bare = parseReceiveUrl("https://vdo.ninja/#view=abc123");
    QVERIFY(bare.has_value());
    QCOMPARE(QString::fromStdString(bare->streamId), QStringLiteral("abc123"));

    const auto withMark = parseReceiveUrl("https://vdo.ninja/#?view=abc123");
    QVERIFY(withMark.has_value());
    QCOMPARE(QString::fromStdString(withMark->streamId), QStringLiteral("abc123"));

    const auto mixed = parseReceiveUrl("https://vdo.ninja/?room=myroom#view=abc123");
    QVERIFY(mixed.has_value());
    QCOMPARE(QString::fromStdString(mixed->streamId), QStringLiteral("abc123"));
    QCOMPARE(QString::fromStdString(mixed->room), QStringLiteral("myroom"));
}

void TestReceiveUrl::rejectsUnsupportedHandshakeSchemes_data()
{
    QTest::addColumn<QString>("wss");
    QTest::newRow("http") << "http://wss.example.org";
    QTest::newRow("https") << "https://wss.example.org";
    QTest::newRow("rtsp") << "rtsp://wss.example.org";
    QTest::newRow("plain-ws-remote") << "ws://wss.example.org:8443";
    QTest::newRow("file") << "file:///c:/wss";
}

void TestReceiveUrl::rejectsEmptyHostHandshakeUrl()
{
    // wss:// with no host passes the scheme test and used to produce a handshake target of
    // "wss://", which fails much later as an opaque connect error.
    for (const char *form : {"wss://", "wss:///", "wss://?room=myroom", "wss://#view=abc123"}) {
        const std::string url =
            std::string("https://vdo.ninja/?view=abc123&wss=") + form;
        QVERIFY2(!parseReceiveUrl(url).has_value(), form);
    }
    // A host is still accepted, so the rejection is about the empty host and nothing else.
    const auto good = parseReceiveUrl("https://vdo.ninja/?view=abc123&wss=wss://wss.example.org");
    QVERIFY(good.has_value());
    QCOMPARE(QString::fromStdString(good->wss), QStringLiteral("wss://wss.example.org"));
}

void TestReceiveUrl::fragmentAliasBeatsQueryAlias()
{
    // The fragment is the authoritative part of a share link. Merging the two maps let a query
    // alias win over a fragment alias for the same value, because alias priority was applied after
    // the merge: ?view=old#v=new returned "old".
    const auto stream = parseReceiveUrl("https://vdo.ninja/?view=old#v=new");
    QVERIFY(stream.has_value());
    QCOMPARE(QString::fromStdString(stream->streamId), QStringLiteral("new"));

    const auto password = parseReceiveUrl("https://vdo.ninja/?view=abc123&password=old#pw=new");
    QVERIFY(password.has_value());
    QCOMPARE(QString::fromStdString(password->password), QStringLiteral("new"));

    const auto room = parseReceiveUrl("https://vdo.ninja/?room=oldroom#room=newroom");
    QVERIFY(room.has_value());
    QCOMPARE(QString::fromStdString(room->room), QStringLiteral("newroom"));

    // When the fragment has no alias for a key, the query still supplies it.
    const auto mixed = parseReceiveUrl("https://vdo.ninja/?room=myroom#view=abc123");
    QVERIFY(mixed.has_value());
    QCOMPARE(QString::fromStdString(mixed->streamId), QStringLiteral("abc123"));
    QCOMPARE(QString::fromStdString(mixed->room), QStringLiteral("myroom"));
}

void TestReceiveUrl::parsedFragmentWithQueryMarkStaysIntact()
{
    // '#?view=demo' puts a '?' before the fragment's own start. The query bounds were computed from
    // queryOffset > fragmentOffset, so the query length underflowed; the value survived only because
    // substr clamps. The guard must make the read well-defined, and the result must not change.
    const auto parsed = parseReceiveUrl("https://vdo.ninja/#?view=demo");
    QVERIFY(parsed.has_value());
    QCOMPARE(QString::fromStdString(parsed->streamId), QStringLiteral("demo"));

    const auto withRoom = parseReceiveUrl("https://vdo.ninja/?room=myroom#?view=demo");
    QVERIFY(withRoom.has_value());
    QCOMPARE(QString::fromStdString(withRoom->streamId), QStringLiteral("demo"));
    QCOMPARE(QString::fromStdString(withRoom->room), QStringLiteral("myroom"));
}
void TestReceiveUrl::bareHandshakeHostIsValidated_data()
{
    QTest::addColumn<QString>("wss");
    QTest::addColumn<bool>("accepted");
    QTest::addColumn<QString>("expectedWss");

    // Accepted: a hostname, a hostname with a port, an IPv4 literal, a bracketed IPv6 literal.
    QTest::newRow("host") << QStringLiteral("wss.example.org") << true
                         << QStringLiteral("wss://wss.example.org");
    QTest::newRow("host-port") << QStringLiteral("wss.example.org:8443") << true
                              << QStringLiteral("wss://wss.example.org:8443");
    QTest::newRow("ipv4-port") << QStringLiteral("127.0.0.1:9000") << true
                              << QStringLiteral("wss://127.0.0.1:9000");
    QTest::newRow("ipv6-bracket") << QStringLiteral("[::1]:8443") << true
                                 << QStringLiteral("wss://[::1]:8443");
    QTest::newRow("single-label") << QStringLiteral("localhost") << true
                                 << QStringLiteral("wss://localhost");

    // Refused: everything that is not a bare host:port. Before this check wsUrlHost() stripped the
    // path or the userinfo and returned a plausible host, so the link parsed and only failed at connect.
    // Three values never reach the validator, because the URL itself splits them first. Pinning the real
    // behaviour beats asserting a refusal that the parser's structure makes unreachable.
    QTest::newRow("empty") << QStringLiteral("") << true << QStringLiteral("");
    QTest::newRow("query-splits") << QStringLiteral("foo?x=1") << true << QStringLiteral("wss://foo");
    QTest::newRow("fragment-splits") << QStringLiteral("foo#frag") << true
                                     << QStringLiteral("wss://foo");

    QTest::newRow("port-only") << QStringLiteral(":9000") << false << QStringLiteral("");
    QTest::newRow("path") << QStringLiteral("foo/bar") << false << QStringLiteral("");
    QTest::newRow("userinfo") << QStringLiteral("user@foo") << false << QStringLiteral("");
    QTest::newRow("space") << QStringLiteral("foo bar") << false << QStringLiteral("");
    QTest::newRow("backslash") << QStringLiteral("foo\\bar") << false << QStringLiteral("");
    QTest::newRow("alpha-port") << QStringLiteral("foo:abc") << false << QStringLiteral("");
    QTest::newRow("port-too-large") << QStringLiteral("foo:99999") << false << QStringLiteral("");
    QTest::newRow("port-zero") << QStringLiteral("foo:0") << false << QStringLiteral("");
    QTest::newRow("leading-hyphen") << QStringLiteral("-foo") << false << QStringLiteral("");
    QTest::newRow("double-dot") << QStringLiteral("foo..bar") << false << QStringLiteral("");
    QTest::newRow("trailing-dot") << QStringLiteral("foo.") << false << QStringLiteral("");
    QTest::newRow("unbracketed-ipv6") << QStringLiteral("::1") << false << QStringLiteral("");
}

void TestReceiveUrl::bareHandshakeHostIsValidated()
{
    QFETCH(QString, wss);
    QFETCH(bool, accepted);
    QFETCH(QString, expectedWss);
    const std::string url = "https://vdo.ninja/?view=abc123&wss=" + wss.toStdString();
    const auto parsed = parseReceiveUrl(url);
    if (accepted) {
        QVERIFY2(parsed.has_value(), qPrintable(wss));
        QCOMPARE(QString::fromStdString(parsed->wss), expectedWss);
    } else {
        QVERIFY2(!parsed.has_value(), qPrintable(wss));
    }
}
void TestReceiveUrl::rejectsUnsupportedHandshakeSchemes()
{
    // The handshake host is a WebSocket. A scheme we do not understand must be refused rather than
    // silently turned into "wss://https://...", which would fail much later as a connect error.
    QFETCH(QString, wss);
    const std::string url =
        "https://vdo.ninja/?view=abc123&wss=" + wss.toStdString();
    QVERIFY2(!parseReceiveUrl(url).has_value(), qPrintable(wss));
}
void TestReceiveUrl::parseSurvivesPlayIdDerivation()
{
    // The parser's output is what the play path receives. Whatever the sanitizer does to an id, the
    // derived play id must contain exactly that id and stay a no-op for the sanitizer afterwards,
    // or the two layers disagree and the viewer asks for a stream nobody publishes.
    const char *links[] = {
        "https://vdo.ninja/?view=guest-7&password=pw",
        "https://vdo.ninja/?view=guest%207&password=pw",
        "https://vdo.ninja/?view=abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ01",
    };
    for (const char *link : links) {
        const auto parsed = parseReceiveUrl(link);
        QVERIFY(parsed.has_value());
        QVERIFY(!parsed->streamId.empty());
        QVERIFY2(parsed->streamId.find_first_of("- :,") == std::string::npos,
                 "a parsed id must not keep characters the play path would rewrite");

        const std::string play = playStreamId(parsed->streamId, parsed->password, parsed->salt);
        QCOMPARE(QString::fromStdString(play.substr(0, parsed->streamId.size())),
                 QString::fromStdString(parsed->streamId));
        QCOMPARE(play.size(), parsed->streamId.size() + 6);
        // Idempotent: feeding the play id back through the sanitizer must not change it.
        QCOMPARE(QString::fromStdString(sanitizeStreamId(play, 96)), QString::fromStdString(play));
    }
}

void TestReceiveUrl::crossChecksPlayAndDesalt()
{
    const char *passwords[] = {"", "pw", "p w", "a+b", "p%20w", "p!'()*"};
    const char *salts[] = {"", "vdo.ninja", "example.org"};
    const std::string plain = "guest7";
    for (const char *password : passwords) {
        for (const char *salt : salts) {
            const std::string full = playStreamId(plain, password, salt);
            QCOMPARE(QString::fromStdString(desaltStreamId(full, password, salt)),
                     QString::fromStdString(plain));
        }
    }
}

void TestReceiveUrl::desaltHonoursDisabledPassword()
{
    // A &password=false link has no salt at all, so a listed id must come back untouched even
    // though an empty password would otherwise mean the service default password.
    QCOMPARE(QString::fromStdString(desaltStreamId("teststream", "", "vdo.ninja", true)),
             QStringLiteral("teststream"));
    // Without the flag the same call expects the default-password suffix and leaves it alone.
    QCOMPARE(QString::fromStdString(desaltStreamId("teststream", "", "vdo.ninja")),
             QStringLiteral("teststream"));
    const auto link = parseReceiveUrl("https://vdo.ninja/?view=abc123&password=false");
    QVERIFY(link.has_value());
    QVERIFY(link->passwordDisabled);
    QCOMPARE(QString::fromStdString(desaltStreamId("abc123", link->password, link->salt,
                                                   link->passwordDisabled)),
             QStringLiteral("abc123"));
}

void TestReceiveUrl::desaltSanitizesAndDoubleSuffixIsNotPossible()
{
    // A listing reports the salted id of whatever the publisher named. If that name carries a
    // character the sanitizer rewrites, the de-salted id must be the sanitized plain id and must
    // then take exactly one suffix back - never two.
    const std::string suffix = playStreamId("guest7", "pw", "vdo.ninja").substr(6);
    const std::string listed = std::string("guest-7") + suffix;
    const std::string plain = desaltStreamId(listed, "pw", "vdo.ninja");
    QCOMPARE(QString::fromStdString(plain), QStringLiteral("guest_7"));
    const std::string replay = playStreamId(plain, "pw", "vdo.ninja");
    QCOMPARE(QString::fromStdString(replay),
             QString::fromStdString(plain) + QString::fromStdString(suffix));
    QCOMPARE(replay.size(), plain.size() + 6);
    // The same holds when the credentials disagree, where the id is returned as-is: it is still a
    // sanitized id, not a raw one.
    QCOMPARE(QString::fromStdString(desaltStreamId("guest-7abc123", "other", "vdo.ninja")),
             QStringLiteral("guest_7abc123"));
}

void TestReceiveUrl::desaltRoundTripsLongIds()
{
    // The six-hex suffix must be stripped from the raw id before any 64-character cap is applied.
    // Otherwise an id close to the cap loses part of its suffix, the compare fails, and the caller
    // gets a hybrid that playStreamId then salts a second time.
    for (const std::size_t length : {std::size_t{59}, std::size_t{60}, std::size_t{63},
                                     std::size_t{64}}) {
        const std::string plain(length, 'a');
        const std::string suffix = playStreamId(plain, "pw", "vdo.ninja").substr(length);
        QCOMPARE(suffix.size(), std::size_t{6});
        const std::string listed = plain + suffix;

        const std::string desalted = desaltStreamId(listed, "pw", "vdo.ninja");
        QVERIFY2(desalted == plain,
                 qPrintable(QStringLiteral("length %1 desalted to '%2'")
                                .arg(length)
                                .arg(QString::fromStdString(desalted))));

        const std::string played = playStreamId(desalted, "pw", "vdo.ninja");
        QVERIFY2(played == plain + suffix,
                 qPrintable(QStringLiteral("length %1 played as '%2'")
                                .arg(length)
                                .arg(QString::fromStdString(played))));
        QCOMPARE(played.size(), plain.size() + 6);
    }
}

void TestReceiveUrl::desaltStripsSixHexSuffix(){
    // sha256("pw" + "vdo.ninja")[0..6) == "c3afab", cross-checked against .NET SHA-256 in the P0-C
    // probe. A room listing hands out stream ids with that suffix appended.
    QCOMPARE(QString::fromStdString(desaltStreamId("teststreamc3afab", "pw", "vdo.ninja")),
             QStringLiteral("teststream"));
    QCOMPARE(QString::fromStdString(desaltStreamId("teststreamc3afab", "pw", "")),
             QStringLiteral("teststream"));
}

void TestReceiveUrl::desaltLeavesUnsaltedIdAlone()
{
    // A link with no &password uses the service default password, so its listing is salted with
    // that suffix; an id that does not carry it must come back untouched either way.
    QCOMPARE(QString::fromStdString(desaltStreamId("teststream", "", "vdo.ninja")),
             QStringLiteral("teststream"));
    // sha256("someEncryptionKey123" + "vdo.ninja")[0..6) == "808d64".
    QCOMPARE(QString::fromStdString(desaltStreamId("teststream808d64", "", "vdo.ninja")),
             QStringLiteral("teststream"));
    // &password=false means nothing was salted at all.
    QCOMPARE(QString::fromStdString(desaltStreamId("teststream", "false", "vdo.ninja")),
             QStringLiteral("teststream"));
}

void TestReceiveUrl::desaltLeavesMismatchedSuffixAlone()
{
    // A suffix that does not match the configured password/salt means the credentials disagree
    // with whoever produced the listing. Returning the id unchanged keeps the failure legible
    // instead of silently truncating a stream id that was never salted.
    QCOMPARE(QString::fromStdString(desaltStreamId("teststream000000", "pw", "vdo.ninja")),
             QStringLiteral("teststream000000"));
    QCOMPARE(QString::fromStdString(desaltStreamId("abc", "pw", "vdo.ninja")), QStringLiteral("abc"));
}

QTEST_MAIN(TestReceiveUrl)
#include "test_receive_url.moc"
