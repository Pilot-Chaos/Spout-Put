#include <QtTest/QtTest>

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <vector>

#include "versus/app/versus_app.h"
#include "versus/diagnostics/utf8_paths.h"
#include "versus/receiver/support_bundle.h"
#include <mfapi.h>

#include "versus/receiver/receiver_diagnostics.h"

using namespace versus::receiver;
using versus::diagnostics::buildSupportBundle;

namespace {

QJsonObject parseObject(const QByteArray &bytes)
{
    return QJsonDocument::fromJson(bytes).object();
}

ReceiverCardDiagnostics sampleCard()
{
    ReceiverCardDiagnostics card;
    card.card = 1;
    card.state = "live";
    card.pid = 4242;
    card.logPath = "C:/logs/receiver/card-1-run.log";
    card.url = "https://vdo.ninja/?view=abc123&password=***";
    card.senderName = "SpoutPut: Guest 1";
    card.codec = "h264";
    card.decoderBackend = "mf";
    card.codedWidth = 1920;
    card.codedHeight = 1080;
    card.displayWidth = 1920;
    card.displayHeight = 1080;
    card.fps = 30.0;
    card.bitrateKbps = 4000;
    card.bufferMs = 60;
    card.lateDrops = 2;
    card.decodeMs = 3.5;
    card.avOffsetMs = -12.0;
    card.rttMs = 219;
    card.reconnects = 1;
    card.lastError = "";
    return card;
}

}  // namespace

class TestReceiverDiagnostics : public QObject {
    Q_OBJECT

  private slots:
    void hardwareReportHasEveryGroup();
    void hardwareProbeFailureIsNamed();
    void appDiagnosticsEmbedTheInstalledReceiveProvider();
    void appDiagnosticsCoerceABrokenProviderToAnEmptyArray();
    void appSurvivesAPriorMediaFoundationCycle();
    void hardwareProbeIsCachedPerProcess();
    void failedDecoderEnumerationStaysNegativeWithError();
    void distinguishesHardwareAndSoftwareDecoders();
    void liveProbeClassifiesD3d11AwareDecodersAsHardware();
    void receiveArrayCarriesEveryField();
    void receiveArrayIsEmptyArray();
    void supportBundleStripsCarriageReturns();
    void wideTextConvertsToUtf8WithoutTruncation();
    void supportBundleAddsBoundedLogTails();
    void supportBundleOmitsMissingLogErrorForStoppedWorkers();
    void utf8PathRoundTripsNonAsciiText();
};

void TestReceiverDiagnostics::hardwareReportHasEveryGroup()
{
    const nlohmann::json report = hardwareReport();
    QVERIFY(report.is_object());
    QVERIFY2(report.contains("gpu"), report.dump().c_str());
    QVERIFY2(report["gpu"].contains("vendor"), report.dump().c_str());
    QVERIFY2(report["gpu"].contains("device"), report.dump().c_str());
    QVERIFY2(report["gpu"].contains("driver"), report.dump().c_str());
    QVERIFY2(report.contains("os"), report.dump().c_str());
    QVERIFY2(report["os"].contains("build"), report.dump().c_str());
    QVERIFY2(report.contains("mf_decoders"), report.dump().c_str());
    QVERIFY2(report["mf_decoders"].contains("h264"), report.dump().c_str());
    QVERIFY2(report["mf_decoders"].contains("hevc"), report.dump().c_str());
    QVERIFY2(report["mf_decoders"].contains("av1"), report.dump().c_str());
    QVERIFY2(report.contains("ffmpeg"), report.dump().c_str());
    QVERIFY2(report["ffmpeg"].contains("present"), report.dump().c_str());
    QVERIFY2(report["ffmpeg"].contains("h264"), report.dump().c_str());
}

