#include <QtTest>

#include <QApplication>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QScreen>
#include <QSettings>
#include <QTabBar>
#include <QTabWidget>
#include <QTemporaryDir>

#include "versus/receiver/support_bundle.h"
#include "versus/ui/main_window.h"
#include "versus/ui/preset_store.h"
#include "versus/ui/send_tab.h"

using namespace versus::ui;

namespace versus::ui {

class MainWindowTestAccess {
  public:
    static void setSendTabLive(SendTab *tab, bool live)
    {
        if (tab != nullptr) {
            tab->isLive_ = live;
        }
    }
};

}  // namespace versus::ui

class TestMultistreamSendUi : public QObject {
    Q_OBJECT

  private:
    QTemporaryDir settingsDir_;

  private slots:
    void initTestCase()
    {
        QCoreApplication::setOrganizationName(QStringLiteral("VersusTestOrg"));
        QCoreApplication::setApplicationName(QStringLiteral("MultistreamSendUiTest"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QVERIFY(settingsDir_.isValid());
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir_.path());
    }

    void init()
    {
        QSettings settings = presets::uiSettings();
        settings.clear();
        settings.sync();
    }

    void tabCapGpuWarningCloseRetentionAndReopenIdle()
    {
        MainWindow::RuntimeOptions opts;
        opts.persistedSettingsEnabled = true;
        opts.systemIntegrationsEnabled = false;

        {
            MainWindow window(nullptr, opts);
            auto *tabs = window.findChild<QTabWidget *>(QStringLiteral("mainTabs"));
            auto *banner = window.findChild<QLabel *>(QStringLiteral("gpuLoadWarningBanner"));
            auto *strip = window.findChild<QWidget *>(QStringLiteral("senderStatusStrip"));
            QVERIFY(tabs != nullptr);
            QVERIFY(banner != nullptr);
            QVERIFY(strip != nullptr);

            QCOMPARE(window.senderTabCount(), 1);
            QCOMPARE(tabs->count(), 4);  // Send, + New sender, Receive, Settings
            QVERIFY(banner->isHidden());

            // Slot 0 never gets a close button.
            QVERIFY(tabs->tabBar()->tabButton(0, QTabBar::LeftSide) == nullptr);

            // Add up to 4 tabs: banner still hidden.
            for (int i = 1; i < 4; ++i) {
                QVERIFY(window.addSenderTab(-1, true) != nullptr);
            }
            QCOMPARE(window.senderTabCount(), 4);
            QVERIFY(banner->isHidden());

            // Edit slot 1's stream ID so we can verify retention across close & reopen.
            SendTab *slot1 = window.sendTabForSlot(1);
            QVERIFY(slot1 != nullptr);
            auto *slot1StreamEdit = slot1->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
            QVERIFY(slot1StreamEdit != nullptr);
            slot1StreamEdit->setText(QStringLiteral("retained_slot_two"));
            slot1->savePersistedSettings();

            // 5th tab triggers non-blocking GPU warning banner.
            QVERIFY(window.addSenderTab(-1, true) != nullptr);
            QCOMPARE(window.senderTabCount(), 5);
            QVERIFY(!banner->isHidden());

            // Status strip shows 5 sender chips + 1 aggregate receive chip and remains outside mainTabs even on Settings tab.
            tabs->setCurrentIndex(tabs->count() - 1);
            QCOMPARE(strip->findChildren<QPushButton *>().size(), 6);
            QVERIFY(strip->findChild<QPushButton *>(QStringLiteral("receiveStatusChip")) != nullptr);
            QVERIFY(!strip->isHidden());

            // Fill to hard cap 8: "+ New sender" disappears.
            while (window.senderTabCount() < MainWindow::kMaxSenderTabs) {
                QVERIFY(window.addSenderTab(-1, false) != nullptr);
            }
            QCOMPARE(window.senderTabCount(), 8);
            QVERIFY(window.addSenderTab(-1, false) == nullptr);
            QCOMPARE(tabs->count(), 10);  // 8 sender tabs + Receive + Settings

            // Slot 1+ has a close button; closing slot 1 restores "+ New sender" and retains slot 1 settings.
            QWidget *closeButton = tabs->tabBar()->tabButton(1, QTabBar::LeftSide);
            QVERIFY(closeButton != nullptr);
            QCOMPARE(closeButton->accessibleName(), QStringLiteral("Close Send 2"));
            QVERIFY(window.closeSenderTab(1, /*promptIfLive=*/false));
            QCOMPARE(window.senderTabCount(), 7);
            QCOMPARE(tabs->count(), 10);  // 7 sender tabs + "+ New sender" + Receive + Settings

            SendTab *reopenedSlot1 = window.addSenderTab(-1, false);
            QVERIFY(reopenedSlot1 != nullptr);
            QCOMPARE(reopenedSlot1->slot(), 1);
            auto *reopenedStreamEdit =
                reopenedSlot1->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
            QVERIFY(reopenedStreamEdit != nullptr);
            QCOMPARE(reopenedStreamEdit->text(), QStringLiteral("retained_slot_two"));
        }

        // Fresh MainWindow reopens persisted slots idle.
        {
            MainWindow reloaded(nullptr, opts);
            QCOMPARE(reloaded.senderTabCount(), 8);
            for (int s = 0; s < 8; ++s) {
                SendTab *t = reloaded.sendTabForSlot(s);
                QVERIFY(t != nullptr);
                QVERIFY(!t->isLive());
            }
        }
    }

    void duplicateLiveDestinationIsRejected()
    {
        MainWindow::RuntimeOptions opts;
        opts.persistedSettingsEnabled = false;
        opts.systemIntegrationsEnabled = false;

        MainWindow window(nullptr, opts);
        SendTab *first = window.primarySendTab();
        SendTab *second = window.addSenderTab(-1, true);
        QVERIFY(first != nullptr);
        QVERIFY(second != nullptr);

        auto *firstStream = first->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
        auto *secondStream = second->findChild<QLineEdit *>(QStringLiteral("streamIdInput"));
        QVERIFY(firstStream && secondStream);
        firstStream->setText(QStringLiteral("same_destination"));
        secondStream->setText(QStringLiteral("same_destination"));
        const QString destination = second->normalizedLiveDestinationKey();
        QVERIFY(!destination.isEmpty());

        QVERIFY2(window.validateUniqueDestination(second->slot(), destination).isEmpty(),
                 "an idle tab must not block a destination");
        MainWindowTestAccess::setSendTabLive(first, true);
        const QString conflict = window.validateUniqueDestination(second->slot(), destination);
        QCOMPARE(conflict, QStringLiteral("Destination already live on Send 1."));
        MainWindowTestAccess::setSendTabLive(first, false);
        QVERIFY(window.validateUniqueDestination(second->slot(), destination).isEmpty());
    }

    void presetsSyncAndSupportBundle()
    {
        MainWindow::RuntimeOptions opts;
        opts.persistedSettingsEnabled = true;
        opts.systemIntegrationsEnabled = false;

        MainWindow window(nullptr, opts);
        SendTab *tab0 = window.primarySendTab();
        SendTab *tab1 = window.addSenderTab(-1, true);
        QVERIFY(tab0 != nullptr);
        QVERIFY(tab1 != nullptr);

        // Save a connection preset from tab0 and verify tab1 receives the sync.
        tab0->saveConnectionPresetAs(0, QStringLiteral("SyncRoom"));
        QPushButton *chip1 = tab1->findChild<QPushButton *>(QStringLiteral("connectionPresetSlot0"));
        QVERIFY(chip1 != nullptr);
        QVERIFY(chip1->text().contains(QStringLiteral("SyncRoom")));

        // Verify combined diagnostics + support bundle logs.senders[].
        QTemporaryDir logDir;
        QVERIFY(logDir.isValid());
        const QString parentLog = logDir.filePath(QStringLiteral("parent.log"));
        const QString sender0Log = logDir.filePath(QStringLiteral("sender_0.log"));
        {
            QFile pf(parentLog);
            QVERIFY(pf.open(QIODevice::WriteOnly));
            pf.write("parent line 1\n");
        }
        {
            QFile sf(sender0Log);
            QVERIFY(sf.open(QIODevice::WriteOnly));
            sf.write("sender0 line 1\nsender0 line 2\n");
        }

        QJsonObject diagObj = QJsonDocument::fromJson(window.buildCombinedDiagnosticsJson()).object();
        QVERIFY(diagObj.contains(QStringLiteral("senders")));
        QJsonArray sendersArr = diagObj.value(QStringLiteral("senders")).toArray();
        QCOMPARE(sendersArr.size(), 2);

        // Attach sender0Log path to confirm support_bundle reads logs.senders[].
        QJsonObject first = sendersArr[0].toObject();
        first.insert(QStringLiteral("log_path"), sender0Log);
        sendersArr[0] = first;
        diagObj.insert(QStringLiteral("senders"), sendersArr);

        const QByteArray bundleBytes = versus::diagnostics::buildSupportBundle(
            QJsonDocument(diagObj).toJson(), parentLog, 50);
        const QJsonObject bundle = QJsonDocument::fromJson(bundleBytes).object();
        const QJsonArray bundledSenders =
            bundle.value(QStringLiteral("logs")).toObject().value(QStringLiteral("senders")).toArray();
        QCOMPARE(bundledSenders.size(), 2);
        QCOMPARE(bundledSenders[0].toObject().value(QStringLiteral("slot")).toInt(), 0);
        QCOMPARE(bundledSenders[0].toObject().value(QStringLiteral("lines")).toArray().size(), 2);
    }

    void scrollableTabsBoundedMinimumWidthAndStableChips()
    {
        MainWindow::RuntimeOptions opts;
        opts.persistedSettingsEnabled = false;
        opts.systemIntegrationsEnabled = false;

        MainWindow window(nullptr, opts);
        window.show();
        QCoreApplication::processEvents();

        auto *tabs = window.findChild<QTabWidget *>(QStringLiteral("mainTabs"));
        QVERIFY(tabs != nullptr);
        QVERIFY(tabs->usesScrollButtons());
        QVERIFY(tabs->tabBar() != nullptr);
        QVERIFY(tabs->tabBar()->usesScrollButtons());

        SendTab *tab0 = window.primarySendTab();
        QVERIFY(tab0 != nullptr);
        const int requiredWidth = tab0->requiredContentWidth();
        QVERIFY(requiredWidth > 760);

        int maxReasonableMinWidth = 1280;
        if (QScreen *scr = window.screen() ? window.screen() : QGuiApplication::primaryScreen()) {
            const int avail = scr->availableGeometry().width();
            if (avail > 0) {
                maxReasonableMinWidth = std::min(maxReasonableMinWidth, std::max(760, avail - 40));
            }
        }
        const int expectedMinWidth = std::min(std::max(760, requiredWidth + 16), maxReasonableMinWidth);
        QCOMPARE(window.minimumWidth(), expectedMinWidth);
        QVERIFY(window.minimumWidth() >= 760);

        const int initialMinWidth = window.minimumWidth();

        QPointer<QPushButton> chip0 =
            window.findChild<QPushButton *>(QStringLiteral("senderStatusChip_0"));
        QVERIFY(chip0 != nullptr);

        // Rapid status, state, and source switches must reuse chip0 in place and never reparent it
        // into a top-level window.
        auto *sourceMode = tab0->findChild<QComboBox *>(QStringLiteral("sourceModeSelect"));
        QVERIFY(sourceMode != nullptr);
        sourceMode->setCurrentIndex(1);
        sourceMode->setCurrentIndex(2);
        sourceMode->setCurrentIndex(0);
        for (int i = 0; i < 6; ++i) {
            emit tab0->stateChanged(0);
            emit tab0->statusChanged(0, QStringLiteral("Status %1").arg(i), QStringLiteral("connecting"));
            emit tab0->titleContextChanged(0);
        }
        QCoreApplication::processEvents();

        QVERIFY(!chip0.isNull());
        QCOMPARE(window.findChild<QPushButton *>(QStringLiteral("senderStatusChip_0")), chip0.data());
        for (QWidget *topLevel : QApplication::topLevelWidgets()) {
            QVERIFY2(qobject_cast<QPushButton *>(topLevel) == nullptr,
                     "Status strip chip leaked as a top-level stub window");
        }

        // Adding all 8 sender tabs must keep minimumWidth bounded (tab bar scrolls instead).
        for (int i = 1; i < MainWindow::kMaxSenderTabs; ++i) {
            QVERIFY(window.addSenderTab(-1, true) != nullptr);
        }
        QCoreApplication::processEvents();
        QCOMPARE(window.minimumWidth(), initialMinWidth);
    }
};

QTEST_MAIN(TestMultistreamSendUi)
#include "test_multistream_send_ui.moc"
