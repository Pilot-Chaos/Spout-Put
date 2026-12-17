#include <QtTest/QtTest>

#include <QJsonDocument>

#include <string>

#include "versus/receiver/packed_alpha_protocol.h"

using versus::receiver::PackedAlphaAnnouncer;
using versus::receiver::PackedAlphaAnnounceTracker;
using versus::receiver::PackedAlphaKind;
using versus::receiver::PackedAlphaMeta;
using versus::receiver::encodePackedAlphaAck;
using versus::receiver::encodePackedAlphaHello;
using versus::receiver::encodePackedAlphaSend;
using versus::receiver::encodePackedAlphaWithdraw;
using versus::receiver::findVideoMid;
using versus::receiver::kSpoutPutPackedAlphaHelloToken;
using versus::receiver::kSpoutPutPackedAlphaToken;
using versus::receiver::kVdoPackedAlphaToken;
using versus::receiver::parsePackedAlpha;

namespace {

PackedAlphaMeta sampleMeta()
{
    PackedAlphaMeta meta;
    meta.layout = "sbs-h";
    meta.mask = "lum";
    meta.alpha = "straight";
    meta.zero = "black";
    meta.carrier = "2w";
    meta.displayW = 1920;
    meta.displayH = 1080;
    meta.packedW = 3840;
    meta.packedH = 1080;
    meta.fps = 60;
    meta.codec = "h264";
    meta.srcApp = "Spout Put";
    meta.srcVersion = "0.3.0";
    meta.bufferHintMs = 80;
    meta.gen = 1;
    return meta;
}

}  // namespace

// The packed-sbs alpha handshake. Two tokens matter now: Spout Put emits its own namespaced token
// ("spoutput-alpha-layer-v1"), which shares no "packed"/"sbs" fragment with VDO.Ninja's spelling - a
// browser that treats the exact string "packed-sbs-v1", or any substring of it, as "prepare the alpha
// renderer" must not match us - and it still accepts VDO.Ninja's spelling on receive so a future
// VDO.Ninja publisher is not excluded. Inside the v1 contract everything optional still lives inside
// alpha_meta, never as a new top-level field.
class TestPackedAlphaProtocol : public QObject {
    Q_OBJECT

  private slots:
    void sendTokenExactValue();
    void ackTokenExactValue();
    void ackCarriesPositiveGenerationAndOmitsLegacyGeneration();
    void helloCarriesTheSpoutPutNamespace();
    void helloRejectsOtherValues();
    void announcementsCarryTheSpoutPutToken();
    void theEmittedTokensShareNoPackedSbsFragment();
    void receiveAcceptsTheVdoNinjaToken();
    void ackEchoesTheReceivedToken();
    void rejectsUnknownTokens();
    void withdrawUsesEmptyValue();
    void metaCarriesEveryField();
    void unknownMetaFieldsIgnored();
    void unknownTopLevelFieldsIgnored();
    void rejectsMalformed();
    void rejectsMismatchedMid();
    void rejectsInternalFieldAsToken();
    void announcerIncrementsGen();
    void setMetaBetweenAnnouncesKeepsGeneration();
    void trackerForgetsEveryPeerKey();
    void trackerAnnouncesFirstOpen();
    void trackerSkipsDuplicateGeneration();
    void trackerRenouncesOnNewGeneration();
    void trackerForgetsOnClose();
    void trackerForgetsAfterFailedSend();
    void metaOmitsEmptyAndUnsetMembers();
    void findVideoMidReadsFirstVideoSection();
    void findVideoMidRejectsNoVideo();
    void findVideoMidMatchesTheMediaTypeTokenExactly();
    void bareTokenDefaultsToSbsHAndTwoWidthLayout();
};