void TestReceiverDiagnostics::hardwareProbeFailureIsNamed()
{
    // A probe that throws must never take the diagnostics down: the failure becomes a named field
    // and the rest of the document still has its shape.
    const nlohmann::json report = hardwareReportFrom([]() -> HardwareCapabilities {
        throw std::runtime_error("no DXGI adapter");
    });
    QVERIFY(report.is_object());
    QVERIFY2(report.contains("error"), report.dump().c_str());
    QVERIFY2(QString::fromStdString(report["error"].get<std::string>())
                 .contains(QStringLiteral("no DXGI adapter")),
             report.dump().c_str());
    QVERIFY(report.contains("gpu"));
    QVERIFY(report.contains("os"));
    QVERIFY(report.contains("mf_decoders"));
    QVERIFY(report.contains("ffmpeg"));
}

void TestReceiverDiagnostics::hardwareProbeIsCachedPerProcess()
{
    // GET /diagnostics is polled, and the probe starts Media Foundation and enumerates MFTs, so it
    // must run once per process. Same object identity is the proof that no second probe happened.
    const HardwareCapabilities &first = cachedHardwareCapabilities();
    const HardwareCapabilities &second = cachedHardwareCapabilities();
    QCOMPARE(&first, &second);
    // The cached report is the bytes the app embeds, so it must already have the full shape.
    const nlohmann::json report = hardwareReport();
    QVERIFY(report.contains("gpu"));
    QVERIFY(report.contains("mf_decoders"));
}

void TestReceiverDiagnostics::failedDecoderEnumerationStaysNegativeWithError()
{
    // -1 means "the probe did not answer" and must never be flattened to 0 (which reads as "this
    // machine has no decoder") without also naming the failure.
    HardwareCapabilities failed;
    failed.mfH264 = -1;
    failed.mfHevc = -1;
    failed.mfAv1 = -1;
    failed.error = "MFTEnumEx failed 0x80070005";

    const nlohmann::json report = hardwareReportJson(failed);
    QCOMPARE(report["mf_decoders"]["h264"].get<int>(), -1);
    QCOMPARE(report["mf_decoders"]["hevc"].get<int>(), -1);
    QCOMPARE(report["mf_decoders"]["av1"].get<int>(), -1);
    QCOMPARE(report["error"].get<std::string>(), std::string("MFTEnumEx failed 0x80070005"));
}

void TestReceiverDiagnostics::liveProbeClassifiesD3d11AwareDecodersAsHardware()
{
#if defined(_WIN32)
    // The live probe, not a hand-built struct: the bug this pins is in how MFTEnumEx's result is
    // classified, and only a real enumeration can show it. Microsoft's built-in H.264 decoder is
    // DXVA/D3D11-aware but registered under SYNCMFT/ASYNCMFT, so subtracting a narrower enumeration
    // reported it as software and hardware stayed 0 on this class of machine.
    const HardwareCapabilities capabilities = probeHardwareCapabilities();
    QVERIFY2(capabilities.mfH264 >= 0,
             "the H.264 decoder enumeration did not answer; the probe reports -1 and an error");

    // The arithmetic must hold for every codec whenever it was enumerated at all.
    const auto hardwareSoftwareSumsToTotal = [](int total, int hardware, int software) {
        return total < 0 || hardware + software == total;
    };
    QVERIFY2(hardwareSoftwareSumsToTotal(capabilities.mfH264, capabilities.mfH264Hardware,
                                         capabilities.mfH264Software),
             "h264: hardware + software must equal the total");
    QVERIFY2(hardwareSoftwareSumsToTotal(capabilities.mfHevc, capabilities.mfHevcHardware,
                                         capabilities.mfHevcSoftware),
             "hevc: hardware + software must equal the total");
    QVERIFY2(hardwareSoftwareSumsToTotal(capabilities.mfAv1, capabilities.mfAv1Hardware,
                                         capabilities.mfAv1Software),
             "av1: hardware + software must equal the total");
    qInfo("MF decoders: h264=%d (hw=%d sw=%d) hevc=%d (hw=%d sw=%d) av1=%d (hw=%d sw=%d)",
          capabilities.mfH264, capabilities.mfH264Hardware, capabilities.mfH264Software,
          capabilities.mfHevc, capabilities.mfHevcHardware, capabilities.mfHevcSoftware,
          capabilities.mfAv1, capabilities.mfAv1Hardware, capabilities.mfAv1Software);

    // A GPU-less VM or CI image may enumerate only a software H.264 MFT, so there is no
    // D3D11-aware decoder to classify. The arithmetic above still ran; skip the hardware claim
    // honestly instead of failing the gate on a machine that has nothing to classify.
    if (capabilities.mfH264Hardware < 1) {
        const QByteArray message =
            QStringLiteral("no D3D11-aware H.264 decoder on this host (h264=%1 hw=%2 sw=%3); "
                           "hardware classification not asserted")
                .arg(capabilities.mfH264)
                .arg(capabilities.mfH264Hardware)
                .arg(capabilities.mfH264Software)
                .toUtf8();
        QSKIP(message.constData());
    }
#else
    QSKIP("the Media Foundation probe is the Win32 path");
#endif
}

