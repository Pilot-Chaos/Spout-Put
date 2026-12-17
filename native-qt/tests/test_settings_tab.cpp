#include <QtTest>

#include <QCheckBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSettings>
#include <QSpinBox>
#include <QTemporaryDir>

#include "versus/receiver/scene_setup_settings.h"
#include "versus/ui/preset_store.h"
#include "versus/ui/receive_card.h"
#include "versus/ui/receive_tab.h"
#include "versus/ui/settings_tab.h"

class SettingsTabTest : public QObject {
    Q_OBJECT

  private slots:
    void initTestCase()
    {
        QVERIFY(settingsDir_.isValid());
        QCoreApplication::setOrganizationName(QStringLiteral("SpoutPutTest"));
        QCoreApplication::setApplicationName(QStringLiteral("SettingsTabTest"));
        // Redirect QSettings into a temp directory: the real profile must not be touched by a
        // test. uiSettings() uses a fixed organization/application name, so only the format and
        // path redirection keeps these writes out of the user's registry.
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir_.path());
    }

    void cleanup()
    {
        versus::receiver::SceneSetupSettings store;
        store.clear();
    }

    void settingsPersistenceRoundTripsAndEncryptsSecrets()
    {
        versus::receiver::SceneSetupSettings store;
        versus::receiver::SceneSetupConfig cfg;
        cfg.backend = versus::receiver::SceneSetupBackend::Streamlabs;
        cfg.sceneName = "Custom Receiver Scene";
        cfg.sourcePrefix = "Custom Prefix";
        cfg.skipConfirm = true;
        cfg.allowLan = true;
        cfg.obs.autoReadConfig = false;
        cfg.obs.host = "127.0.0.1";
        cfg.obs.port = 4466;
        cfg.obs.password = "obs-secret-pw";
        cfg.streamlabs.host = "127.0.0.1";
        cfg.streamlabs.port = 59651;
        cfg.streamlabs.token = "sl-secret-token";

        store.save(cfg);

        // Secrets must not be stored in plaintext under the raw QSettings blob.
        QSettings raw = versus::ui::presets::uiSettings();
        const QByteArray blob = raw.value(QStringLiteral("sceneSetup/credentials")).toByteArray();
        QVERIFY(!blob.isEmpty());
        QVERIFY(!blob.contains("obs-secret-pw"));
        QVERIFY(!blob.contains("sl-secret-token"));

        const versus::receiver::SceneSetupConfig loaded = store.load();
        QCOMPARE(loaded.backend, versus::receiver::SceneSetupBackend::Streamlabs);
        QCOMPARE(loaded.sceneName, std::string("Custom Receiver Scene"));
        QCOMPARE(loaded.sourcePrefix, std::string("Custom Prefix"));
        QCOMPARE(loaded.skipConfirm, true);
        QCOMPARE(loaded.allowLan, true);
        QCOMPARE(raw.value(QStringLiteral("sceneSetup/allowLan")).toBool(), true);
        QCOMPARE(loaded.obs.autoReadConfig, false);
        QCOMPARE(loaded.obs.port, 4466);
        QCOMPARE(loaded.obs.password, std::string("obs-secret-pw"));
        QCOMPARE(loaded.streamlabs.port, 59651);
        QCOMPARE(loaded.streamlabs.token, std::string("sl-secret-token"));
    }

    void sceneSetupControlsExposeAllowLanAndKeepSkipConfirm()
    {
        versus::ui::SettingsTab tab;
        auto *allowLan = tab.findChild<QCheckBox *>(QStringLiteral("sceneAllowLanCheck"));
        auto *warning = tab.findChild<QLabel *>(QStringLiteral("sceneAllowLanWarning"));
        auto *sceneName = tab.findChild<QLineEdit *>(QStringLiteral("sceneSetupSceneName"));
        auto *prefix = tab.findChild<QLineEdit *>(QStringLiteral("sceneSetupSourcePrefix"));
        auto *obsCheck = tab.findChild<QCheckBox *>(QStringLiteral("obsEnableCheck"));
        auto *obsTest = tab.findChild<QPushButton *>(QStringLiteral("obsTestButton"));
        QVERIFY(allowLan && warning && sceneName && prefix && obsCheck && obsTest);

        // Loopback-only by default, with no warning shown until the opt-in is ticked.
        QVERIFY(!allowLan->isChecked());
        QVERIFY(!warning->isVisibleTo(&tab));
        QVERIFY(!tab.config().allowLan);
        QVERIFY(!tab.config().skipConfirm);

        // Accessible names and label buddies for the scene controls.
        QCOMPARE(sceneName->accessibleName(), QStringLiteral("Dedicated scene name"));
        QCOMPARE(prefix->accessibleName(), QStringLiteral("Source name prefix"));
        QCOMPARE(obsCheck->accessibleName(), QStringLiteral("Enable OBS Studio scene setup"));
        QCOMPARE(obsTest->accessibleName(), QStringLiteral("Test OBS connection"));
        QCOMPARE(allowLan->accessibleName(),
                 QStringLiteral("Allow non-loopback (LAN) connections to OBS or Streamlabs"));
        bool sceneNameHasBuddy = false;
        bool prefixHasBuddy = false;
        for (QLabel *label : tab.findChildren<QLabel *>()) {
            if (label->buddy() == sceneName) sceneNameHasBuddy = true;
            if (label->buddy() == prefix) prefixHasBuddy = true;
        }
        QVERIFY(sceneNameHasBuddy);
        QVERIFY(prefixHasBuddy);

        allowLan->setChecked(true);
        QVERIFY(tab.config().allowLan);
        QVERIFY(warning->isVisibleTo(&tab));

        // skipConfirm is forwarded through applyConfig() and survives unrelated Settings edits.
        versus::receiver::SceneSetupConfig cfg = tab.config();
        cfg.skipConfirm = true;
        tab.applyConfig(cfg);
        QVERIFY(tab.config().skipConfirm);
        sceneName->setText(QStringLiteral("Another Receiver Scene"));
        QVERIFY(tab.config().skipConfirm);

        cfg.allowLan = false;
        tab.applyConfig(cfg);
        QVERIFY(!tab.config().allowLan);
        QVERIFY(!allowLan->isChecked());
        QVERIFY(!warning->isVisibleTo(&tab));
    }

    void settingsTabCardsStartOffAndAreMutuallyExclusive()
    {
        versus::ui::SettingsTab tab;
        auto *obsCheck = tab.findChild<QCheckBox *>(QStringLiteral("obsEnableCheck"));
        auto *slCheck = tab.findChild<QCheckBox *>(QStringLiteral("streamlabsEnableCheck"));
        auto *obsFields = tab.findChild<QWidget *>(QStringLiteral("obsFieldsHost"));
        auto *slFields = tab.findChild<QWidget *>(QStringLiteral("streamlabsFieldsHost"));
        QVERIFY(obsCheck && slCheck && obsFields && slFields);

        // Both off by default.
        QVERIFY(!obsCheck->isChecked());
        QVERIFY(!slCheck->isChecked());
        QVERIFY(!obsFields->isEnabled());
        QVERIFY(!slFields->isEnabled());
        QCOMPARE(tab.config().backend, versus::receiver::SceneSetupBackend::None);

        // Enabling OBS enables OBS fields and keeps Streamlabs greyed out.
        obsCheck->setChecked(true);
        QVERIFY(obsCheck->isChecked());
        QVERIFY(!slCheck->isChecked());
        QVERIFY(obsFields->isEnabled());
        QVERIFY(!slFields->isEnabled());
        QCOMPARE(tab.config().backend, versus::receiver::SceneSetupBackend::Obs);

        // Enabling Streamlabs unchecks OBS and greys out OBS fields.
        slCheck->setChecked(true);
        QVERIFY(!obsCheck->isChecked());
        QVERIFY(slCheck->isChecked());
        QVERIFY(!obsFields->isEnabled());
        QVERIFY(slFields->isEnabled());
        QCOMPARE(tab.config().backend, versus::receiver::SceneSetupBackend::Streamlabs);

        // Unchecking Streamlabs returns to None.
        slCheck->setChecked(false);
        QVERIFY(!obsFields->isEnabled());
        QVERIFY(!slFields->isEnabled());
        QCOMPARE(tab.config().backend, versus::receiver::SceneSetupBackend::None);
    }

    void receiveTabAndCardButtonsFollowSelectedBackend()
    {
        versus::ui::ReceiveTab receiveTab;
        receiveTab.setCardCount(2);

        auto *topBtn = receiveTab.findChild<QPushButton *>(QStringLiteral("receiveSceneSetupAll"));
        auto *card0 = receiveTab.card(0);
        auto *card0Btn = card0->findChild<QPushButton *>(QStringLiteral("receiveCard0SceneSetup"));
        QVERIFY(topBtn && card0 && card0Btn);

        // Configure a valid link on card 0.
        versus::receiver::ReceiveCardSettings s0;
        s0.streamId = "https://vdo.ninja/?view=PixiTest";
        s0.label = "PixiTest";
        card0->applySettings(s0);

        // None backend -> top button copies Lua names, per-card button is hidden.
        versus::receiver::SceneSetupConfig cfg;
        cfg.backend = versus::receiver::SceneSetupBackend::None;
        receiveTab.setSceneSetupConfig(cfg);
        QCOMPARE(topBtn->text(), QStringLiteral("Copy Spout names for Lua"));
        QVERIFY(topBtn->isEnabled());
        QVERIFY(!card0Btn->isVisibleTo(&receiveTab));
        QCOMPARE(receiveTab.formattedLuaSenderNames(), QStringLiteral("SpoutPut: PixiTest"));

        // OBS backend -> OBS wording, per-card button visible & enabled.
        cfg.backend = versus::receiver::SceneSetupBackend::Obs;
        receiveTab.setSceneSetupConfig(cfg);
        QCOMPARE(topBtn->text(), QStringLiteral("Setup all in OBS"));
        QVERIFY(topBtn->isEnabled());
        QCOMPARE(card0Btn->text(), QStringLiteral("Setup in OBS"));
        QVERIFY(card0Btn->isVisibleTo(&receiveTab));
        QVERIFY(card0Btn->isEnabled());

        // Card 1 has no link -> its button is visible but disabled.
        auto *card1Btn =
            receiveTab.card(1)->findChild<QPushButton *>(QStringLiteral("receiveCard1SceneSetup"));
        QVERIFY(card1Btn);
        QVERIFY(card1Btn->isVisibleTo(&receiveTab));
        QVERIFY(!card1Btn->isEnabled());

        // Streamlabs backend -> Streamlabs wording.
        cfg.backend = versus::receiver::SceneSetupBackend::Streamlabs;
        receiveTab.setSceneSetupConfig(cfg);
        QCOMPARE(topBtn->text(), QStringLiteral("Setup all in Streamlabs"));
        QCOMPARE(card0Btn->text(), QStringLiteral("Setup in Streamlabs"));
    }

  private:
    QTemporaryDir settingsDir_;
};

QTEST_MAIN(SettingsTabTest)
#include "test_settings_tab.moc"