void TestPackedAlphaProtocol::sendTokenExactValue()
{
    const QByteArray bytes = QByteArray::fromStdString(encodePackedAlphaSend("video", sampleMeta()));
    const QJsonDocument document = QJsonDocument::fromJson(bytes);
    QVERIFY(document.isObject());
    const QJsonObject object = document.object();
    QCOMPARE(object.value(QStringLiteral("alpha_send")).toString(),
             QStringLiteral("spoutput-alpha-layer-v1"));
    QCOMPARE(object.value(QStringLiteral("alpha_mid")).toString(), QStringLiteral("video"));
    // Extras live in alpha_meta only, so an old receiver sees exactly the two fields it knows.
    QCOMPARE(object.keys().size(), 3);
    QVERIFY(object.value(QStringLiteral("alpha_meta")).isObject());
}

void TestPackedAlphaProtocol::ackTokenExactValue()
{
    const QByteArray bytes = QByteArray::fromStdString(encodePackedAlphaAck("0"));
    const QJsonDocument document = QJsonDocument::fromJson(bytes);
    QVERIFY(document.isObject());
    const QJsonObject object = document.object();
    QCOMPARE(object.value(QStringLiteral("alpha_receive")).toString(),
             QStringLiteral("spoutput-alpha-layer-v1"));
    QCOMPARE(object.value(QStringLiteral("alpha_mid")).toString(), QStringLiteral("0"));
}

void TestPackedAlphaProtocol::ackCarriesPositiveGenerationAndOmitsLegacyGeneration()
{
    // A positive-generation announcement is acknowledged with the generation echoed; legacy peers
    // keep the original two-field ack and parse as generation 0.
    const std::string ack = encodePackedAlphaAck("video", kSpoutPutPackedAlphaToken, 7);
    const QJsonObject object =
        QJsonDocument::fromJson(QByteArray::fromStdString(ack)).object();
    QCOMPARE(object.value(QStringLiteral("alpha_gen")).toInt(), 7);
    const auto parsed = parsePackedAlpha(ack);
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->kind, PackedAlphaKind::Ack);
    QCOMPARE(parsed->gen, 7);

    const std::string legacy = encodePackedAlphaAck("video");
    const QJsonObject legacyObject =
        QJsonDocument::fromJson(QByteArray::fromStdString(legacy)).object();
    QVERIFY(!legacyObject.contains(QStringLiteral("alpha_gen")));
    const auto parsedLegacy = parsePackedAlpha(legacy);
    QVERIFY(parsedLegacy.has_value());
    QCOMPARE(parsedLegacy->kind, PackedAlphaKind::Ack);
    QCOMPARE(parsedLegacy->gen, 0);

    const auto wireLegacy = parsePackedAlpha(
        R"({"alpha_receive":"packed-sbs-v1","alpha_mid":"video"})");
    QVERIFY(wireLegacy.has_value());
    QCOMPARE(wireLegacy->gen, 0);
}

void TestPackedAlphaProtocol::helloCarriesTheSpoutPutNamespace()
{
    // One field, no mid and no meta: the hello is a capability question, not an announcement.
    const QByteArray bytes = QByteArray::fromStdString(encodePackedAlphaHello());
    const QJsonDocument document = QJsonDocument::fromJson(bytes);
    QVERIFY(document.isObject());
    const QJsonObject object = document.object();
    QCOMPARE(object.keys(), QStringList{QStringLiteral("alpha_hello")});
    QCOMPARE(object.value(QStringLiteral("alpha_hello")).toString(),
             QStringLiteral("spoutput-alpha-layer-v1"));
    QCOMPARE(QString::fromLatin1(kSpoutPutPackedAlphaHelloToken),
             QStringLiteral("spoutput-alpha-layer-v1"));

    const auto parsed = parsePackedAlpha(encodePackedAlphaHello());
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->kind, PackedAlphaKind::Hello);
    QCOMPARE(QString::fromStdString(parsed->token), QStringLiteral("spoutput-alpha-layer-v1"));
    QVERIFY2(parsed->mid.empty(), "a hello carries no mid");
}

