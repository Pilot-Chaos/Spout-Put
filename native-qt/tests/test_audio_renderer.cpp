#include <QtTest/QtTest>

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "versus/receiver/audio_renderer.h"
#include "versus/receiver/receiver_audio_window.h"

using namespace versus::receiver;

namespace {

// A full-scale block; every frame carries the same value on both channels, which makes the gain
// assertions readable without a tone generator.
std::vector<float> constantBlock(std::size_t frames, float value)
{
    std::vector<float> samples(frames * 2, value);
    return samples;
}

std::vector<float> rampBlock(std::size_t frames)
{
    std::vector<float> samples(frames * 2);
    for (std::size_t frame = 0; frame < frames; ++frame) {
        samples[frame * 2] = static_cast<float>(frame);
        samples[frame * 2 + 1] = static_cast<float>(frame);
    }
    return samples;
}

float maxAbs(const std::vector<float> &samples)
{
    float peak = 0.0f;
    for (const float sample : samples) {
        peak = std::max(peak, std::abs(sample));
    }
    return peak;
}

#ifdef _WIN32
std::wstring widen(const std::string &text)
{
    if (text.empty()) {
        return {};
    }
    const int required =
        MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (required <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(required), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), required);
    wide.pop_back();
    return wide;
}

// The exact filter OBS applies before a window can appear in the Application Audio Capture list
// (libobs util/windows/window-helpers.c check_window_valid).
bool streamlabsWouldList(HWND window)
{
    if (window == nullptr || !IsWindowVisible(window)) {
        return false;
    }
    const LONG_PTR styles = GetWindowLongPtrW(window, GWL_STYLE);
    const LONG_PTR exStyles = GetWindowLongPtrW(window, GWL_EXSTYLE);
    if ((exStyles & WS_EX_TOOLWINDOW) != 0) {
        return false;
    }
    if ((styles & WS_CHILD) != 0) {
        return false;
    }
    RECT rect{};
    if (!GetClientRect(window, &rect)) {
        return false;
    }
    return rect.right > 0 && rect.bottom > 0;
}

struct EnumSearch {
    std::wstring className;
    HWND found = nullptr;
};

BOOL CALLBACK enumProc(HWND window, LPARAM parameter)
{
    auto *search = reinterpret_cast<EnumSearch *>(parameter);
    wchar_t className[256] = {0};
    if (GetClassNameW(window, className, 256) > 0 &&
        search->className == className && streamlabsWouldList(window)) {
        search->found = window;
        return FALSE;
    }
    return TRUE;
}
#endif

}  // namespace

class TestAudioRenderer : public QObject {
    Q_OBJECT

  private slots:
    void sinkMutedWritesZeros();
    void sinkVolumeScalesSamples();
    void sinkFadeReachesZeroMonotonically();
    void sinkUnderrunFillsZerosAndCountsOncePerFill();
    void sinkPrebufferDelaysPlayoutUntilTheCushionIsFilled();
    void sinkOverflowDropsOldestAndKeepsNewest();
    void sinkRmsFollowsGainAndMute();
    void sinkRestartRestoresAudioAfterFade();
    void prepareForReopenRestoresTheRenderer();
    void reconnectKeepsTheEndpointClockFrequency();
    void clockOffsetsFromPositionAndLatency();
    void clockUsesTheReportedFrequency();
    void clockBudgetBoundary();
    void clockRateCorrectionDeadbandAndClamp();
    void startupSilenceDoesNotBiasTheClockOrigin();
    void mediaPositionJumpRelatchesTheClockOrigin();
    void renderDevicesAreWellFormed();
    void windowHasTheFlagsStreamlabsRequires();
};

void TestAudioRenderer::sinkMutedWritesZeros()
{
    AudioSink sink;
    const auto block = constantBlock(480, 0.5f);
    sink.push(block.data(), 480);
    sink.setMuted(true);

    std::vector<float> out(480 * 2, 1.0f);
    sink.fill(out.data(), 480);

    QCOMPARE(maxAbs(out), 0.0f);
    QCOMPARE(sink.framesRendered(), std::uint64_t{480});
}

