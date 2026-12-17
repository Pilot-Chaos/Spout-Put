#include <QtTest/QtTest>

#include <QSettings>
#include <QTemporaryDir>

#include <string>

#include "versus/receiver/receive_settings.h"
#include "versus/ui/preset_store.h"

using versus::receiver::ReceiveCardSettings;
using versus::receiver::ReceiveSettings;

class TestReceiveSettings : public QObject {
    Q_OBJECT

  private slots:
    void initTestCase();
    void init();

    void defaultsAreSafe();
    void cardRoundTripsThroughTheProtectedBlob();
    void storedBlobIsNotReadableText();
    void cardCountClampsAndWarnsAboveEight();
    void effectiveBufferIsTheHigherOfGlobalAndCard();
    void clearRemovesEveryCard();
    void outOfRangeValuesAreClamped();
    void corruptBlobFallsBackToDefaults();
    void storedBlobDecryptsBackToTheSameCard();

  private:
    QTemporaryDir settingsDir_;
};

void TestReceiveSettings::initTestCase()
{
    QVERIFY(settingsDir_.isValid());
    // Redirect QSettings into a temp directory: the real profile must not be touched by a test.
    QCoreApplication::setOrganizationName(QStringLiteral("SpoutPutTests"));
    QCoreApplication::setApplicationName(QStringLiteral("ReceiveSettingsTest"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir_.path());
}

void TestReceiveSettings::init()
{
    ReceiveSettings settings;
    settings.clear();
}

void TestReceiveSettings::defaultsAreSafe()
{
    ReceiveSettings settings;
    QCOMPARE(settings.cardCount(), ReceiveSettings::kDefaultCardCount);
    QCOMPARE(settings.cardCount(), 8);
    QVERIFY(!settings.isAboveRecommended());

    const ReceiveCardSettings card = settings.card(0);
    QCOMPARE(card.volume, 100);
    QVERIFY(!card.mute);
    QCOMPARE(card.bufferMs, 0);
    QCOMPARE(card.alphaGain, 1.0);
    QVERIFY2(card.limitedRange, "limited-range expansion is on by default");
    QVERIFY2(!card.autoStart, "no card may activate on launch by default");
    // Out-of-range access is defaults, not a crash.
    QVERIFY(!settings.card(-1).autoStart);
    QVERIFY(!settings.card(ReceiveSettings::kMaxCardCount).autoStart);
}

void TestReceiveSettings::cardRoundTripsThroughTheProtectedBlob()
{
    ReceiveSettings settings;
    ReceiveCardSettings card;
    card.streamId = "https://vdo.ninja/?view=guest7&password=secret";
    card.label = "Guest 7 ünïcode テスト";
    card.spoutName = "SpoutPut: Guest 7";
    card.audioDeviceId = "{0.0.0.00000000}.{mic}";
    card.volume = 42;
    card.mute = true;
    card.bufferMs = 120;
    card.splitFraction = 0.55;
    card.limitedRange = true;
    card.alphaGain = 1.25;
    card.alphaLift = -0.25;
    card.autoStart = true;
    settings.setCard(3, card);

    const ReceiveCardSettings loaded = settings.card(3);
    QCOMPARE(QString::fromStdString(loaded.streamId), QString::fromStdString(card.streamId));
    QCOMPARE(QString::fromStdString(loaded.label), QString::fromStdString(card.label));
    QCOMPARE(QString::fromStdString(loaded.spoutName), QString::fromStdString(card.spoutName));
    QCOMPARE(loaded.volume, 42);
    QVERIFY(loaded.mute);
    QCOMPARE(loaded.bufferMs, 120);
    QCOMPARE(loaded.splitFraction, 0.55);
    QVERIFY(loaded.limitedRange);
    QCOMPARE(loaded.alphaGain, 1.25);
    QCOMPARE(loaded.alphaLift, -0.25);
    QVERIFY(loaded.autoStart);

    // A different card is untouched.
    QVERIFY(settings.card(2).streamId.empty());
}

void TestReceiveSettings::storedBlobIsNotReadableText()
{
    // The blob holds the link and its password, so the stored value must not contain them in clear.
    ReceiveSettings settings;
    ReceiveCardSettings card;
    card.streamId = "https://vdo.ninja/?view=guest7&password=hunter2";
    settings.setCard(1, card);

    QSettings raw = versus::ui::presets::uiSettings();
    const QByteArray stored = raw.value(QStringLiteral("receive/card/1")).toByteArray();
    QVERIFY(!stored.isEmpty());
    QVERIFY2(!stored.contains("hunter2"), "the password reached the settings file in clear text");
    QVERIFY2(!stored.contains("vdo.ninja"), "the link reached the settings file in clear text");
}

void TestReceiveSettings::cardCountClampsAndWarnsAboveEight()
{
    ReceiveSettings settings;
    settings.setCardCount(9);
    QCOMPARE(settings.cardCount(), 9);
    QVERIFY(settings.isAboveRecommended());
    QVERIFY(!settings.maxWarningText().isEmpty());

    settings.setCardCount(99);
    QCOMPARE(settings.cardCount(), ReceiveSettings::kMaxCardCount);
    settings.setCardCount(-4);
    QCOMPARE(settings.cardCount(), 0);
    QVERIFY(!settings.isAboveRecommended());
}

void TestReceiveSettings::effectiveBufferIsTheHigherOfGlobalAndCard()
{
    QCOMPARE(ReceiveSettings::effectiveBufferMs(0, 0), 0);
    QCOMPARE(ReceiveSettings::effectiveBufferMs(60, 0), 60);
    QCOMPARE(ReceiveSettings::effectiveBufferMs(0, 90), 90);
    QCOMPARE(ReceiveSettings::effectiveBufferMs(60, 90), 90);
    QCOMPARE(ReceiveSettings::effectiveBufferMs(120, 90), 120);
    QCOMPARE(ReceiveSettings::effectiveBufferMs(-5, -5), 0);
}

void TestReceiveSettings::clearRemovesEveryCard()
{
    ReceiveSettings settings;
    ReceiveCardSettings card;
    card.streamId = "stream-a";
    settings.setCard(0, card);
    settings.setCardCount(12);
    settings.clear();

    QVERIFY(settings.card(0).streamId.empty());
    QCOMPARE(settings.cardCount(), ReceiveSettings::kDefaultCardCount);
}

void TestReceiveSettings::outOfRangeValuesAreClamped()
{
    // A hand-edited or older file must not push the shader outside its band or the buffer past the
    // ceiling; the store is the last place that can guarantee the range.
    ReceiveSettings settings;
    ReceiveCardSettings card;
    card.bufferMs = 900;
    card.splitFraction = 0.95;
    card.alphaLift = 3.0;
    settings.setCard(0, card);

    const ReceiveCardSettings loaded = settings.card(0);
    QCOMPARE(loaded.bufferMs, ReceiveSettings::kMaxBufferMs);
    QCOMPARE(loaded.splitFraction, ReceiveSettings::kMaxSplitFraction);
    QCOMPARE(loaded.alphaLift, ReceiveSettings::kMaxAlphaLift);
    QCOMPARE(ReceiveSettings::effectiveBufferMs(900, 900), ReceiveSettings::kMaxBufferMs);
}

void TestReceiveSettings::corruptBlobFallsBackToDefaults()
{
    ReceiveSettings settings;
    QSettings raw = versus::ui::presets::uiSettings();
    raw.setValue(QStringLiteral("receive/card/2"), QByteArray("not-a-dpapi-blob"));
    raw.sync();

    const ReceiveCardSettings loaded = settings.card(2);
    QVERIFY(loaded.streamId.empty());
    QCOMPARE(loaded.volume, 100);
    QVERIFY(loaded.limitedRange);
    QVERIFY2(!loaded.autoStart, "a card that cannot be read must not start on launch");
}

void TestReceiveSettings::storedBlobDecryptsBackToTheSameCard()
{
    // The literal-absence check alone would pass for any encoding, so decrypt and compare too.
    ReceiveSettings settings;
    ReceiveCardSettings card;
    card.streamId = "https://vdo.ninja/?view=guest9";
    card.label = "Guest Nine";
    card.alphaGain = 1.4;
    card.autoStart = true;
    settings.setCard(4, card);

    QSettings raw = versus::ui::presets::uiSettings();
    const QByteArray stored = raw.value(QStringLiteral("receive/card/4")).toByteArray();
    const QByteArray decrypted = versus::ui::presets::protectBytes(stored, true);
    QVERIFY(!decrypted.isEmpty());
    QVERIFY2(decrypted.contains("vdo.ninja"), decrypted.constData());
    QVERIFY2(decrypted.contains("Guest Nine"), decrypted.constData());

    const ReceiveCardSettings roundTripped = settings.card(4);
    QCOMPARE(QString::fromStdString(roundTripped.streamId), QString::fromStdString(card.streamId));
    QVERIFY(roundTripped.autoStart);
    QCOMPARE(roundTripped.alphaGain, 1.4);
}
QTEST_GUILESS_MAIN(TestReceiveSettings)
#include "test_receive_settings.moc"
