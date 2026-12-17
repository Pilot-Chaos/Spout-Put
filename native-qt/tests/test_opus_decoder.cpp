#include <QtTest/QtTest>

#include <cmath>
#include <cstdint>
#include <vector>

#include "versus/audio/opus_encoder.h"
#include "versus/receiver/opus_decoder.h"

using versus::audio::AudioEncoderConfig;
using versus::audio::EncodedAudioPacket;
using versus::audio::OpusEncoder;
using versus::receiver::OpusDecoder;

namespace {

constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;
// The shipped encoder emits 5 ms or 10 ms packets only (opus_encoder.cpp:41), so a 20 ms feed comes
// back as two 480-frame packets and a concealed frame is one packet long.
constexpr int kFeedSamples = 960;
constexpr int kFrameSamples = 480;

std::vector<float> tone(std::size_t frames, float amplitude = 0.4f)
{
    std::vector<float> samples(frames * kChannels);
    for (std::size_t frame = 0; frame < frames; ++frame) {
        const float value =
            amplitude * std::sin(2.0f * 3.14159265f * 1000.0f * static_cast<float>(frame) /
                                 static_cast<float>(kSampleRate));
        samples[frame * kChannels] = value;
        samples[frame * kChannels + 1] = value;
    }
    return samples;
}

double rms(const std::vector<float> &samples)
{
    if (samples.empty()) {
        return 0.0;
    }
    double sum = 0.0;
    for (const float sample : samples) {
        sum += static_cast<double>(sample) * static_cast<double>(sample);
    }
    return std::sqrt(sum / static_cast<double>(samples.size()));
}

// Two encoded packets, produced by the shipped encoder so the test pins the pair rather than a
// hand-built byte string that could drift from what VDO.Ninja sends.
bool encodePackets(std::vector<std::vector<std::uint8_t>> &packets, std::string &error)
{
    OpusEncoder encoder;
    AudioEncoderConfig config;
    config.sampleRate = kSampleRate;
    config.channels = kChannels;
    if (!encoder.initialize(config)) {
        error = "OpusEncoder::initialize failed";
        return false;
    }

    std::vector<EncodedAudioPacket> encoded;
    encoder.setPacketCallback([&encoded](const EncodedAudioPacket &packet) {
        encoded.push_back(packet);
    });
    if (!encoder.encode(tone(kFeedSamples), kSampleRate, kChannels, 0)) {
        error = "OpusEncoder::encode failed";
        return false;
    }
    if (encoded.size() != 2) {
        error = "expected two encoded packets, got " + std::to_string(encoded.size());
        return false;
    }
    for (const auto &packet : encoded) {
        packets.push_back(packet.data);
    }
    return true;
}

}  // namespace

class TestOpusDecoder : public QObject {
    Q_OBJECT

  private slots:
    void decodesARealEncodedPacket();
    void concealsALostFrame();
    void rejectsUnsupportedConfiguration();
    void rejectsAnOversizedPacket();
    void exposesFrameGeometryBeforeAnyDecode();
    void reinitialisesAfterShutdown();
    void fecDecodesTheMissingFrameAtThePacketLength();
};

void TestOpusDecoder::decodesARealEncodedPacket()
{
    std::vector<std::vector<std::uint8_t>> packets;
    std::string encodeError;
    QVERIFY2(encodePackets(packets, encodeError), encodeError.c_str());

    OpusDecoder decoder;
    QVERIFY2(decoder.initialize(kSampleRate, kChannels), decoder.error().c_str());
    QVERIFY(decoder.isInitialized());

    for (std::size_t index = 0; index < packets.size(); ++index) {
        const int frames = decoder.decode(packets[index].data(), packets[index].size());
        QVERIFY2(frames == kFrameSamples,
                 qPrintable(QString("packet %1 decoded %2 frames, expected %3")
                                .arg(index)
                                .arg(frames)
                                .arg(kFrameSamples)));
    }
    QCOMPARE(decoder.frames(), kFrameSamples);
    QCOMPARE(decoder.sampleRate(), kSampleRate);
    QCOMPARE(decoder.channels(), kChannels);
    QCOMPARE(decoder.samples().size(),
             static_cast<std::size_t>(kFrameSamples) * static_cast<std::size_t>(kChannels));
    QVERIFY2(rms(decoder.samples()) > 0.01,
             qPrintable(QString("decoded rms %1").arg(rms(decoder.samples()), 0, 'f', 6)));
    QCOMPARE(decoder.packetsDecoded(), std::uint64_t{2});
    QVERIFY(decoder.error().empty());
}