void TestAudioRenderer::sinkVolumeScalesSamples()
{
    AudioSink sink;
    const auto block = constantBlock(480, 1.0f);
    sink.push(block.data(), 480);
    sink.setVolumePercent(50.0f);

    std::vector<float> out(480 * 2, 0.0f);
    sink.fill(out.data(), 480);

    for (const float sample : out) {
        QVERIFY2(std::abs(sample - 0.5f) <= 0.0001f,
                 qPrintable(QString("expected 0.5, got %1").arg(sample, 0, 'f', 6)));
    }

    // Full scale and an over-range request both clamp into [0, 1].
    AudioSink loud;
    loud.setVolumePercent(150.0f);
    const auto loudBlock = constantBlock(480, 0.5f);
    loud.push(loudBlock.data(), 480);
    std::vector<float> loudOut(480 * 2, 0.0f);
    loud.fill(loudOut.data(), 480);
    QCOMPARE(maxAbs(loudOut), 0.5f);
}

void TestAudioRenderer::sinkFadeReachesZeroMonotonically()
{
    AudioSink sink;
    const std::size_t fadeFrames = 960;  // 20 ms at 48 kHz
    sink.beginFadeOut(20);
    QCOMPARE(sink.fadeFrames(), fadeFrames);

    const auto block = constantBlock(fadeFrames + 480, 1.0f);
    sink.push(block.data(), fadeFrames + 480);

    std::vector<float> first(fadeFrames / 2 * 2, 0.0f);
    sink.fill(first.data(), fadeFrames / 2);
    const float afterFirst = sink.currentGain();
    QVERIFY2(afterFirst > 0.4f && afterFirst < 0.6f,
             qPrintable(QString("half-way gain %1").arg(afterFirst, 0, 'f', 4)));

    std::vector<float> second(fadeFrames / 2 * 2, 0.0f);
    sink.fill(second.data(), fadeFrames / 2);
    QCOMPARE(sink.currentGain(), 0.0f);

    // The ramp is monotone and ends on exact zeros.
    float previous = 1.0f;
    for (std::size_t index = 0; index < first.size(); index += 2) {
        QVERIFY(first[index] <= previous + 0.0001f);
        previous = first[index];
    }
    const auto tail = constantBlock(240, 1.0f);
    sink.push(tail.data(), 240);
    std::vector<float> silenced(240 * 2, 1.0f);
    sink.fill(silenced.data(), 240);
    QCOMPARE(maxAbs(silenced), 0.0f);
}

void TestAudioRenderer::sinkUnderrunFillsZerosAndCountsOncePerFill()
{
    AudioSink sink;
    std::vector<float> out(240 * 2, 1.0f);
    sink.fill(out.data(), 240);

    QCOMPARE(maxAbs(out), 0.0f);
    QCOMPARE(sink.underruns(), std::uint64_t{1});
    QCOMPARE(sink.framesRendered(), std::uint64_t{240});

    const auto block = constantBlock(240, 0.25f);
    sink.push(block.data(), 240);
    sink.fill(out.data(), 240);
    QCOMPARE(sink.underruns(), std::uint64_t{1});
    QCOMPARE(maxAbs(out), 0.25f);
}

void TestAudioRenderer::sinkPrebufferDelaysPlayoutUntilTheCushionIsFilled()
{
    AudioSink sink(48000, 2, 48000);
    sink.setPrebufferFrames(960);  // 20 ms at 48 kHz
    const auto block = constantBlock(480, 0.5f);
    std::vector<float> out(480 * 2, 1.0f);

    // Half the cushion queued: the sink is deliberately silent and must not report a stall.
    sink.push(block.data(), 480);
    sink.fill(out.data(), 480);
    QCOMPARE(maxAbs(out), 0.0f);
    QCOMPARE(sink.underruns(), std::uint64_t{0});
    QCOMPARE(sink.framesRendered(), std::uint64_t{480});

    // Cushion reached: real samples play, and two periods drain it.
    sink.push(block.data(), 480);
    sink.fill(out.data(), 480);
    QCOMPARE(maxAbs(out), 0.5f);
    sink.fill(out.data(), 480);
    QCOMPARE(maxAbs(out), 0.5f);
    QCOMPARE(sink.underruns(), std::uint64_t{0});

    // Genuine starvation: one underrun, then the silent refill until the cushion is back.
    sink.fill(out.data(), 480);
    QCOMPARE(maxAbs(out), 0.0f);
    QCOMPARE(sink.underruns(), std::uint64_t{1});
    sink.push(block.data(), 480);
    sink.fill(out.data(), 480);
    QCOMPARE(maxAbs(out), 0.0f);
    QCOMPARE(sink.underruns(), std::uint64_t{1});
    sink.push(block.data(), 480);
    sink.fill(out.data(), 480);
    QCOMPARE(maxAbs(out), 0.5f);
    QCOMPARE(sink.underruns(), std::uint64_t{1});
}