void TestPackedAlphaProtocol::helloRejectsOtherValues()
{
    // VDO.Ninja's announcement token is not a hello: only the Spout Put spelling asks for packed-sbs.
    // A publisher that never sends this message is never gated in, which is the point of the hello.
    QVERIFY(!parsePackedAlpha(R"({"alpha_hello":"packed-sbs-v1"})").has_value());
    QVERIFY(!parsePackedAlpha(R"({"alpha_hello":"spoutput-alpha-layer-v2"})").has_value());
    QVERIFY(!parsePackedAlpha(R"({"alpha_hello":""})").has_value());
    QVERIFY(!parsePackedAlpha(R"({"alpha_hello":1})").has_value());
    QVERIFY(!parsePackedAlpha(R"({"alpha_hello":null})").has_value());
}

void TestPackedAlphaProtocol::announcementsCarryTheSpoutPutToken()
{
    // The namespacing guarantee: nothing Spout Put emits ever spells VDO.Ninja's token, so a VDO.Ninja
    // client that receives a stray message cannot take it as "prepare the alpha renderer".
    const std::string vdoToken = "\"packed-sbs-v1\"";
    const std::string ourToken = "\"spoutput-alpha-layer-v1\"";

    const std::string send = encodePackedAlphaSend("video", sampleMeta());
    QVERIFY2(send.find(ourToken) != std::string::npos, send.c_str());
    QVERIFY2(send.find(vdoToken) == std::string::npos, send.c_str());

    const std::string ack = encodePackedAlphaAck("video");
    QVERIFY2(ack.find(ourToken) != std::string::npos, ack.c_str());
    QVERIFY2(ack.find(vdoToken) == std::string::npos, ack.c_str());

    // The two constants are genuinely different spellings, not the same value under two names - and the
    // emitted one shares no fragment with VDO.Ninja's (see theEmittedTokensShareNoPackedSbsFragment).
    QVERIFY(QString::fromLatin1(kSpoutPutPackedAlphaToken) !=
            QString::fromLatin1(kVdoPackedAlphaToken));
}

void TestPackedAlphaProtocol::theEmittedTokensShareNoPackedSbsFragment()
{
    // The token is not a variant of VDO.Ninja's, it is a different name: no "packed", no "sbs", and not
    // the exact string either. That is what makes a browser-side includes() check on "packed-sbs" (as
    // well as the exact comparison VDO.Ninja documents) unable to match a Spout Put message - and the
    // hello carries the same spelling, so asking for the layer cannot trip it either.
    const auto valueOf = [](const std::string &message, const char *key) {
        const QJsonObject object = QJsonDocument::fromJson(QByteArray::fromStdString(message)).object();
        return object.value(QString::fromLatin1(key)).toString();
    };
    const QStringList emitted{
        valueOf(encodePackedAlphaSend("video", sampleMeta()), "alpha_send"),
        valueOf(encodePackedAlphaAck("video"), "alpha_receive"),
        valueOf(encodePackedAlphaHello(), "alpha_hello"),
        QString::fromLatin1(kSpoutPutPackedAlphaToken),
        QString::fromLatin1(kSpoutPutPackedAlphaHelloToken),
    };
    for (const QString &token : emitted) {
        QVERIFY2(!token.isEmpty(), "an emitted token must never be empty");
        QVERIFY2(!token.contains(QStringLiteral("packed-sbs")),
                 qPrintable(QStringLiteral("token embeds VDO.Ninja's 'packed-sbs': %1").arg(token)));
        QVERIFY2(!token.contains(QStringLiteral("packed"), Qt::CaseInsensitive),
                 qPrintable(QStringLiteral("token embeds 'packed': %1").arg(token)));
        QVERIFY2(!token.contains(QStringLiteral("sbs"), Qt::CaseInsensitive),
                 qPrintable(QStringLiteral("token embeds 'sbs': %1").arg(token)));
        QVERIFY2(token != QString::fromLatin1(kVdoPackedAlphaToken),
                 qPrintable(QStringLiteral("token equals VDO.Ninja's token: %1").arg(token)));
    }
    QCOMPARE(QString::fromLatin1(kSpoutPutPackedAlphaToken),
             QStringLiteral("spoutput-alpha-layer-v1"));
}