void TestOpusDecoder::concealsALostFrame()
{
    std::vector<std::vector<std::uint8_t>> packets;
    std::string encodeError;
    QVERIFY2(encodePackets(packets, encodeError), encodeError.c_str());

    OpusDecoder decoder;
    QVERIFY2(decoder.initialize(kSampleRate, kChannels), decoder.error().c_str());
    QVERIFY(decoder.decode(packets.front().data(), packets.front().size()) == kFrameSamples);

    // A lost frame is concealed, not failed: libopus extrapolates from the last good packet.
    const int concealed = decoder.decode(nullptr, 0, false, true);
    QCOMPARE(concealed, kFrameSamples);
    QCOMPARE(decoder.frames(), kFrameSamples);
    QCOMPARE(decoder.samples().size(),
             static_cast<std::size_t>(kFrameSamples) * static_cast<std::size_t>(kChannels));
    QCOMPARE(decoder.lossesConcealed(), std::uint64_t{1});
    QVERIFY(decoder.error().empty());

    // The convenience entry point is the same path.
    QCOMPARE(decoder.concealLoss(), kFrameSamples);
    QCOMPARE(decoder.lossesConcealed(), std::uint64_t{2});
}

void TestOpusDecoder::rejectsUnsupportedConfiguration()
{
    OpusDecoder decoder;
    QVERIFY(!decoder.initialize(44100, kChannels));
    QVERIFY(!decoder.error().empty());
    QVERIFY(!decoder.isInitialized());

    QVERIFY(!decoder.initialize(kSampleRate, 3));
    QVERIFY(!decoder.error().empty());
    QVERIFY(!decoder.isInitialized());

    QVERIFY(!decoder.initialize(0, 0));
    QVERIFY(!decoder.isInitialized());

    // A rejected configuration must not poison the object.
    QVERIFY2(decoder.initialize(kSampleRate, 1), decoder.error().c_str());
    QCOMPARE(decoder.channels(), 1);
    QVERIFY(decoder.error().empty());
}

void TestOpusDecoder::rejectsAnOversizedPacket()
{
    OpusDecoder decoder;
    QVERIFY2(decoder.initialize(kSampleRate, kChannels), decoder.error().c_str());

    // Far beyond Opus's maximum packet (3 x 1275 bytes): libopus must refuse it, and the wrapper
    // must surface a named error rather than returning a bogus frame count.
    std::vector<std::uint8_t> tooLarge(8000, 0);
    QCOMPARE(decoder.decode(tooLarge.data(), tooLarge.size()), -1);
    QVERIFY(!decoder.error().empty());
    QCOMPARE(decoder.frames(), 0);
}

void TestOpusDecoder::exposesFrameGeometryBeforeAnyDecode()
{
    OpusDecoder decoder;
    QCOMPARE(decoder.sampleRate(), 0);
    QCOMPARE(decoder.channels(), 0);
    QVERIFY(decoder.samples().empty());
    QVERIFY(!decoder.isInitialized());

    QVERIFY2(decoder.initialize(kSampleRate, kChannels), decoder.error().c_str());
    QCOMPARE(decoder.sampleRate(), kSampleRate);
    QCOMPARE(decoder.channels(), kChannels);
    QVERIFY(decoder.samples().empty());
    QCOMPARE(decoder.frames(), 0);
}

void TestOpusDecoder::reinitialisesAfterShutdown()
{
    std::vector<std::vector<std::uint8_t>> packets;
    std::string encodeError;
    QVERIFY2(encodePackets(packets, encodeError), encodeError.c_str());

    OpusDecoder decoder;
    QVERIFY2(decoder.initialize(kSampleRate, kChannels), decoder.error().c_str());
    QVERIFY(decoder.decode(packets.front().data(), packets.front().size()) == kFrameSamples);
    decoder.shutdown();
    QVERIFY(!decoder.isInitialized());

    // A second stream on the same object starts from a clean decoder.
    QVERIFY2(decoder.initialize(kSampleRate, kChannels), decoder.error().c_str());
    QCOMPARE(decoder.decode(packets.front().data(), packets.front().size()), kFrameSamples);
}

void TestOpusDecoder::fecDecodesTheMissingFrameAtThePacketLength()
{
    std::vector<std::vector<std::uint8_t>> packets;
    std::string encodeError;
    QVERIFY2(encodePackets(packets, encodeError), encodeError.c_str());

    OpusDecoder decoder;
    QVERIFY2(decoder.initialize(kSampleRate, kChannels), decoder.error().c_str());
    QCOMPARE(decoder.decode(packets[0].data(), packets[0].size()), kFrameSamples);

    // `fec = true` reconstructs the frame the loss removed, and libopus fills the requested frame size
    // while doing it. Asking for the 120 ms maximum returned 5760 frames for a 10 ms packet, so the
    // FEC request must be the lost packet's own length: one 10 ms frame, not a 120 ms gap filler.
    const int recovered = decoder.decode(packets[1].data(), packets[1].size(), true);
    QCOMPARE(recovered, kFrameSamples);
    QCOMPARE(decoder.frames(), kFrameSamples);
    QCOMPARE(decoder.samples().size(),
             static_cast<std::size_t>(kFrameSamples) * static_cast<std::size_t>(kChannels));
    QVERIFY(decoder.error().empty());
}

QTEST_MAIN(TestOpusDecoder)
#include "test_opus_decoder.moc"
