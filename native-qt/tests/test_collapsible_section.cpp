#include <QtTest/QtTest>
#include <QImage>
#include <QSettings>
#include <QTemporaryDir>
#include <QToolButton>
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
    void arrowIconTracksState();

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
    auto *toggle = section.findChild<QToolButton *>(QStringLiteral("sectionToggleAdvanced"));
    QVERIFY2(toggle != nullptr, "toggle must expose sectionToggle<Id>");
    QCOMPARE(toggle->text(), QStringLiteral("Advanced"));
    QCOMPARE(toggle->iconSize(), QSize(18, 18));
    QVERIFY(!toggle->icon().isNull());
    const QImage closedIcon = toggle->icon().pixmap(18, 18).toImage();
    section.setOpen(true);
    QVERIFY(toggle->icon().pixmap(18, 18).toImage() != closedIcon);
    QCOMPARE(toggle->iconSize(), QSize(18, 18));
    QCOMPARE(section.contentWidget()->objectName(), QStringLiteral("sectionContentAdvanced"));
}

void TestCollapsibleSection::arrowIconTracksState()
{
    CollapsibleSection section(QStringLiteral("room"), QStringLiteral("Room settings"),
                               new QWidget, false);
    auto *toggle = section.findChild<QToolButton *>(QStringLiteral("sectionToggleRoom"));
    QVERIFY(toggle != nullptr);
    QCOMPARE(toggle->iconSize(), QSize(18, 18));
    const QImage closedIcon = toggle->icon().pixmap(18, 18).toImage();
    section.setOpen(true);
    QVERIFY(toggle->icon().pixmap(18, 18).toImage() != closedIcon);
    QCOMPARE(toggle->iconSize(), QSize(18, 18));
}

QTEST_MAIN(TestCollapsibleSection)
#include "test_collapsible_section.moc"