void TestPackedAlphaProtocol::receiveAcceptsTheVdoNinjaToken()
{
    // Cross-publisher compatibility: a VDO.Ninja publisher that speaks this layout must not be excluded,
    // so its token is still an announcement here - and the parsed message records which token arrived.
    const auto parsed =
        parsePackedAlpha(R"({"alpha_send":"packed-sbs-v1","alpha_mid":"video",)"
                         R"("alpha_meta":{"v":1,"gen":4,"layout":"sbs-h"}})");
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->kind, PackedAlphaKind::Send);
    QCOMPARE(QString::fromStdString(parsed->token), QString::fromLatin1(kVdoPackedAlphaToken));
    QCOMPARE(QString::fromStdString(parsed->meta.layout), QStringLiteral("sbs-h"));
    QCOMPARE(parsed->meta.gen, 4);

    const auto ours = parsePackedAlpha(R"({"alpha_send":"spoutput-alpha-layer-v1","alpha_mid":"video"})");
    QVERIFY(ours.has_value());
    QCOMPARE(QString::fromStdString(ours->token), QString::fromLatin1(kSpoutPutPackedAlphaToken));
}

void TestPackedAlphaProtocol::ackEchoesTheReceivedToken()
{
    // An acknowledgement must speak the announcer's spelling back, or a publisher that compares its own
    // token for equality would not count it.
    const std::string vdoAck = encodePackedAlphaAck("video", kVdoPackedAlphaToken);
    const auto parsedVdo = parsePackedAlpha(vdoAck);
    QVERIFY(parsedVdo.has_value());
    QCOMPARE(parsedVdo->kind, PackedAlphaKind::Ack);
    QCOMPARE(QString::fromStdString(parsedVdo->token), QString::fromLatin1(kVdoPackedAlphaToken));

    const auto parsedOurs = parsePackedAlpha(encodePackedAlphaAck("video"));
    QVERIFY(parsedOurs.has_value());
    QCOMPARE(parsedOurs->kind, PackedAlphaKind::Ack);
    QCOMPARE(QString::fromStdString(parsedOurs->token), QString::fromLatin1(kSpoutPutPackedAlphaToken));
}

void TestPackedAlphaProtocol::rejectsUnknownTokens()
{
    QVERIFY(!parsePackedAlpha(R"({"alpha_send":"spoutput-alpha-layer-v2","alpha_mid":"video"})").has_value());
    QVERIFY(!parsePackedAlpha(R"({"alpha_receive":"packed-sbs-v9","alpha_mid":"video"})").has_value());
    // The two accepted spellings are the only ones.
    QVERIFY(parsePackedAlpha(R"({"alpha_receive":"packed-sbs-v1","alpha_mid":"video"})").has_value());
    QVERIFY(parsePackedAlpha(R"({"alpha_receive":"spoutput-alpha-layer-v1","alpha_mid":"video"})").has_value());
}

void TestPackedAlphaProtocol::withdrawUsesEmptyValue()
{
    const QByteArray bytes = QByteArray::fromStdString(encodePackedAlphaWithdraw("0"));
    const QJsonDocument document = QJsonDocument::fromJson(bytes);
    QVERIFY(document.isObject());
    const QJsonObject object = document.object();
    QCOMPARE(object.value(QStringLiteral("alpha_receive")).toString(), QString());
    QVERIFY(object.contains(QStringLiteral("alpha_receive")));
    QCOMPARE(object.value(QStringLiteral("alpha_mid")).toString(), QStringLiteral("0"));

    const auto parsed = parsePackedAlpha(encodePackedAlphaWithdraw("0"));
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->kind, PackedAlphaKind::Withdraw);
    QCOMPARE(QString::fromStdString(parsed->mid), QStringLiteral("0"));
}

