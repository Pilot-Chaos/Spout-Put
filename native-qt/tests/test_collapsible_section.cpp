#include <QtTest/QtTest>
#include <QCheckBox>
#include <QSettings>
#include <QTemporaryDir>
#include <QWidget>

#include "versus/ui/collapsible_section.h"

using versus::ui::CollapsibleSection;

class TestCollapsibleSection : public QObject {
    Q_OBJECT

  private slots:
    void initTestCase();
    void init();

    void persistsOpenState();
    void emitsOnChange();
    void hidesContentWhenClosed();
    void objectNamesFollowContract();
    void arrowTextTracksState();

  private:
    QTemporaryDir settingsDir_;
};

void TestCollapsibleSection::initTestCase()
{
    QVERIFY(settingsDir_.isValid());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir_.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settingsDir_.path());
}

void TestCollapsibleSection::init()
{
    QSettings settings(QSettings::IniFormat, QSettings::UserScope, QStringLiteral("Spout Put"),
                       QStringLiteral("Spout Put"));
    settings.clear();
    settings.sync();
}

void TestCollapsibleSection::persistsOpenState()
{
    auto *content = new QWidget;
    CollapsibleSection section(QStringLiteral("audio"), QStringLiteral("Audio"), content, false);
    QVERIFY(!section.isOpen());

    section.setOpen(true);
    QVERIFY(section.isOpen());

    CollapsibleSection restored(QStringLiteral("audio"), QStringLiteral("Audio"), new QWidget,
                                false);
    QVERIFY2(restored.isOpen(), "a closed-by-default section must remember it was opened");
}

void TestCollapsibleSection::emitsOnChange()
{
    CollapsibleSection section(QStringLiteral("room"), QStringLiteral("Room"), new QWidget, true);
    QSignalSpy spy(&section, &CollapsibleSection::expandedChanged);
    section.setOpen(false);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.takeFirst().at(0).toBool(), false);
}

void TestCollapsibleSection::hidesContentWhenClosed()
{
    auto *content = new QWidget;
    CollapsibleSection section(QStringLiteral("encoding"), QStringLiteral("Encoding"), content,
                               false);
    QVERIFY(content->isHidden());
    section.setOpen(true);
    QVERIFY(!content->isHidden());
}

void TestCollapsibleSection::objectNamesFollowContract()
{
    auto *content = new QWidget;
    CollapsibleSection section(QStringLiteral("advanced"), QStringLiteral("Advanced"), content,
                               false);
    auto *toggle = section.findChild<QCheckBox *>(QStringLiteral("sectionToggleAdvanced"));
    QVERIFY2(toggle != nullptr, "toggle must expose sectionToggle<Id>");
    QCOMPARE(toggle->text(), QStringLiteral("\u25B6  Advanced"));
    QCOMPARE(section.contentWidget()->objectName(), QStringLiteral("sectionContentAdvanced"));
}

void TestCollapsibleSection::arrowTextTracksState()
{
    CollapsibleSection section(QStringLiteral("room"), QStringLiteral("Room settings"),
                               new QWidget, false);
    auto *toggle = section.findChild<QCheckBox *>(QStringLiteral("sectionToggleRoom"));
    QVERIFY(toggle != nullptr);
    QCOMPARE(toggle->text(), QStringLiteral("\u25B6  Room settings"));
    section.setOpen(true);
    QCOMPARE(toggle->text(), QStringLiteral("\u25BC  Room settings"));
}

QTEST_MAIN(TestCollapsibleSection)
#include "test_collapsible_section.moc"
