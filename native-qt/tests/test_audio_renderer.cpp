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
    void sinkOverflowDropsOldestAndKeepsNewest();
    void sinkRmsFollowsGainAndMute();
    void clockOffsetsFromPositionAndLatency();
    void clockBudgetBoundary();
    void clockRateCorrectionDeadbandAndClamp();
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

void TestAudioRenderer::clockOffsetsFromPositionAndLatency()
{
    RenderClock clock;
    clock.onWrite(48000, 0, 0, 1.1);
    QCOMPARE(clock.offsetMs(), 100);
    QVERIFY(!clock.withinBudget());

    // 30 ms of stream latency pushes the same media position the other way.
    RenderClock latency;
    latency.onWrite(48000, 0, 300000, 1.0);  // 300000 * 100 ns = 30 ms
    QCOMPARE(latency.offsetMs(), -30);
    QVERIFY(latency.withinBudget());
}

void TestAudioRenderer::clockBudgetBoundary()
{
    RenderClock clock;
    clock.onWrite(48000, 0, 0, 1.04);
    QCOMPARE(clock.offsetMs(), 40);
    QVERIFY(clock.withinBudget());

    clock.onWrite(48000, 0, 0, 1.041);
    QCOMPARE(clock.offsetMs(), 41);
    QVERIFY(!clock.withinBudget());
}

void TestAudioRenderer::clockRateCorrectionDeadbandAndClamp()
{
    RenderClock clock;
    clock.onWrite(48000, 0, 0, 1.0);
    QCOMPARE(clock.rateCorrection(), 1.0);

    clock.onWrite(48000, 0, 0, 1.010);  // inside the 15 ms deadband
    QCOMPARE(clock.rateCorrection(), 1.0);

    clock.onWrite(48000, 0, 0, 1.015);  // still inside: the deadband is inclusive
    QCOMPARE(clock.rateCorrection(), 1.0);

    clock.onWrite(48000, 0, 0, 1.016);  // 16 ms: one millisecond outside starts the trim
    QVERIFY(clock.rateCorrection() < 1.0);
    QVERIFY(clock.rateCorrection() >= 0.995);

    clock.onWrite(48000, 0, 0, 1.100);  // audio ahead -> slow the stream down
    QVERIFY(clock.rateCorrection() < 1.0);
    QVERIFY(clock.rateCorrection() >= 0.995);

    clock.onWrite(48000, 0, 0, 0.900);
    QVERIFY(clock.rateCorrection() > 1.0);
    QVERIFY(clock.rateCorrection() <= 1.005);

    // A 5 s offset must still clamp at the documented 0.5 %.
    clock.onWrite(48000, 0, 0, 6.0);
    QVERIFY2(std::abs(clock.rateCorrection() - 0.995) < 1e-9,
             qPrintable(QString("clamp %1").arg(clock.rateCorrection(), 0, 'f', 6)));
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