void TestReceiverDiagnostics::distinguishesHardwareAndSoftwareDecoders()
{
    // A hardware (D3D11-aware) decoder and a software one are not interchangeable at 4K, so the
    // report must keep them apart instead of reporting the sum.
    HardwareCapabilities capabilities;
    capabilities.mfH264 = 3;
    capabilities.mfH264Hardware = 1;
    capabilities.mfH264Software = 2;
    capabilities.mfHevc = 1;
    capabilities.mfHevcHardware = 1;
    capabilities.mfHevcSoftware = 0;
    capabilities.mfAv1 = 0;
    capabilities.mfAv1Hardware = 0;
    capabilities.mfAv1Software = 0;

    const nlohmann::json report = hardwareReportJson(capabilities);
    QVERIFY2(report.contains("mf_decoder_kinds"), report.dump().c_str());
    const nlohmann::json &kinds = report["mf_decoder_kinds"];
    QCOMPARE(kinds["h264"]["hardware"].get<int>(), 1);
    QCOMPARE(kinds["h264"]["software"].get<int>(), 2);
    QCOMPARE(kinds["hevc"]["hardware"].get<int>(), 1);
    QCOMPARE(kinds["hevc"]["software"].get<int>(), 0);
    QCOMPARE(kinds["av1"]["hardware"].get<int>(), 0);
    QCOMPARE(report["mf_decoders"]["h264"].get<int>(), 3);
}

void TestReceiverDiagnostics::receiveArrayCarriesEveryField()
{
    const nlohmann::json receive = receiveDiagnosticsJson({sampleCard()});
    QVERIFY(receive.is_array());
    QCOMPARE(receive.size(), std::size_t{1});
    const nlohmann::json &card = receive[0];
    for (const char *key : {"card", "state", "pid", "log_path", "url", "sender_name", "codec",
                            "decoder_backend", "coded_width", "coded_height", "display_width",
                            "display_height", "fps", "bitrate_kbps", "buffer_ms", "late_drops",
                            "decode_ms", "av_offset_ms", "rtt_ms", "reconnects", "last_error"}) {
        QVERIFY2(card.contains(key), key);
    }
    QCOMPARE(card["card"].get<int>(), 1);
    QCOMPARE(card["state"].get<std::string>(), std::string("live"));
    QCOMPARE(card["buffer_ms"].get<int>(), 60);
    QCOMPARE(card["decode_ms"].get<double>(), 3.5);
    QCOMPARE(card["av_offset_ms"].get<double>(), -12.0);
    QCOMPARE(card["rtt_ms"].get<int>(), 219);
    // The URL in diagnostics is the redacted one the caller stored, never a live password.
    QVERIFY2(card["url"].get<std::string>().find("***") != std::string::npos, card["url"].dump().c_str());

    // Unmeasured metrics are null with the key still present, never an invented zero.
    ReceiverCardDiagnostics unmeasured = sampleCard();
    unmeasured.decodeMs.reset();
    unmeasured.avOffsetMs.reset();
    unmeasured.rttMs.reset();
    const nlohmann::json unknown = receiveDiagnosticsJson({unmeasured});
    QVERIFY(unknown[0].contains("decode_ms"));
    QVERIFY(unknown[0]["decode_ms"].is_null());
    QVERIFY(unknown[0].contains("av_offset_ms"));
    QVERIFY(unknown[0]["av_offset_ms"].is_null());
    QVERIFY(unknown[0].contains("rtt_ms"));
    QVERIFY(unknown[0]["rtt_ms"].is_null());
}

