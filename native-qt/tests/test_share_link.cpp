#include <QtTest/QtTest>

#include "versus/ui/share_link.h"

namespace share = versus::ui::share;

class TestShareLink : public QObject {
    Q_OBJECT

  private slots:
    void parsesPushViewAndStreamId();
    void rejectsPlainTextAndForeignUrls();
    void viewerUrlMatchesSignalingFormat();
    void viewerUrlHonoursPasswordFalse();
    void viewerUrlAddsRedAndPcmSuffix();
    void viewerUrlSanitizesStreamIdPunctuation();
    void pushUrlReusesRoomAndPassword();
    void invalidClipboardYieldsNoUrl();
    void uniqueNamesDiffer();
};

namespace {
share::AudioParams stereo() { return share::AudioParams{}; }
share::AudioParams mono()
{
    share::AudioParams params;
    params.channels = 1;
    return params;
}
}  // namespace

void TestShareLink::parsesPushViewAndStreamId()
{
    auto push = share::parseLink(QStringLiteral("https://vdo.ninja/?push=abc&room=r&password=p"));
    QVERIFY(push.valid);
    QVERIFY(push.isUrl);
    QCOMPARE(push.streamId, QStringLiteral("abc"));
    QCOMPARE(push.room, QStringLiteral("r"));
    QCOMPARE(push.password, QStringLiteral("p"));

    auto view = share::parseLink(QStringLiteral("https://vdo.ninja/?view=xyz"));
    QVERIFY(view.valid);
    QCOMPARE(view.streamId, QStringLiteral("xyz"));

    auto bare = share::parseLink(QStringLiteral("abc"));
    QVERIFY(bare.valid);
    QVERIFY(!bare.isUrl);
    QCOMPARE(bare.streamId, QStringLiteral("abc"));
}

void TestShareLink::rejectsPlainTextAndForeignUrls()
{
    QVERIFY(!share::parseLink(QStringLiteral("hello")).isUrl);
    QVERIFY(!share::parseLink(QStringLiteral("https://example.com/?view=x")).valid);
    QVERIFY(!share::parseLink(QString()).valid);
}

void TestShareLink::viewerUrlMatchesSignalingFormat()
{
    share::Link link;
    link.streamId = QStringLiteral("abc");
    link.room = QStringLiteral("r 1");
    link.password = QStringLiteral("p+1");
    link.valid = true;

    QCOMPARE(share::viewerUrlFor(link, mono()),
             QStringLiteral("https://vdo.ninja/?view=abc&room=r%201&solo&password=p%2B1"
                            "&stereo=0&ab=510&cleanoutput"));
    QVERIFY(share::viewerUrlFor(link, stereo())
                .contains(QStringLiteral("&stereo=1&ab=510&cleanoutput")));
}

void TestShareLink::viewerUrlHonoursPasswordFalse()
{
    share::Link link;
    link.streamId = QStringLiteral("abc");
    link.password = QStringLiteral("false");
    link.valid = true;
    QCOMPARE(share::viewerUrlFor(link, stereo()),
             QStringLiteral("https://vdo.ninja/?view=abc&password=false&stereo=1&ab=510&cleanoutput"));
}

void TestShareLink::viewerUrlAddsRedAndPcmSuffix()
{
    share::Link link;
    link.streamId = QStringLiteral("abc");
    link.valid = true;
    share::AudioParams red = stereo();
    red.red = true;
    QVERIFY(share::viewerUrlFor(link, red).endsWith(QStringLiteral("&audiocodec=red")));

    red.pcm = true;
    QVERIFY(share::viewerUrlFor(link, red).endsWith(QStringLiteral("&audiocodec=pcm")));

    share::AudioParams sixCh;
    sixCh.channels = 6;
    sixCh.red = true;
    sixCh.pcm = true;
    QCOMPARE(share::viewerUrlFor(link, sixCh),
             QStringLiteral("https://vdo.ninja/?view=abc&stereo=4&ab=510&cleanoutput"));
}

void TestShareLink::viewerUrlSanitizesStreamIdPunctuation()
{
    // e39c868: viewerUrlFor() sends the id through the signalling sanitizer, so a name the push URL
    // would sanitize on the wire is not offered to the viewer as a different, dead link.
    share::Link dotted;
    dotted.streamId = QStringLiteral("cam.test");
    dotted.valid = true;
    QVERIFY(share::viewerUrlFor(dotted, stereo())
                .startsWith(QStringLiteral("https://vdo.ninja/?view=cam_test&")));

    share::Link hyphenAndSpace;
    hyphenAndSpace.streamId = QStringLiteral("my-stream 1");
    hyphenAndSpace.valid = true;
    QVERIFY(share::viewerUrlFor(hyphenAndSpace, stereo())
                .startsWith(QStringLiteral("https://vdo.ninja/?view=my_stream_1&")));

    const share::Link parsed =
        share::parseLink(QStringLiteral("https://vdo.ninja/?push=rasta.face&room=r1"));
    QVERIFY(parsed.valid);
    QVERIFY(share::viewerUrlFor(parsed, stereo())
                .startsWith(QStringLiteral("https://vdo.ninja/?view=rasta_face&room=r1&solo")));
}

void TestShareLink::pushUrlReusesRoomAndPassword()
{
    const auto result = share::pushUrlFromLink(
        QStringLiteral("https://vdo.ninja/?view=abc&room=room1&password=pw"));
    QVERIFY2(result.error.isEmpty(), qPrintable(result.error));
    QVERIFY(result.name.startsWith(QStringLiteral("gc_")));
    QVERIFY(result.url.startsWith(QStringLiteral("https://vdo.ninja/?push=")));
    QVERIFY(result.url.contains(QStringLiteral("&room=room1")));
    QVERIFY(result.url.contains(QStringLiteral("&password=pw")));
}

void TestShareLink::invalidClipboardYieldsNoUrl()
{
    const auto result = share::pushUrlFromLink(QStringLiteral("hello"));
    QVERIFY(result.url.isEmpty());
    QVERIFY(result.name.isEmpty());
    QVERIFY(!result.error.isEmpty());
}

void TestShareLink::uniqueNamesDiffer()
{
    const QString first = share::uniqueStreamName();
    const QString second = share::uniqueStreamName();
    QVERIFY(first.startsWith(QStringLiteral("gc_")));
    QCOMPARE(first.size(), 11);
    QVERIFY(first != second);
}

QTEST_MAIN(TestShareLink)
#include "test_share_link.moc"