void TestAudioRenderer::sinkOverflowDropsOldestAndKeepsNewest()
{
    AudioSink sink(48000, 2, 96);
    const auto input = rampBlock(128);
    sink.push(input.data(), 128);

    QCOMPARE(sink.queuedFrames(), std::size_t{96});
    QCOMPARE(sink.droppedFrames(), std::uint64_t{32});

    std::vector<float> out(96 * 2, 0.0f);
    sink.fill(out.data(), 96);

    // The retained window starts at input frame 32, so its first sample is 32.0f.
    QCOMPARE(out[0], 32.0f);
    QCOMPARE(out[out.size() - 1], 127.0f);
}

void TestAudioRenderer::sinkRmsFollowsGainAndMute()
{
    AudioSink sink;
    const auto block = constantBlock(480, 0.5f);
    std::vector<float> out(480 * 2, 0.0f);

    for (int pass = 0; pass < 24; ++pass) {
        sink.push(block.data(), 480);
        sink.fill(out.data(), 480);
    }
    QVERIFY2(std::abs(sink.levelRms() - 0.5) < 0.01,
             qPrintable(QString("rms %1").arg(sink.levelRms(), 0, 'f', 5)));

    sink.setMuted(true);
    for (int pass = 0; pass < 24; ++pass) {
        sink.push(block.data(), 480);
        sink.fill(out.data(), 480);
    }
    QVERIFY2(sink.levelRms() < 0.01,
             qPrintable(QString("muted rms %1").arg(sink.levelRms(), 0, 'f', 5)));
}

void TestAudioRenderer::sinkRestartRestoresAudioAfterFade()
{
    AudioSink sink;
    const auto block = constantBlock(480, 0.5f);
    sink.push(block.data(), 480);
    sink.beginFadeOut(20);
    QCOMPARE(sink.fadeFrames(), std::size_t{960});

    // Drain past the ramp, which is where close() leaves the sink: exact zeros and a one-way fade.
    std::vector<float> drained(480 * 2, 1.0f);
    for (int pass = 0; pass < 3; ++pass) {
        sink.fill(drained.data(), 480);
    }
    QCOMPARE(sink.currentGain(), 0.0f);
    QCOMPARE(maxAbs(drained), 0.0f);

    sink.push(block.data(), 480);  // queued against the old endpoint: must not survive
    sink.restart();
    QCOMPARE(sink.currentGain(), 1.0f);
    QCOMPARE(sink.queuedFrames(), std::size_t{0});
    QCOMPARE(sink.underruns(), std::uint64_t{0});

    sink.push(block.data(), 480);
    std::vector<float> out(480 * 2, 0.0f);
    sink.fill(out.data(), 480);
    QCOMPARE(maxAbs(out), 0.5f);
}