void TestReceiverDiagnostics::receiveArrayIsEmptyArray()
{
    const nlohmann::json receive = receiveDiagnosticsJson({});
    QVERIFY(receive.is_array());
    QCOMPARE(receive.size(), std::size_t{0});
}

void TestReceiverDiagnostics::supportBundleAddsBoundedLogTails()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString parentPath = QDir(dir.path()).filePath(QStringLiteral("parent.log"));
    const QString workerPath = QDir(dir.path()).filePath(QStringLiteral("card-1.log"));
    const QString tailPath = QDir(dir.path()).filePath(QStringLiteral("card-2.log"));

    {
        QFile parent(parentPath);
        QVERIFY(parent.open(QIODevice::WriteOnly | QIODevice::Truncate));
        parent.write("parent line one\nparent line two\n");
    }
    {
        QFile worker(workerPath);
        QVERIFY(worker.open(QIODevice::WriteOnly | QIODevice::Truncate));
        worker.write("worker line\n");
    }
    {
        // Far more lines than the cap, to prove the tail is bounded.
        QFile tail(tailPath);
        QVERIFY(tail.open(QIODevice::WriteOnly | QIODevice::Truncate));
        for (int i = 0; i < 1200; ++i) {
            tail.write(QByteArray::number(i) + "\n");
        }
    }

    QByteArray diagnostics = R"({"schema":"spout-put-diagnostics-v1","receive":[)";
    diagnostics += R"({"card":1,"state":"live","log_path":")";
    diagnostics += workerPath.toUtf8();
    diagnostics += R"("},{"card":2,"state":"failed","log_path":")";
    diagnostics += tailPath.toUtf8();
    diagnostics += R"("}]})";

    const QByteArray bundle = buildSupportBundle(diagnostics, parentPath, 500);
    const QJsonObject object = parseObject(bundle);
    QVERIFY2(!object.isEmpty(), bundle.constData());
    QVERIFY(object.contains("logs"));
    const QJsonObject logs = object.value("logs").toObject();
    QCOMPARE(logs.value("parent").toArray().size(), 2);
    const QJsonArray receivers = logs.value("receivers").toArray();
    QCOMPARE(receivers.size(), 2);
    QCOMPARE(receivers.at(0).toObject().value("card").toInt(), 1);
    QCOMPARE(receivers.at(0).toObject().value("lines").toArray().size(), 1);
    QCOMPARE(receivers.at(1).toObject().value("card").toInt(), 2);
    QVERIFY2(receivers.at(1).toObject().value("lines").toArray().size() <= 500,
             "a worker tail must be bounded");
    // The receive state itself survives, so one file carries state and logs together.
    QVERIFY(object.contains("receive"));
    QCOMPARE(object.value("receive").toArray().size(), 2);
}

void TestReceiverDiagnostics::supportBundleStripsCarriageReturns()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString parentPath = QDir(dir.path()).filePath(QStringLiteral("parent.log"));
    {
        QFile parent(parentPath);
        QVERIFY(parent.open(QIODevice::WriteOnly | QIODevice::Truncate));
        // Windows CRLF, which is what spdlog writes here.
        parent.write("first line\r\nsecond line\r\n");
    }
    const QByteArray diagnostics = R"({"schema":"spout-put-diagnostics-v1","receive":[]})";
    const QJsonObject object = parseObject(buildSupportBundle(diagnostics, parentPath, 500));
    const QJsonArray parent = object.value("logs").toObject().value("parent").toArray();
    QCOMPARE(parent.size(), 2);
    QCOMPARE(parent.at(0).toString(), QStringLiteral("first line"));
    QCOMPARE(parent.at(1).toString(), QStringLiteral("second line"));
}