void TestPackedAlphaProtocol::metaCarriesEveryField()
{
    const std::string token = encodePackedAlphaSend("video", sampleMeta());
    const auto parsed = parsePackedAlpha(token);
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->kind, PackedAlphaKind::Send);
    QCOMPARE(QString::fromStdString(parsed->mid), QStringLiteral("video"));
    QCOMPARE(parsed->gen, 1);
    const PackedAlphaMeta &meta = parsed->meta;
    QCOMPARE(meta.v, 1);
    QCOMPARE(QString::fromStdString(meta.layout), QStringLiteral("sbs-h"));
    QCOMPARE(QString::fromStdString(meta.mask), QStringLiteral("lum"));
    QCOMPARE(QString::fromStdString(meta.alpha), QStringLiteral("straight"));
    QCOMPARE(QString::fromStdString(meta.zero), QStringLiteral("black"));
    QCOMPARE(QString::fromStdString(meta.carrier), QStringLiteral("2w"));
    QCOMPARE(meta.displayW, 1920);
    QCOMPARE(meta.displayH, 1080);
    QCOMPARE(meta.packedW, 3840);
    QCOMPARE(meta.packedH, 1080);
    QCOMPARE(meta.fps, 60);
    QCOMPARE(QString::fromStdString(meta.codec), QStringLiteral("h264"));
    QCOMPARE(QString::fromStdString(meta.srcApp), QStringLiteral("Spout Put"));
    QCOMPARE(QString::fromStdString(meta.srcVersion), QStringLiteral("0.3.0"));
    QCOMPARE(meta.bufferHintMs, 80);
    QCOMPARE(meta.gen, 1);
}

void TestPackedAlphaProtocol::unknownMetaFieldsIgnored()
{
    // A future sender may add members; this build must ignore them and still read what it knows.
    const std::string token =
        R"({"alpha_send":"packed-sbs-v1","alpha_mid":"video",)"
        R"("alpha_meta":{"v":1,"layout":"sbs-h","futureField":42,"nested":{"a":1}}})";
    const auto parsed = parsePackedAlpha(token);
    QVERIFY(parsed.has_value());
    QCOMPARE(QString::fromStdString(parsed->meta.layout), QStringLiteral("sbs-h"));
    QCOMPARE(parsed->meta.displayW, 0);
}

void TestPackedAlphaProtocol::unknownTopLevelFieldsIgnored()
{
    const std::string token =
        R"({"alpha_send":"packed-sbs-v1","alpha_mid":"video","info":{"label":"x"},"session":"abc"})";
    const auto parsed = parsePackedAlpha(token);
    QVERIFY(parsed.has_value());
    QCOMPARE(parsed->kind, PackedAlphaKind::Send);
}

void TestPackedAlphaProtocol::rejectsMalformed()
{
    QVERIFY(!parsePackedAlpha("").has_value());
    QVERIFY(!parsePackedAlpha("not json").has_value());
    QVERIFY(!parsePackedAlpha("[]").has_value());
    QVERIFY(!parsePackedAlpha(R"({"alpha_send":"packed-sbs-v1"})").has_value());         // no mid
    QVERIFY(!parsePackedAlpha(R"({"alpha_mid":"video"})").has_value());                  // no token
    QVERIFY(!parsePackedAlpha(R"({"alpha_send":1,"alpha_mid":"video"})").has_value());   // not a string
    QVERIFY(!parsePackedAlpha(R"({"alpha_send":"packed-sbs-v2","alpha_mid":"video"})").has_value());
}

