#include <QtTest/QtTest>
#include <QJsonDocument>
#include <QSettings>
#include <QTemporaryDir>

#include "versus/ui/preset_store.h"

namespace presets = versus::ui::presets;

namespace {
const QString kDot = QString::fromUtf8("\xC2\xB7");
}

class TestPresetStore : public QObject {
    Q_OBJECT

  private slots:
    void initTestCase();
    void init();

    void roundTripsConnectionPreset();
    void rejectsUnknownVersion();
    void loadConnectionIgnoresCorruptBlob();
    void loadQualityIgnoresInvalidJson();
    void protectsPasswordInStorage();
    void loadsPlainFallbackBlob();
    void slotKeyCountsAndGrowth();
    void maskedPasswordMasksNonEmptyOnly();

    void matchingValuesAreClean();
    void overrideDoesNotDirtyConnection();
    void manualQualityEditIsCustom();
    void connectionApplyKeepsOverride();
    void goingLiveTextCombinesChips();
    void presetSummaryIncludesQuality();
    void saveDialogSummaryStatesQuality();

  private:
    QTemporaryDir settingsDir_;
};

namespace {
presets::ConnectionPreset samplePreset()
{
    presets::ConnectionPreset preset;
    preset.name = QStringLiteral("Sneakomalice Reactive");
    preset.identity.stream = QStringLiteral("NINJATEST2");
    preset.identity.room = QStringLiteral("PixiMeatTest1");
    preset.identity.password = QStringLiteral("p+1 secret");
    preset.identity.label = QStringLiteral("Stream label (optional)");
    preset.identity.audioSource = QStringLiteral("selected-window");
    preset.identity.includeMicrophone = true;
    preset.identity.microphoneDeviceId = QStringLiteral("{0.0.1.00000000}.{dev}");
    preset.quality.resolution = QStringLiteral("1280x720");
    preset.quality.fps = 30;
    preset.quality.bitratePresetKbps = 2500;
    preset.quality.customBitrateKbps = 4000;
    preset.quality.encoderMode = QStringLiteral("auto");
    return preset;
}

presets::QualityPreset qualityPreset(const QString &name, const QString &resolution,
                                     int fps, int kbps)
{
    presets::QualityPreset preset;
    preset.name = name;
    preset.quality.resolution = resolution;
    preset.quality.fps = fps;
    preset.quality.bitratePresetKbps = kbps;
    return preset;
}
}  // namespace

void TestPresetStore::initTestCase()
{
    QVERIFY(settingsDir_.isValid());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir_.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settingsDir_.path());
}

void TestPresetStore::init()
{
    QSettings settings = presets::uiSettings();
    settings.clear();
    settings.sync();
}

void TestPresetStore::roundTripsConnectionPreset()
{
    const auto preset = samplePreset();
    QSettings settings = presets::uiSettings();
    QVERIFY(presets::saveConnection(settings, 0, preset));

    const auto loaded = presets::loadConnection(settings, 0);
    QVERIFY(loaded.has_value());
    QCOMPARE(loaded->name, preset.name);
    QCOMPARE(loaded->identity.stream, preset.identity.stream);
    QCOMPARE(loaded->identity.room, preset.identity.room);
    QCOMPARE(loaded->identity.password, preset.identity.password);
    QCOMPARE(loaded->identity.label, preset.identity.label);
    QCOMPARE(loaded->identity.audioSource, preset.identity.audioSource);
    QCOMPARE(loaded->identity.includeMicrophone, preset.identity.includeMicrophone);
    QCOMPARE(loaded->identity.microphoneDeviceId, preset.identity.microphoneDeviceId);
    QVERIFY(loaded->quality == preset.quality);
}

void TestPresetStore::rejectsUnknownVersion()
{
    QJsonObject json = presets::connectionToJson(samplePreset());
    json.insert(QStringLiteral("version"), 2);
    QVERIFY(!presets::connectionFromJson(json).has_value());
}

void TestPresetStore::loadConnectionIgnoresCorruptBlob()
{
    QSettings settings = presets::uiSettings();
    settings.setValue(presets::slotKey(presets::StoreKind::Connection, 0),
                      QStringLiteral("AAAA"));
    QVERIFY(!presets::loadConnection(settings, 0).has_value());
}

void TestPresetStore::loadQualityIgnoresInvalidJson()
{
    QSettings settings = presets::uiSettings();
    settings.setValue(presets::slotKey(presets::StoreKind::Quality, 1),
                      QStringLiteral("%%%notjson%%%"));
    QVERIFY(!presets::loadQuality(settings, 1).has_value());
}

void TestPresetStore::protectsPasswordInStorage()
{
    const auto preset = samplePreset();
    QSettings settings = presets::uiSettings();
    QVERIFY(presets::saveConnection(settings, 0, preset));
    const QString raw =
        settings.value(presets::slotKey(presets::StoreKind::Connection, 0)).toString();

#ifdef _WIN32
    QVERIFY2(!raw.contains(preset.identity.password),
             "stored preset value must not contain the plaintext password");
    QVERIFY2(!raw.contains(QStringLiteral("PixiMeatTest1")),
             "stored preset value must not contain the plaintext room");
#endif
    const auto loaded = presets::loadConnection(settings, 0);
    QVERIFY(loaded.has_value());
    QCOMPARE(loaded->identity.password, preset.identity.password);
}

void TestPresetStore::loadsPlainFallbackBlob()
{
    // The no-DPAPI fallback shape: base64 of the compact JSON, no protection layer.
    const auto preset = samplePreset();
    const QByteArray json = QJsonDocument(presets::connectionToJson(preset)).toJson(QJsonDocument::Compact);
    QSettings settings = presets::uiSettings();
    settings.setValue(presets::slotKey(presets::StoreKind::Connection, 0), json.toBase64());

    const auto loaded = presets::loadConnection(settings, 0);
    QVERIFY(loaded.has_value());
    QCOMPARE(loaded->identity.stream, preset.identity.stream);
    QCOMPARE(loaded->identity.password, preset.identity.password);
}

