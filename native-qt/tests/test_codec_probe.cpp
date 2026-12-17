#include <QtTest>

#include <QPushButton>
#include <QSignalSpy>
#include <QTableWidget>

#include "versus/diagnostics/codec_probe.h"
#include "versus/ui/settings_tab.h"
#include "versus/video/encoder_selection.h"

using namespace versus::diag;
using namespace versus::receiver;
using namespace versus::ui;

class TestCodecProbe : public QObject {
    Q_OBJECT

  private slots:
    void fingerprintIsStableAndInvalidatesOnHardwareOrDriverChange()
    {
        HardwareCapabilities a;
        a.gpuVendor = "NVIDIA";
        a.gpuDevice = "RTX 4080";
        a.gpuDriver = "560.94";
        a.osBuild = "26100";
        a.ffmpegPresent = true;

        HardwareCapabilities same = a;
        QCOMPARE(computeHardwareCodecFingerprint(a), computeHardwareCodecFingerprint(same));

        HardwareCapabilities driverChanged = a;
        driverChanged.gpuDriver = "561.09";
        QVERIFY(computeHardwareCodecFingerprint(a) !=
                computeHardwareCodecFingerprint(driverChanged));

        HardwareCapabilities ffmpegMissing = a;
        ffmpegMissing.ffmpegPresent = false;
        QVERIFY(computeHardwareCodecFingerprint(a) !=
                computeHardwareCodecFingerprint(ffmpegMissing));

        HardwareCapabilities osChanged = a;
        osChanged.osBuild = "26200";
        QVERIFY(computeHardwareCodecFingerprint(a) !=
                computeHardwareCodecFingerprint(osChanged));
    }

    void mockedProbeJsonRoundTripAndAllowedCodecs()
    {
        CodecProbeOps ops;
        ops.queryHardware = []() {
            HardwareCapabilities caps;
            caps.gpuVendor = "AMD";
            caps.gpuDevice = "Radeon RX 7800";
            caps.gpuDriver = "24.10.1";
            caps.osBuild = "26100";
            caps.ffmpegPresent = true;
            return caps;
        };
        ops.utcNowIso = []() { return std::string("2026-12-07T18:00:00Z"); };
        ops.probeCodec = [](const std::string &codec) {
            CodecProbeEntry e;
            e.codec = codec;
            e.hwEncode = (codec != "AV1");
            e.encodeBackend = e.hwEncode ? (codec + "_amf") : "None";
            e.hwDecode = (codec == "H264" || codec == "H265");
            e.decodeBackend = e.hwDecode ? "Media Foundation" : "None";
            if (!e.hwDecode) {
                e.decodeNote = "no hardware decoder";
            }
            return e;
        };

        const CodecCompatibilityReport report = runCodecCompatibilityProbeWith(ops);
        QCOMPARE(report.entries.size(), std::size_t{3});
        const std::vector<std::string> allowed = report.allowedDecodeCodecs();
        QCOMPARE(allowed, (std::vector<std::string>{"H264", "H265"}));

        const std::string json = encodeCodecCompatibilityReportJson(report);
        const auto decoded = decodeCodecCompatibilityReportJson(json);
        QVERIFY(decoded.has_value());
        QCOMPARE(*decoded, report);

        QVERIFY(!decodeCodecCompatibilityReportJson("not json").has_value());
        QVERIFY(!decodeCodecCompatibilityReportJson("[]").has_value());

        CodecCompatibilityReport errored = report;
        errored.error = "gpu init failed";
        QVERIFY(errored.allowedDecodeCodecs().empty());
    }