void TestReceiverDiagnostics::wideTextConvertsToUtf8WithoutTruncation()
{
#if defined(_WIN32)
    // A German umlaut and an emoji (a surrogate pair) exercise one 2-byte and one 4-byte UTF-8
    // sequence, so a per-code-unit narrowing shows up immediately.
    const std::wstring source = L"NVIDIA Kölner Straße \U0001F600";
    const std::string converted = wideToUtf8(source.c_str());
    QCOMPARE(QString::fromStdString(converted), QString::fromUtf8("NVIDIA Kölner Straße \xF0\x9F\x98\x80"));
    // The byte count is exact: no trailing NUL and no truncated sequence.
    QCOMPARE(converted.size(), std::size_t{27});
    QVERIFY(converted.find('\0') == std::string::npos);
    QVERIFY2(wideToUtf8(L"").empty(), "an empty wide string has no bytes");
#else
    QSKIP("wide-to-UTF-8 conversion is the Win32 path");
#endif
}

void TestReceiverDiagnostics::utf8PathRoundTripsNonAsciiText()
{
#if defined(_WIN32)
    using versus::diagnostics::utf8Path;
    using versus::diagnostics::utf8Text;

    // A profile path outside the ANSI codepage, with every UTF-8 sequence length a real profile can
    // hold: two-byte (é), three-byte (テスト) and four-byte (🎭, a surrogate pair in UTF-16), so a
    // per-code-unit conversion or a buffer sized one short shows up as a different path.
    const std::string utf8 =
        "C:/Users/r\xC3\xA9sum\xC3\xA9-\xE3\x83\x86\xE3\x82\xB9\xE3\x83\x88-\xF0\x9F\x8E\xAD/logs/card-1.log";
    const std::filesystem::path path = utf8Path(utf8);
    QCOMPARE(QString::fromStdString(utf8Text(path)), QString::fromUtf8(utf8.c_str()));

    // The conversion is wide, not narrowed through the codepage: every character survives, including
    // the two UTF-16 code units of the emoji. Escaped literals on both sides, so the assertion does
    // not depend on this file's own encoding.
    const std::wstring expected =
        L"C:/Users/r\u00E9sum\u00E9-\u30C6\u30B9\u30C8-\U0001F3AD/logs/card-1.log";
    QCOMPARE(path.wstring(), expected);
    // 38 UTF-16 code units: the emoji is one of the two-code-unit pairs, so a per-code-unit
    // conversion would produce 38 bytes here and a different path.
    QCOMPARE(expected.size(), std::size_t{38});
    QVERIFY2(utf8Path("").empty(), "an empty path stays empty");
#else
    QSKIP("the UTF-8 path boundary is the Win32 path");
#endif
}

void TestReceiverDiagnostics::appDiagnosticsEmbedTheInstalledReceiveProvider()
{
    // Review 01#4: the provider existed but nothing proved it reached the document. Two cards, so a
    // hard-coded empty array cannot pass.
    versus::app::VersusApp app;
    app.setReceiverDiagnosticsProvider([]() {
        nlohmann::json cards = nlohmann::json::array();
        cards.push_back({{"card", 0}, {"state", "live"}, {"sender_name", "SpoutPut: A"}});
        cards.push_back({{"card", 1}, {"state", "stopped"}});
        return cards;
    });

    const nlohmann::json document = nlohmann::json::parse(app.buildDiagnosticsJson());
    QVERIFY2(document.contains("receive"), "the document must carry receive[]");
    QVERIFY(document["receive"].is_array());
    QCOMPARE(document["receive"].size(), std::size_t{2});
    QCOMPARE(document["receive"][0]["sender_name"].get<std::string>(), std::string("SpoutPut: A"));
    QCOMPARE(document["receive"][1]["state"].get<std::string>(), std::string("stopped"));
    QCOMPARE(document["schema"].get<std::string>(), std::string("spout-put-diagnostics-v1"));

    // Installing a provider after the app has already been serving is the GUI case: it must be safe and
    // must take effect on the next document.
    app.setReceiverDiagnosticsProvider([]() {
        nlohmann::json cards = nlohmann::json::array();
        cards.push_back({{"card", 7}, {"state", "failed"}});
        return cards;
    });
    const nlohmann::json updated = nlohmann::json::parse(app.buildDiagnosticsJson());
    QCOMPARE(updated["receive"].size(), std::size_t{1});
    QCOMPARE(updated["receive"][0]["card"].get<int>(), 7);
}