void TestPresetStore::slotKeyCountsAndGrowth()
{
    QSettings settings = presets::uiSettings();
    QCOMPARE(presets::slotCount(settings, presets::StoreKind::Connection), 6);
    QVERIFY(presets::growSlots(settings, presets::StoreKind::Connection));
    QCOMPARE(presets::slotCount(settings, presets::StoreKind::Connection), 12);
    while (presets::slotCount(settings, presets::StoreKind::Connection) < 24) {
        QVERIFY(presets::growSlots(settings, presets::StoreKind::Connection));
    }
    QVERIFY(!presets::growSlots(settings, presets::StoreKind::Connection));

    QCOMPARE(presets::slotCount(settings, presets::StoreKind::Quality), 3);
    QVERIFY(presets::growSlots(settings, presets::StoreKind::Quality));
    QCOMPARE(presets::slotCount(settings, presets::StoreKind::Quality), 6);
    QVERIFY(presets::growSlots(settings, presets::StoreKind::Quality));
    QCOMPARE(presets::slotCount(settings, presets::StoreKind::Quality), 9);
    QVERIFY(!presets::growSlots(settings, presets::StoreKind::Quality));
}

void TestPresetStore::maskedPasswordMasksNonEmptyOnly()
{
    QCOMPARE(presets::maskedPassword(QString()), QString());
    QCOMPARE(presets::maskedPassword(QStringLiteral("secret")), QString(QChar(0x2022)).repeated(3));
}

void TestPresetStore::matchingValuesAreClean()
{
    const auto preset = samplePreset();
    const auto state = presets::chipState(preset, -1, preset.identity, preset.quality,
                                          std::nullopt, QString());
    QVERIFY(!state.identityDirty);
    QVERIFY(!state.qualityDirty);
    QCOMPARE(state.connectionName, preset.name);
    QCOMPARE(state.qualityName, QString());
}

void TestPresetStore::overrideDoesNotDirtyConnection()
{
    const auto preset = samplePreset();
    presets::QualitySettings overrideQuality = preset.quality;
    overrideQuality.resolution = QStringLiteral("1280x720");
    overrideQuality.fps = 30;
    overrideQuality.bitratePresetKbps = 2500;

    const auto state = presets::chipState(preset, 1, preset.identity, overrideQuality,
                                          overrideQuality, QStringLiteral("Reactive"));
    QVERIFY(!state.identityDirty);
    QVERIFY(!state.qualityDirty);
    QCOMPARE(state.qualityName, QStringLiteral("Reactive"));
}

void TestPresetStore::manualQualityEditIsCustom()
{
    const auto preset = samplePreset();
    presets::QualitySettings edited = preset.quality;
    edited.bitratePresetKbps = 9000;

    const auto state = presets::chipState(preset, -1, preset.identity, edited,
                                          std::nullopt, QString());
    QVERIFY(!state.identityDirty);
    QVERIFY(state.qualityDirty);
    QCOMPARE(state.qualityName, QStringLiteral("Custom quality"));
}

void TestPresetStore::connectionApplyKeepsOverride()
{
    const auto preset = samplePreset();
    presets::QualitySettings overrideQuality;
    overrideQuality.resolution = QStringLiteral("1280x720");
    overrideQuality.fps = 30;
    overrideQuality.bitratePresetKbps = 2500;

    const auto state = presets::chipState(preset, 1, preset.identity, overrideQuality,
                                          overrideQuality, QStringLiteral("Reactive"));
    QCOMPARE(state.qualityName, QStringLiteral("Reactive"));
    QVERIFY(!state.identityDirty);
    QVERIFY(!state.qualityDirty);
}

void TestPresetStore::goingLiveTextCombinesChips()
{
    presets::ChipState state;
    state.connectionName = QStringLiteral("Alice");
    state.qualityName = QStringLiteral("Reactive");
    QCOMPARE(presets::goingLiveText(state, QStringLiteral("room")),
             QStringLiteral("Going live as Alice ") + kDot + QStringLiteral(" Reactive"));

    state.qualityName.clear();
    QCOMPARE(presets::goingLiveText(state, QStringLiteral("room")),
             QStringLiteral("Going live as Alice"));

    state.identityDirty = true;
    QCOMPARE(presets::goingLiveText(state, QStringLiteral("room")),
             QStringLiteral("Going live as Alice *"));

    presets::ChipState none;
    QCOMPARE(presets::goingLiveText(none, QStringLiteral("abc")), QStringLiteral("Room: abc"));
}

void TestPresetStore::presetSummaryIncludesQuality()
{
    const auto preset = samplePreset();
    const QString summary = presets::presetSummary(preset);
    QVERIFY(summary.contains(QStringLiteral("PixiMeatTest1")));
    QVERIFY(summary.contains(QStringLiteral("1280x720")));
    QVERIFY(summary.contains(QStringLiteral("30 fps")));
    QVERIFY(summary.contains(QStringLiteral("2500 kbps")));
}

void TestPresetStore::saveDialogSummaryStatesQuality()
{
    const auto preset = samplePreset();
    const QString summary = presets::saveDialogSummary(preset);
    QVERIFY(summary.startsWith(QStringLiteral("quality: ")));
    QVERIFY(summary.contains(QStringLiteral("1280x720")));
    QVERIFY(summary.contains(QStringLiteral("30 fps")));
    QVERIFY(summary.contains(QStringLiteral("2500 kbps")));
}

QTEST_MAIN(TestPresetStore)
#include "test_preset_store.moc"