    void probeEncoderConfigFollowsTheExplicitVendorRoute()
    {
        // The probe reports each vendor through the sender's explicit-selection route. AMD's
        // explicit route is the FFmpeg AMF child (FFmpeg exposes AMF where no native AMD MFT is
        // registered); Intel's explicit route is the QSV child. NVENC H.264 and the AV1/HEVC
        // NVENC probes stay in the in-process route, with the child only as a fallback.
        for (const auto codec : {versus::video::VideoCodec::H264,
                                 versus::video::VideoCodec::H265,
                                 versus::video::VideoCodec::AV1}) {
            const auto amf =
                codecProbeEncoderConfig(codec, versus::video::HardwareEncoder::AMF);
            QVERIFY(amf.explicitEncoderSelection);
            QCOMPARE(amf.preferredHardware, versus::video::HardwareEncoder::AMF);
            QCOMPARE(amf.preferInProcessMf, true);
            QCOMPARE(amf.width, 640);
            QCOMPARE(amf.height, 360);
            QVERIFY(versus::video::detail::requiresExternalFfmpeg(amf));

            const auto qsv =
                codecProbeEncoderConfig(codec, versus::video::HardwareEncoder::QuickSync);
            QVERIFY(versus::video::detail::requiresExternalFfmpeg(qsv));
        }
        const auto nvencH264 = codecProbeEncoderConfig(versus::video::VideoCodec::H264,
                                                       versus::video::HardwareEncoder::NVENC);
        QVERIFY(!versus::video::detail::requiresExternalFfmpeg(nvencH264));
        const auto nvencAv1 = codecProbeEncoderConfig(versus::video::VideoCodec::AV1,
                                                      versus::video::HardwareEncoder::NVENC);
        QVERIFY(!versus::video::detail::requiresExternalFfmpeg(nvencAv1));

        for (const auto codec : {versus::video::VideoCodec::H264,
                                 versus::video::VideoCodec::H265,
                                 versus::video::VideoCodec::AV1}) {
            const auto autoCfg = codecProbeAutoEncoderConfig(codec);
            QVERIFY(!autoCfg.explicitEncoderSelection);
            QCOMPARE(autoCfg.preferInProcessMf, true);
            QCOMPARE(autoCfg.width, 640);
            QCOMPARE(autoCfg.height, 360);
            QVERIFY(!versus::video::detail::requiresExternalFfmpeg(autoCfg));
        }
    }

    void settingsTabRendersTableAndEmitsCheckSignal()
    {
        SettingsTab tab;
        auto *table = tab.findChild<QTableWidget *>(QStringLiteral("codecCompatTable"));
        auto *runBtn = tab.findChild<QPushButton *>(QStringLiteral("codecCompatRunButton"));
        QVERIFY(table != nullptr);
        QVERIFY(runBtn != nullptr);
        QCOMPARE(table->rowCount(), 3);
        QCOMPARE(table->columnCount(), 3);

        QSignalSpy spy(&tab, &SettingsTab::codecProbeRequested);
        QTest::mouseClick(runBtn, Qt::LeftButton);
        QCOMPARE(spy.count(), 1);

        CodecCompatibilityReport report;
        report.gpuDevice = "TestGPU";
        report.gpuDriver = "1.2.3";
        report.checkedAtUtc = "2026-12-07T18:05:00Z";
        report.entries = {
            {"H264", true, "h264_nvenc", "", true, "Media Foundation", ""},
            {"H265", true, "hevc_nvenc", "", true, "FFmpeg D3D11VA", ""},
            {"AV1", false, "None", "not supported", false, "None", "no MFT"},
        };
        tab.applyCodecCompatibilityReport(report);

        QVERIFY(table->item(0, 1)->text().contains(QStringLiteral("Yes")));
        QVERIFY(table->item(0, 1)->text().contains(QStringLiteral("h264_nvenc")));
        QVERIFY(table->item(1, 2)->text().contains(QStringLiteral("FFmpeg D3D11VA")));
        QVERIFY(table->item(2, 1)->text().startsWith(QStringLiteral("No")));
        QVERIFY(table->item(2, 2)->text().startsWith(QStringLiteral("No")));
    }
};

QTEST_MAIN(TestCodecProbe)
#include "test_codec_probe.moc"
