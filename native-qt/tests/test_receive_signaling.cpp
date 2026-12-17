#include <QtTest/QtTest>

#include <QJsonDocument>
#include <QJsonObject>

#include <string>

#include "versus/receiver/receive_url.h"
#include "versus/signaling/vdo_signaling.h"

using versus::signaling::ParsedSignalMessage;
using versus::signaling::RoomConfig;
using versus::signaling::VdoSignaling;
using versus::signaling::answerStreamId;
using versus::signaling::buildPlayMessage;
using versus::signaling::viewerPlayStreamId;
using versus::receiver::parseReceiveUrl;

// Viewer-role signalling additions. The publisher contract must not move: these are additive
// members plus two free builders that the socket path uses, so the exact wire strings are
// testable without a live handshake server.
class TestReceiveSignaling : public QObject {
    Q_OBJECT

  private slots:
    void viewerPlayStreamIdAppendsSuffix();
    void viewerPlayStreamIdStaysPlainWithoutPassword();
    void buildPlayMessageShape();
    void answerOmitsAnEmptyStreamId();
    void parsesVideoAddedToRoom();
    void parsesVideoRemovedFromRoom();
    void parsesSomeoneJoinedAsPresence();
    void parsingRoomEventDoesNotChangeOfferPath();
    void setSaltProducesExpectedPlayId();
    void plannedRoomIdMatchesDisabledPassword();
    void disabledPasswordUrlJoinsWithoutSalt();
    void setPasswordHonoursDisabledTokens();
    void plannedPlayIdChangesWithPassword();
    void videoaddedWithoutStreamIdIsPresence();
    void requestStreamFailsWhenDisconnected();
    void stopStreamIsSafeWhenDisconnected();
};

void TestReceiveSignaling::viewerPlayStreamIdAppendsSuffix()
{
    // sha256(encodeURIComponent("pw") + "vdo.ninja")[0..6) == "c3afab" (P0-C probe, cross-checked
    // against .NET SHA-256). This is the suffix the service expects on an outbound play.
    QCOMPARE(QString::fromStdString(viewerPlayStreamId("teststream", "pw", "vdo.ninja")),
             QStringLiteral("teststreamc3afab"));
    // The default salt must behave identically to an explicit one.
    QCOMPARE(QString::fromStdString(viewerPlayStreamId("teststream", "pw", "")),
             QStringLiteral("teststreamc3afab"));
    // encodeURIComponent is applied before hashing, exactly as the browser does:
    // sha256("p%20w" + "vdo.ninja")[0..6) == "3088a3" (P0-C probe, cross-checked against .NET).
    QCOMPARE(QString::fromStdString(viewerPlayStreamId("teststream", "p w", "vdo.ninja")),
             QStringLiteral("teststream3088a3"));
    // The function takes a RAW password, so an already-escaped one is escaped again. Decoding a
    // link exactly once (parseReceiveUrl) is therefore load-bearing.
    QCOMPARE(QString::fromStdString(viewerPlayStreamId("teststream", "p%20w", "vdo.ninja")),
             QStringLiteral("teststreamae6fab"));
}

void TestReceiveSignaling::viewerPlayStreamIdStaysPlainWithoutPassword()
{
    // An empty password is the service's default password, not "no salt": our publisher and the
    // OBS plugin both salt with "someEncryptionKey123" when the link carries no &password, so a
    // viewer must derive the same suffix or it will ask for a stream id nobody publishes.
    // sha256("someEncryptionKey123" + "vdo.ninja")[0..6) == "808d64".
    QCOMPARE(QString::fromStdString(viewerPlayStreamId("teststream", "", "vdo.ninja")),
             QStringLiteral("teststream808d64"));

    // &password=false is the only thing that means "no salt at all".
    QCOMPARE(QString::fromStdString(viewerPlayStreamId("teststream", "", "vdo.ninja", true)),
             QStringLiteral("teststream"));
    QCOMPARE(QString::fromStdString(viewerPlayStreamId("teststream", "false", "vdo.ninja", true)),
             QStringLiteral("teststream"));
}

void TestReceiveSignaling::buildPlayMessageShape()
{
    const QByteArray bytes = QByteArray::fromStdString(buildPlayMessage("teststreamc3afab"));
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &error);
    QVERIFY2(document.isObject(), qPrintable(error.errorString()));
    const QJsonObject object = document.object();
    QCOMPARE(object.size(), 2);
    QCOMPARE(object.value(QStringLiteral("request")).toString(), QStringLiteral("play"));
    QCOMPARE(object.value(QStringLiteral("streamID")).toString(), QStringLiteral("teststreamc3afab"));
    // The service routes a play by stream id alone; a salted id is already computed by the caller.
    QVERIFY(!object.contains(QStringLiteral("roomid")));
}