void TestAudioRenderer::prepareForReopenRestoresTheRenderer()
{
    AudioRenderer renderer;
    QCOMPARE(renderer.clockFrequency(), std::uint32_t{48000});

    // What a device change does today: ReceiverWorker::setAudio() closes (fade to zero, 220 ms) and
    // opens again. Without the reopen reset the sink stays at zero gain forever.
    AudioSink &sink = renderer.sinkForTesting();
    sink.beginFadeOut(220);
    QCOMPARE(sink.fadeFrames(), std::size_t{10560});  // 220 ms at 48 kHz
    std::vector<float> drained(480 * 2, 1.0f);
    for (int pass = 0; pass < 30; ++pass) {
        sink.fill(drained.data(), 480);
    }
    QCOMPARE(sink.currentGain(), 0.0f);

    // open() and reconnect() both call this before handing the endpoint to the render loop.
    renderer.prepareForReopen();
    QCOMPARE(sink.currentGain(), 1.0f);
    QCOMPARE(renderer.offsetMs(), 0);
    QVERIFY2(!renderer.hasOffset(),
             "a reset renderer has no measured clock offset; offsetMs() 0 is not a measurement");
    QCOMPARE(renderer.clockFrequency(), std::uint32_t{48000});

    const auto block = constantBlock(480, 0.5f);
    sink.push(block.data(), 480);
    std::vector<float> out(480 * 2, 0.0f);
    sink.fill(out.data(), 480);
    QCOMPARE(maxAbs(out), 0.5f);
}

void TestAudioRenderer::reconnectKeepsTheEndpointClockFrequency()
{
    // 03#8: reconnect() releases the device, resets the sink/clock (prepareForReopen) and only then
    // opens the replacement endpoint, so the frequency that endpoint's IAudioClock reports survives.
    // The old order reset after the open and clobbered a byte-rate (384000) back to 48000. This calls
    // the real reconnect sequence; only the endpoint open is substituted.
    AudioRenderer renderer;
    QCOMPARE(renderer.clockFrequency(), std::uint32_t{RenderClock::kSampleRate});
    QCOMPARE(renderer.reconnects(), std::uint64_t{0});

    QVERIFY2(renderer.reconnectForTesting(384000), "the replacement endpoint must open");
    QCOMPARE(renderer.reconnects(), std::uint64_t{1});
    QCOMPARE(renderer.clockFrequency(), std::uint32_t{384000});

    // A second reconnect queries its own endpoint: the new rate wins, not the previous one and not
    // the 48 kHz default the reset wrote before the query.
    QVERIFY(renderer.reconnectForTesting(44100));
    QCOMPARE(renderer.reconnects(), std::uint64_t{2});
    QCOMPARE(renderer.clockFrequency(), std::uint32_t{44100});

    // An endpoint that never opened is not a reconnect: no bookkeeping runs, so nothing is counted
    // and the previous endpoint's frequency is left alone.
    QVERIFY(!renderer.reconnectForTesting(0));
    QCOMPARE(renderer.reconnects(), std::uint64_t{2});
    QCOMPARE(renderer.clockFrequency(), std::uint32_t{44100});
}

void TestAudioRenderer::clockOffsetsFromPositionAndLatency()
{
    RenderClock clock;
    QVERIFY2(!clock.hasMeasurement(), "a fresh clock has never compared an endpoint position");
    clock.onWrite(48000, 48000, 0, 0, 1.1);
    QVERIFY(clock.hasMeasurement());
    QCOMPARE(clock.offsetMs(), 100);
    QVERIFY(!clock.withinBudget());

    // 30 ms of stream latency pushes the same media position the other way.
    RenderClock latency;
    latency.onWrite(48000, 48000, 0, 300000, 1.0);  // 300000 * 100 ns = 30 ms
    QVERIFY(latency.hasMeasurement());
    QCOMPARE(latency.offsetMs(), -30);
    QVERIFY(latency.withinBudget());
}

void TestAudioRenderer::clockUsesTheReportedFrequency()
{
    // IAudioClock::GetPosition is in the clock's own units. A shared-mode render client on this class
    // of driver reports the byte rate (384000 for 48 kHz stereo float), and dividing that by 48000
    // made the render position 8x too long.
    RenderClock byteRate;
    byteRate.onWrite(384000, 384000, 0, 0, 1.0);
    QCOMPARE(byteRate.offsetMs(), 0);

    RenderClock sampleRate;
    sampleRate.onWrite(48000, 48000, 0, 0, 1.0);
    QCOMPARE(sampleRate.offsetMs(), 0);

    // A zero frequency is not a legal clock; fall back to the stream rate instead of dividing by 0.
    RenderClock missing;
    missing.onWrite(48000, 0, 0, 0, 1.0);
    QCOMPARE(missing.offsetMs(), 0);
}

