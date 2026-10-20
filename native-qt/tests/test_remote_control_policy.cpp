#include <QtTest/QtTest>

#include "versus/app/remote_control_policy.h"

class TestRemoteControlPolicy : public QObject {
    Q_OBJECT

  private slots:
    void authorizeToken_data();
    void authorizeToken();
    void compareToken();
};

void TestRemoteControlPolicy::authorizeToken_data() {
    QTest::addColumn<bool>("remoteControlEnabled");
    QTest::addColumn<QByteArray>("suppliedToken");
    QTest::addColumn<QByteArray>("configuredToken");
    QTest::addColumn<bool>("expected");

    // A room peer that self-asserts the VDO.Ninja director flag supplies no
    // token, so it must never authorize shared control.
    QTest::newRow("director-flag-no-token") << true << QByteArray("") << QByteArray("secret") << false;
    QTest::newRow("remote-control-disabled") << false << QByteArray("secret") << QByteArray("secret") << false;
    // No configured token must deny rather than authorize: the stream id is
    // public to every viewer, so it can never stand in for a secret.
    QTest::newRow("no-configured-token") << true << QByteArray("secret") << QByteArray("") << false;
    QTest::newRow("wrong-token") << true << QByteArray("wrong") << QByteArray("secret") << false;
    QTest::newRow("both-empty") << true << QByteArray("") << QByteArray("") << false;
    QTest::newRow("matching-token") << true << QByteArray("secret") << QByteArray("secret") << true;
}

void TestRemoteControlPolicy::authorizeToken() {
    QFETCH(bool, remoteControlEnabled);
    QFETCH(QByteArray, suppliedToken);
    QFETCH(QByteArray, configuredToken);
    QFETCH(bool, expected);

    QCOMPARE(
        versus::app::isRemoteControlAuthorized(
            remoteControlEnabled,
            suppliedToken.toStdString(),
            configuredToken.toStdString()),
        expected);
}

void TestRemoteControlPolicy::compareToken() {
    QVERIFY(versus::app::constantTimeEquals("secret", "secret"));
    QVERIFY(!versus::app::constantTimeEquals("secret", "secreT"));
    QVERIFY(!versus::app::constantTimeEquals("secret", "secret2"));
    QVERIFY(!versus::app::constantTimeEquals("secret", ""));
    QVERIFY(versus::app::constantTimeEquals("", ""));
}

QTEST_MAIN(TestRemoteControlPolicy)
#include "test_remote_control_policy.moc"