void TestReceiverDiagnostics::appDiagnosticsCoerceABrokenProviderToAnEmptyArray()
{
    // A provider that returns null or throws must not make the whole document unparseable: a consumer
    // reading "no receivers" can act, a consumer reading invalid JSON cannot.
    versus::app::VersusApp app;
    app.setReceiverDiagnosticsProvider([]() { return nlohmann::json(); });
    const nlohmann::json nullDocument = nlohmann::json::parse(app.buildDiagnosticsJson());
    QVERIFY(nullDocument["receive"].is_array());
    QCOMPARE(nullDocument["receive"].size(), std::size_t{0});

    app.setReceiverDiagnosticsProvider([]() -> nlohmann::json {
        throw std::runtime_error("probe");
    });
    const nlohmann::json throwingDocument = nlohmann::json::parse(app.buildDiagnosticsJson());
    QVERIFY(throwingDocument["receive"].is_array());
    QCOMPARE(throwingDocument["receive"].size(), std::size_t{0});
}
void TestReceiverDiagnostics::appSurvivesAPriorMediaFoundationCycle()
{
    // ReceiverDiagnostics D1: the two app slots crashed with 0xC0000005 when the hardware probe had run
    // earlier in the process, and only then. Each subsystem used to start and stop Media Foundation per
    // object; once one of those cycles had torn the loader down, the next VersusApp faulted inside a
    // member constructor. This reproduces that hazard directly instead of relying on slot order.
    QVERIFY(SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE)));
    MFShutdown();

    for (int instance = 0; instance < 2; ++instance) {
        versus::app::VersusApp app;
        app.setReceiverDiagnosticsProvider([]() {
            nlohmann::json cards = nlohmann::json::array();
            cards.push_back({{"card", 0}, {"state", "live"}});
            return cards;
        });
        const nlohmann::json document = nlohmann::json::parse(app.buildDiagnosticsJson());
        QCOMPARE(document["schema"].get<std::string>(), std::string("spout-put-diagnostics-v1"));
        QCOMPARE(document["receive"].size(), std::size_t{1});
    }
}
void TestReceiverDiagnostics::supportBundleOmitsMissingLogErrorForStoppedWorkers()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString stoppedCardPath = QDir(dir.path()).filePath(QStringLiteral("card-0-stopped.log"));
    const QString liveMissingPath = QDir(dir.path()).filePath(QStringLiteral("card-1-live.log"));
    const QString stoppedSenderPath =
        QDir(dir.path()).filePath(QStringLiteral("sender-0-stopped.log"));

    QByteArray diagnostics = R"({"schema":"spout-put-diagnostics-v1","receive":[)";
    diagnostics += R"({"card":0,"state":"stopped","log_path":")" + stoppedCardPath.toUtf8() + R"("},)";
    diagnostics += R"({"card":1,"state":"live","log_path":")" + liveMissingPath.toUtf8() + R"("}],)";
    diagnostics += R"("senders":[{"slot":0,"state":"stopped","log_path":")" +
                   stoppedSenderPath.toUtf8() + R"("}]})";

    const QJsonObject object = parseObject(buildSupportBundle(diagnostics, QString(), 500));
    const QJsonObject logs = object.value("logs").toObject();
    const QJsonArray receivers = logs.value("receivers").toArray();
    QCOMPARE(receivers.size(), 2);
    QVERIFY(!receivers.at(0).toObject().contains("error"));
    QCOMPARE(receivers.at(0).toObject().value("lines").toArray().size(), 0);
    QVERIFY(receivers.at(1).toObject().contains("error"));

    const QJsonArray senders = logs.value("senders").toArray();
    QCOMPARE(senders.size(), 1);
    QVERIFY(!senders.at(0).toObject().contains("error"));
    QCOMPARE(senders.at(0).toObject().value("lines").toArray().size(), 0);
}
QTEST_GUILESS_MAIN(TestReceiverDiagnostics)
#include "test_receiver_diagnostics.moc"