void TestAudioRenderer::clockBudgetBoundary()
{
    RenderClock clock;
    clock.onWrite(48000, 48000, 0, 0, 1.04);
    QCOMPARE(clock.offsetMs(), 40);
    QVERIFY(clock.withinBudget());

    clock.onWrite(48000, 48000, 0, 0, 1.041);
    QCOMPARE(clock.offsetMs(), 41);
    QVERIFY(!clock.withinBudget());
}

void TestAudioRenderer::clockRateCorrectionDeadbandAndClamp()
{
    RenderClock clock;
    clock.onWrite(48000, 48000, 0, 0, 1.0);
    QCOMPARE(clock.rateCorrection(), 1.0);

    clock.onWrite(48000, 48000, 0, 0, 1.010);  // inside the 15 ms deadband
    QCOMPARE(clock.rateCorrection(), 1.0);

    clock.onWrite(48000, 48000, 0, 0, 1.015);  // still inside: the deadband is inclusive
    QCOMPARE(clock.rateCorrection(), 1.0);

    // The sign must correct the error, not feed it: a positive offset means the render position is
    // behind the media, so the engine runs faster. The old code slowed down here.
    clock.onWrite(48000, 48000, 0, 0, 1.016);  // 16 ms: one millisecond outside starts the trim
    QVERIFY(clock.rateCorrection() > 1.0);
    QVERIFY(clock.rateCorrection() <= 1.005);

    clock.onWrite(48000, 48000, 0, 0, 1.100);  // renderer behind media -> speed up
    QVERIFY(clock.rateCorrection() > 1.0);
    QVERIFY(clock.rateCorrection() <= 1.005);

    clock.onWrite(48000, 48000, 0, 0, 0.900);  // renderer ahead of media -> slow down
    QVERIFY(clock.rateCorrection() < 1.0);
    QVERIFY(clock.rateCorrection() >= 0.995);

    // A 5 s offset must still clamp at the documented 0.5 %.
    clock.onWrite(48000, 48000, 0, 0, 6.0);
    QVERIFY2(std::abs(clock.rateCorrection() - 1.005) < 1e-9,
             qPrintable(QString("clamp %1").arg(clock.rateCorrection(), 0, 'f', 6)));
}

void TestAudioRenderer::startupSilenceDoesNotBiasTheClockOrigin()
{
    // WASAPI's clock starts advancing at Start, but media time 0.0 only arrives with the first RTP
    // audio packet, 0.5-5+ s later. Startup silence must not be measured, and when the first delayed
    // media position arrives the clock origin must be latched so that the elapsed silence is not read
    // as a multi-second offset that pins the rate trim at its 0.5 % clamp.
    AudioRenderer renderer;
    AudioSink &sink = renderer.sinkForTesting();
    std::vector<float> silence(480 * 2, 0.0f);
    for (int block = 0; block < 200; ++block) {  // 2.0 s of startup silence at 48 kHz
        sink.fill(silence.data(), 480);
    }
    QCOMPARE(sink.framesRendered(), std::uint64_t{96000});

    // pump() runs while the endpoint clock advances, before any media position was submitted.
    renderer.updateClockForTesting(sink.framesRendered(), 96000);
    QVERIFY2(!renderer.hasOffset(),
             "startup silence before any media position must not report a clock offset");

    // The first audio packet lands 2 s after Start with media time 0.0 -> 0.01 s for its block.
    const auto audio = constantBlock(480, 0.25f);
    sink.push(audio.data(), 480);
    renderer.setMediaPositionSeconds(0.01);
    std::vector<float> out(480 * 2, 0.0f);
    sink.fill(out.data(), 480);
    QCOMPARE(sink.framesRendered(), std::uint64_t{96480});

    renderer.updateClockForTesting(sink.framesRendered(), 96480);
    QVERIFY2(renderer.hasOffset(), "a media position plus a played position must be measured");
    QVERIFY2(std::abs(renderer.offsetMs()) <= 1,
             qPrintable(QString("offset %1 ms after startup silence").arg(renderer.offsetMs())));
    QCOMPARE(renderer.rateCorrectionForTesting(), 1.0);
}