void TestReceiveSignaling::answerOmitsAnEmptyStreamId()
{
    // The viewer answers an offer it was given; it has no stream of its own to name. Hashing the empty
    // string produced a 6-hex id that identified nothing (review 02#11).
    QVERIFY(answerStreamId("", "").empty());
    // Either side can name one, and the caller's own id wins.
    QCOMPARE(answerStreamId("mine", ""), std::string("mine"));
    QCOMPARE(answerStreamId("", "session-stream"), std::string("session-stream"));
    QCOMPARE(answerStreamId("mine", "session-stream"), std::string("mine"));
}
void TestReceiveSignaling::parsesVideoAddedToRoom()
{
    VdoSignaling signaling;
    ParsedSignalMessage parsed;
    QVERIFY(signaling.tryParseSignalPayload(
        R"({"request":"videoaddedtoroom","streamID":"guest1"})", parsed));
    QVERIFY(parsed.hasVideoAdded);
    QVERIFY(!parsed.hasVideoRemoved);
    QCOMPARE(QString::fromStdString(parsed.streamId), QStringLiteral("guest1"));
}

void TestReceiveSignaling::parsesVideoRemovedFromRoom()
{
    VdoSignaling signaling;
    ParsedSignalMessage parsed;
    QVERIFY(signaling.tryParseSignalPayload(
        R"({"request":"videoremovedfromroom","streamID":"guest1"})", parsed));
    QVERIFY(parsed.hasVideoRemoved);
    QVERIFY(!parsed.hasVideoAdded);
    QCOMPARE(QString::fromStdString(parsed.streamId), QStringLiteral("guest1"));
}

void TestReceiveSignaling::parsesSomeoneJoinedAsPresence()
{
    // Measured on the live service (P0-C probe): a second member joining a room pushes
    // {"request":"someonejoined","UUID":"6d683f41-..."} at everyone else. It carries a UUID and
    // nothing else — no streamID — so it is presence, not a video-add: treating it as a stream
    // would make the viewer play a stream id that does not exist.
    VdoSignaling signaling;
    ParsedSignalMessage parsed;
    QVERIFY(signaling.tryParseSignalPayload(
        R"({"request":"someonejoined","UUID":"6d683f41-a01a-474d-913f-39d783e6866b"})", parsed));
    QVERIFY(parsed.hasPresence);
    QCOMPARE(QString::fromStdString(parsed.uuid),
             QStringLiteral("6d683f41-a01a-474d-913f-39d783e6866b"));
    QVERIFY(parsed.streamId.empty());
    QVERIFY(!parsed.hasVideoAdded);
    QVERIFY(!parsed.hasVideoRemoved);
    QVERIFY(!parsed.hasOfferRequest);
    QVERIFY(!parsed.hasOffer);
}

void TestReceiveSignaling::parsingRoomEventDoesNotChangeOfferPath()
{
    // A room event is not an offer request: the publisher path keys off offerSDP/play aliases and
    // must not start treating a room notification as one.
    VdoSignaling signaling;
    ParsedSignalMessage parsed;
    QVERIFY(signaling.tryParseSignalPayload(
        R"({"request":"videoaddedtoroom","streamID":"guest1"})", parsed));
    QVERIFY(!parsed.hasOfferRequest);
    QVERIFY(!parsed.hasOffer);
    QVERIFY(!parsed.hasAnswer);
}

void TestReceiveSignaling::setSaltProducesExpectedPlayId()
{
    // A non-room link with a custom salt: the viewer setup takes password and salt from the parsed
    // link, and the play id it plans must use them, not the built-in default.
    const auto parsed = parseReceiveUrl(
        "https://vdo.ninja/?view=guest7&password=pw&salt=example.org");
    QVERIFY(parsed.has_value());

    VdoSignaling signaling;
    signaling.setPassword(parsed->password);
    signaling.setSalt(parsed->salt);
    QCOMPARE(QString::fromStdString(signaling.plannedPlayStreamId(parsed->streamId)),
             QString::fromStdString(viewerPlayStreamId("guest7", "pw", "example.org")));
    QVERIFY2(signaling.plannedPlayStreamId(parsed->streamId) !=
                 viewerPlayStreamId("guest7", "pw", "vdo.ninja"),
             "the custom salt must change the suffix");
}

void TestReceiveSignaling::plannedRoomIdMatchesDisabledPassword()
{
    // "no" is one of the tokens the service accepts for "this link is not password protected", the
    // same set parseReceiveUrl already honours. joinRoom must agree with it, or the room id it
    // hashes differs from the one the parser's link expects and the viewer joins a room nobody is
    // in.
    const auto link = parseReceiveUrl("https://vdo.ninja/?room=myroom&password=no");
    QVERIFY(link.has_value());
    QVERIFY2(link->passwordDisabled, "parseReceiveUrl must treat password=no as disabled");

    VdoSignaling disabled;
    RoomConfig disabledConfig;
    disabledConfig.room = "myroom";
    disabledConfig.password = "no";
    disabled.joinRoom(disabledConfig);  // fails without a socket, but commits the room state
    const std::string noRoom = disabled.plannedRoomId();

    VdoSignaling explicitFalse;
    RoomConfig falseConfig;
    falseConfig.room = "myroom";
    falseConfig.password = "false";
    explicitFalse.joinRoom(falseConfig);
    const std::string falseRoom = explicitFalse.plannedRoomId();

    VdoSignaling withPassword;
    RoomConfig protectedConfig;
    protectedConfig.room = "myroom";
    protectedConfig.password = "secret";
    withPassword.joinRoom(protectedConfig);
    const std::string protectedRoom = withPassword.plannedRoomId();

    QVERIFY(!noRoom.empty());
    QCOMPARE(QString::fromStdString(noRoom), QString::fromStdString(falseRoom));
    QVERIFY2(noRoom != protectedRoom, "a disabled password must not hash like a real one");
}