void TestPackedAlphaProtocol::rejectsMismatchedMid()
{
    const std::string token = encodePackedAlphaSend("video", sampleMeta());
    QVERIFY(parsePackedAlpha(token, "video").has_value());
    QVERIFY(!parsePackedAlpha(token, "alpha").has_value());
    // A withdrawal must match too, or a stale connection could stop a live renderer.
    QVERIFY(!parsePackedAlpha(encodePackedAlphaWithdraw("video"), "0").has_value());
}

void TestPackedAlphaProtocol::rejectsInternalFieldAsToken()
{
    // alpha_send / alpha_receive are command fields, never info/miniInfo metadata. A sender that
    // nests them inside info must not be treated as having announced anything.
    QVERIFY(!parsePackedAlpha(R"({"info":{"alpha_send":"packed-sbs-v1","alpha_mid":"video"}})").has_value());
}

void TestPackedAlphaProtocol::announcerIncrementsGen()
{
    PackedAlphaAnnouncer announcer;
    PackedAlphaMeta meta = sampleMeta();
    meta.gen = 0;
    announcer.setMeta(meta);

    const auto first = parsePackedAlpha(announcer.announce("video"));
    QVERIFY(first.has_value());
    QCOMPARE(first->meta.gen, 1);

    // A replacement transport re-announces with a new generation so a stale ack cannot be reused.
    const auto second = parsePackedAlpha(announcer.announce("video"));
    QVERIFY(second.has_value());
    QCOMPARE(second->meta.gen, 2);
    QCOMPARE(announcer.generation(), 2);
}

void TestPackedAlphaProtocol::setMetaBetweenAnnouncesKeepsGeneration()
{
    // The generation counts announcements, not metadata changes. The app rebuilds the metadata for
    // every announce (sizes, codec, fps all change with the session), so a setMeta that reset the
    // counter would make every retry look like generation 1 and a stale ack would be reusable.
    PackedAlphaAnnouncer announcer;
    PackedAlphaMeta meta = sampleMeta();
    meta.gen = 0;
    announcer.setMeta(meta);

    const auto first = parsePackedAlpha(announcer.announce("video"));
    QVERIFY(first.has_value());
    QCOMPARE(first->meta.gen, 1);

    PackedAlphaMeta second{};
    second.layout = "sbs-h";
    second.displayW = 1280;
    second.gen = 0;  // the caller's struct is a fresh one and knows nothing about the counter
    announcer.setMeta(second);
    QCOMPARE(announcer.generation(), 1);

    const auto secondAnnounce = parsePackedAlpha(announcer.announce("video"));
    QVERIFY(secondAnnounce.has_value());
    QCOMPARE(secondAnnounce->meta.gen, 2);
    QCOMPARE(secondAnnounce->meta.displayW, 1280);
    QCOMPARE(announcer.generation(), 2);
}

void TestPackedAlphaProtocol::trackerForgetsEveryPeerKey() {
    // clearPeerSessions() forgets every key it tracked, so the next open of the same peer announces
    // again instead of being suppressed as a duplicate of a session that no longer exists.
    PackedAlphaAnnounceTracker tracker;
    const std::string key = "peer-uuid:session";
    QVERIFY(tracker.shouldAnnounce(key, 7));
    tracker.markAnnounced(key, 7);
    QVERIFY(!tracker.shouldAnnounce(key, 7));
    QCOMPARE(tracker.trackedCount(), std::size_t{1});

    tracker.forget(key);
    QCOMPARE(tracker.trackedCount(), std::size_t{0});
    QVERIFY2(tracker.shouldAnnounce(key, 7), "a forget must make the same generation announce again");
}

void TestPackedAlphaProtocol::trackerAnnouncesFirstOpen()
{
    PackedAlphaAnnounceTracker tracker;
    QVERIFY(tracker.shouldAnnounce("uuid:session", 1));
}