void TestAudioRenderer::mediaPositionJumpRelatchesTheClockOrigin()
{
    // A track replacement rebases media time without stopping the endpoint clock. That jump is not
    // drift: latch a new origin so the trim stays inside the deadband instead of saturating.
    AudioRenderer renderer;
    AudioSink &sink = renderer.sinkForTesting();
    const auto audio = constantBlock(480, 0.25f);
    std::vector<float> out(480 * 2, 0.0f);

    sink.push(audio.data(), 480);
    renderer.setMediaPositionSeconds(0.01);
    sink.fill(out.data(), 480);
    renderer.updateClockForTesting(sink.framesRendered(), 480);
    QCOMPARE(renderer.offsetMs(), 0);

    sink.push(audio.data(), 480);
    renderer.setMediaPositionSeconds(300.0);  // the replacement track starts at 300 s
    sink.fill(out.data(), 480);
    renderer.updateClockForTesting(sink.framesRendered(), 960);
    QVERIFY2(renderer.hasOffset(), "the new track's media position must be measured");
    QVERIFY2(std::abs(renderer.offsetMs()) <= 1,
             qPrintable(QString("offset %1 ms after a media jump").arg(renderer.offsetMs())));
    QCOMPARE(renderer.rateCorrectionForTesting(), 1.0);
}

void TestAudioRenderer::renderDevicesAreWellFormed()
{
    const auto devices = enumerateRenderDevices();
    if (devices.empty()) {
        QSKIP("no active render endpoint on this machine");
    }

    int defaults = 0;
    for (const auto &device : devices) {
        QVERIFY(!device.id.empty());
        QVERIFY(!device.name.empty());
        if (device.isDefault) {
            ++defaults;
        }
    }
    QVERIFY(defaults <= 1);
    QVERIFY(!defaultRenderDeviceId().empty());
}

void TestAudioRenderer::windowHasTheFlagsStreamlabsRequires()
{
#ifdef _WIN32
    ReceiverAudioWindow window(3, std::string("Spout Put Receiver \xE2\x80\x94 test sender"));
    QVERIFY2(window.start(), "window creation failed");
    HWND hwnd = static_cast<HWND>(window.hwnd());
    QVERIFY(hwnd != nullptr);
    QVERIFY(IsWindow(hwnd));
    QVERIFY(IsWindowVisible(hwnd));

    const LONG_PTR exStyles = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    QCOMPARE(exStyles & WS_EX_TOOLWINDOW, 0);
    const LONG_PTR styles = GetWindowLongPtrW(hwnd, GWL_STYLE);
    QCOMPARE(styles & WS_CHILD, 0);
    // Owned by a hidden window: the shell gives taskbar buttons only to unowned top-level
    // windows, while OBS ignores ownership when it lists capture targets.
    QVERIFY(GetWindow(hwnd, GW_OWNER) != nullptr);

    RECT rect{};
    QVERIFY(GetClientRect(hwnd, &rect));
    QCOMPARE(rect.right - rect.left, 1L);
    QCOMPARE(rect.bottom - rect.top, 1L);

    RECT onScreen{};
    QVERIFY(GetWindowRect(hwnd, &onScreen));
    QCOMPARE(onScreen.left, -32000L);
    QCOMPARE(onScreen.top, -32000L);

    const std::wstring className = widen(window.className());
    const std::wstring title = widen(window.title());
    QCOMPARE(window.className(), std::string("SpoutPutReceiverAudio_3"));
    QCOMPARE(FindWindowExW(nullptr, nullptr, className.c_str(), title.c_str()), hwnd);

    // The same window must survive the filter OBS runs over EnumWindows.
    EnumSearch search{className, nullptr};
    EnumWindows(enumProc, reinterpret_cast<LPARAM>(&search));
    QCOMPARE(search.found, hwnd);

    window.stop();
    QVERIFY(window.hwnd() == nullptr);
    QVERIFY(FindWindowExW(nullptr, nullptr, className.c_str(), title.c_str()) == nullptr);
#else
    QSKIP("Windows-only window");
#endif
}

QTEST_MAIN(TestAudioRenderer)
#include "test_audio_renderer.moc"