void TestReceiveSignaling::disabledPasswordUrlJoinsWithoutSalt()
{
    // The whole point of the disabled-password forms: a link that says password=false must join the
    // plain room and play the plain stream id, with no salt applied anywhere in the chain.
    for (const char *token : {"false", "no", "0", "off"}) {
        const std::string link = std::string("https://vdo.ninja/?room=myroom&view=guest7&password=") +
                                 token;
        const auto parsed = parseReceiveUrl(link);
        QVERIFY2(parsed.has_value(), token);
        QVERIFY2(parsed->passwordDisabled, token);
        QCOMPARE(QString::fromStdString(parsed->room), QStringLiteral("myroom"));

        VdoSignaling signaling;
        signaling.disableEncryption();
        RoomConfig config;
        config.room = parsed->room;
        config.password = parsed->password;
        config.encryptionDisabled = parsed->passwordDisabled;
        signaling.joinRoom(config);  // no socket: the room state is committed anyway
        QCOMPARE(QString::fromStdString(signaling.plannedRoomId()), QStringLiteral("myroom"));
        QCOMPARE(QString::fromStdString(signaling.plannedPlayStreamId(parsed->streamId)),
                 QStringLiteral("guest7"));
    }
}


void TestReceiveSignaling::setPasswordHonoursDisabledTokens()
{
    // setPassword is the other way a caller can disable encryption, and it must agree with the
    // parser about which tokens mean "no password" instead of hashing the literal string.
    VdoSignaling disabled;
    disabled.setSalt("vdo.ninja");
    disabled.setPassword("no");
    QCOMPARE(QString::fromStdString(disabled.plannedPlayStreamId("guest7")),
             QStringLiteral("guest7"));

    VdoSignaling protectedByPassword;
    protectedByPassword.setSalt("vdo.ninja");
    protectedByPassword.setPassword("secret");
    QVERIFY(protectedByPassword.plannedPlayStreamId("guest7") != std::string("guest7"));
}

void TestReceiveSignaling::plannedPlayIdChangesWithPassword()
{
    VdoSignaling signaling;
    const std::string withoutPassword = signaling.plannedPlayStreamId("teststream");
    signaling.setPassword("pw");
    const std::string withPassword = signaling.plannedPlayStreamId("teststream");
    QVERIFY2(withoutPassword != withPassword,
             "re-requesting the same stream after a password change must not reuse the old id");
    QCOMPARE(QString::fromStdString(withPassword),
             QString::fromStdString(viewerPlayStreamId("teststream", "pw", "vdo.ninja")));
    // Changing the password must also forget what was requested before it changed.
    QCOMPARE(QString::fromStdString(signaling.pendingViewerStreamId()), QString());
}

void TestReceiveSignaling::videoaddedWithoutStreamIdIsPresence()
{
    // A video-add with no streamID names nothing to play. Treating it as a stream event would send
    // the viewer after an empty id, so it is presence instead.
    VdoSignaling signaling;
    ParsedSignalMessage parsed;
    QVERIFY(signaling.tryParseSignalPayload(
        R"({"request":"videoaddedtoroom","UUID":"member-uuid"})", parsed));
    QVERIFY2(!parsed.hasVideoAdded, "a stream event without a streamID must not be a video add");
    QVERIFY(parsed.hasPresence);
    QCOMPARE(QString::fromStdString(parsed.uuid), QStringLiteral("member-uuid"));

    ParsedSignalMessage named;
    QVERIFY(signaling.tryParseSignalPayload(
        R"({"request":"videoaddedtoroom","streamID":"guest1"})", named));
    QVERIFY(named.hasVideoAdded);
    QCOMPARE(QString::fromStdString(named.streamId), QStringLiteral("guest1"));
}

void TestReceiveSignaling::requestStreamFailsWhenDisconnected(){
    // Same guard the publisher methods use: no socket means no message.
    VdoSignaling signaling;
    QVERIFY(!signaling.requestStream("teststream"));
    QVERIFY(!signaling.requestStream(""));
}

void TestReceiveSignaling::stopStreamIsSafeWhenDisconnected()
{
    VdoSignaling signaling;
    signaling.stopStream();  // must not throw or send on a dead socket
    QVERIFY(!signaling.isConnected());
}

QTEST_MAIN(TestReceiveSignaling)
#include "test_receive_signaling.moc"