void TestPackedAlphaProtocol::trackerSkipsDuplicateGeneration()
{
    // A data channel can report open twice for the same transport. The second report must not
    // produce a second announcement, or the publisher would bump gen for no reason and a receiver
    // would rebuild its renderer.
    PackedAlphaAnnounceTracker tracker;
    tracker.markAnnounced("uuid:session", 7);
    QVERIFY(!tracker.shouldAnnounce("uuid:session", 7));
    QVERIFY(tracker.shouldAnnounce("uuid:session", 8));
    // Another connection is independent of this one.
    QVERIFY(tracker.shouldAnnounce("other:session", 7));
}

void TestPackedAlphaProtocol::trackerRenouncesOnNewGeneration()
{
    // A replacement transport re-announces, and the announcer gives it a higher gen so a receiver
    // can tell it apart from a replay.
    PackedAlphaAnnounceTracker tracker;
    PackedAlphaAnnouncer announcer;
    PackedAlphaMeta meta = sampleMeta();
    meta.gen = 0;
    announcer.setMeta(meta);

    const std::string key = "uuid:session";
    QVERIFY(tracker.shouldAnnounce(key, 1));
    tracker.markAnnounced(key, 1);
    QCOMPARE(parsePackedAlpha(announcer.announce("video"))->meta.gen, 1);

    QVERIFY(tracker.shouldAnnounce(key, 2));
    tracker.markAnnounced(key, 2);
    QCOMPARE(parsePackedAlpha(announcer.announce("video"))->meta.gen, 2);
    QVERIFY(!tracker.shouldAnnounce(key, 2));
}

void TestPackedAlphaProtocol::trackerForgetsOnClose()
{
    PackedAlphaAnnounceTracker tracker;
    tracker.markAnnounced("uuid:session", 3);
    QVERIFY(!tracker.shouldAnnounce("uuid:session", 3));
    tracker.forget("uuid:session");
    QVERIFY(tracker.shouldAnnounce("uuid:session", 3));
    // Forgetting something unknown is not an error.
    tracker.forget("never-seen");
}

void TestPackedAlphaProtocol::trackerForgetsAfterFailedSend()
{
    // The send is attempted after markAnnounced, so a failure has to take the entry back out or the
    // receiver would never be offered the announcement again on the same transport.
    PackedAlphaAnnounceTracker tracker;
    const std::string key = "uuid:session";
    if (tracker.shouldAnnounce(key, 5)) {
        tracker.markAnnounced(key, 5);
    }
    QVERIFY(!tracker.shouldAnnounce(key, 5));  // marked, then the send "fails"
    tracker.forget(key);
    QVERIFY(tracker.shouldAnnounce(key, 5));
}

void TestPackedAlphaProtocol::metaOmitsEmptyAndUnsetMembers()
{
    // Only the enums are set: the encoded object must not carry empty strings or zero integers,
    // because a peer cannot tell "unset" from "deliberately zero" otherwise. v and gen always
    // travel so the object is self-describing.
    PackedAlphaMeta meta;
    meta.layout = "sbs-h";
    meta.mask = "lum";
    meta.alpha = "straight";
    meta.zero = "black";
    meta.carrier = "2w";

    const QByteArray bytes = QByteArray::fromStdString(encodePackedAlphaSend("video", meta));
    const QJsonDocument document = QJsonDocument::fromJson(bytes);
    QVERIFY(document.isObject());
    const QJsonObject object = document.object();
    QVERIFY(object.contains(QStringLiteral("alpha_meta")));
    const QJsonObject encoded = object.value(QStringLiteral("alpha_meta")).toObject();

    for (auto it = encoded.constBegin(); it != encoded.constEnd(); ++it) {
        // v and gen always travel; gen legitimately reads 0 before the first announcement.
        if (it.key() == QStringLiteral("v") || it.key() == QStringLiteral("gen")) {
            continue;
        }
        QVERIFY2(!it.value().isString() || !it.value().toString().isEmpty(),
                 qPrintable(QStringLiteral("empty string member: %1").arg(it.key())));
        QVERIFY2(!it.value().isDouble() || it.value().toDouble() != 0.0,
                 qPrintable(QStringLiteral("unset integer member: %1").arg(it.key())));
    }
    QCOMPARE(encoded.value(QStringLiteral("v")).toInt(), 1);
    QVERIFY(encoded.contains(QStringLiteral("gen")));
    QVERIFY(!encoded.contains(QStringLiteral("codec")));
    QVERIFY(!encoded.contains(QStringLiteral("displayW")));
    QCOMPARE(encoded.value(QStringLiteral("layout")).toString(), QStringLiteral("sbs-h"));

    // What is emitted must still round-trip.
    const auto parsed = parsePackedAlpha(bytes.toStdString());
    QVERIFY(parsed.has_value());
    QCOMPARE(QString::fromStdString(parsed->meta.layout), QStringLiteral("sbs-h"));
    QCOMPARE(parsed->meta.displayW, 0);
}

void TestPackedAlphaProtocol::findVideoMidReadsFirstVideoSection()
{
    const std::string sdp =
        "v=0\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "a=mid:audio\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "a=mid:video\r\n"
        "a=sendonly\r\n"
        "m=video 0 UDP/TLS/RTP/SAVPF 97\r\n"
        "a=mid:video-alpha\r\n";
    const auto mid = findVideoMid(sdp);
    QVERIFY(mid.has_value());
    QCOMPARE(QString::fromStdString(*mid), QStringLiteral("video"));
}

void TestPackedAlphaProtocol::findVideoMidRejectsNoVideo()
{
    QVERIFY(!findVideoMid("").has_value());
    QVERIFY(!findVideoMid("v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=mid:audio\r\n").has_value());
    QVERIFY(!findVideoMid("v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=sendonly\r\n").has_value());
}

void TestPackedAlphaProtocol::findVideoMidMatchesTheMediaTypeTokenExactly()
{
    // The media type is a token, so the line is "m=video " and not any line that merely starts with
    // those bytes. A prefix test would take the first section here and report its MID.
    const std::string sdp =
        "v=0\r\n"
        "m=videofoo 9 UDP/TLS/RTP/SAVPF 97\r\n"
        "a=mid:not-video\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "a=mid:video\r\n";
    const auto mid = findVideoMid(sdp);
    QVERIFY2(mid.has_value(), "the real m=video section must still be found");
    QCOMPARE(QString::fromStdString(*mid), QStringLiteral("video"));
}

void TestPackedAlphaProtocol::bareTokenDefaultsToSbsHAndTwoWidthLayout()
{
    // Upstream 0.2.68 sends {"alpha_send":"packed-sbs-v1","alpha_mid":"0"} with no alpha_meta.
    const auto bareUpstream =
        parsePackedAlpha(R"({"alpha_send":"packed-sbs-v1","alpha_mid":"0"})", "0");
    QVERIFY(bareUpstream.has_value());
    QCOMPARE(bareUpstream->kind, PackedAlphaKind::Send);
    QCOMPARE(QString::fromStdString(bareUpstream->token), QStringLiteral("packed-sbs-v1"));
    QCOMPARE(QString::fromStdString(bareUpstream->meta.layout), QStringLiteral("sbs-h"));
    QCOMPARE(QString::fromStdString(bareUpstream->meta.carrier), QStringLiteral("2w"));

    // Explicit non-SBS metadata must remain untouched.
    const auto explicitOpaque = parsePackedAlpha(
        R"({"alpha_send":"packed-sbs-v1","alpha_mid":"0","alpha_meta":{"v":1,"carrier":"1w","layout":"opaque"}})",
        "0");
    QVERIFY(explicitOpaque.has_value());
    QCOMPARE(QString::fromStdString(explicitOpaque->meta.carrier), QStringLiteral("1w"));
    QCOMPARE(QString::fromStdString(explicitOpaque->meta.layout), QStringLiteral("opaque"));
}

QTEST_MAIN(TestPackedAlphaProtocol)
#include "test_packed_alpha_protocol.moc"
