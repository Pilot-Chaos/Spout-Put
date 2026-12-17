#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "versus/audio/window_audio_capture_core.h"

// Per-stream audio output for the receiver worker (receiver plan Task 9).
//
// Every worker process renders its card's decoded audio as a normal Win32 application through
// WASAPI shared mode, so Windows creates an audio session for that process and Streamlabs Desktop's
// Application Audio Capture source can select the worker's window and capture the process tree.
// Rendering is also why the window exists at all: the capture source lists windows, resolves the
// window's process id, and captures that process tree.
//
// The render path is deliberately narrow: 48 kHz float stereo always, with AUTOCONVERTPCM doing the
// endpoint-format conversion, because the decoder hands out 48 kHz Opus PCM and the endpoint may mix
// at 44.1 kHz. Volume and mute are sample writes in this process, never ISimpleAudioVolume: an OS or
// Volume-Mixer mute silences the Streamlabs capture too (see .research/0.3-receiver/audio-io.md).
namespace versus::receiver {

// Same shape the capture side already enumerates (id, name, mix rate, channels, default flag). The
// capture header is Qt-free, so the worker and this library can share it.
using AudioDevice = versus::audio::AudioDeviceInfo;

// Active render endpoints, default first then by name. Empty when COM or MMDevice fails; the caller
// treats that as "no selectable device" rather than a fatal error.
std::vector<AudioDevice> enumerateRenderDevices();

// Device id of the current default render endpoint, or empty when there is none.
std::string defaultRenderDeviceId();

// The whole sample stage, without WASAPI, so mute, gain, fade, underrun and the meter are testable
// on a machine with no audio device at all.
//
// Contract: fill() always writes exactly `frames` frames. Missing input becomes zeros and counts one
// underrun for that fill, never a repeated block (a repeated block is an audible stutter). Pushing
// more than the capacity drops the oldest frames and counts them.
class AudioSink {
  public:
    explicit AudioSink(std::uint32_t sampleRate = 48000, std::uint32_t channels = 2,
                       std::size_t capacityFrames = 24000);
    ~AudioSink();

    AudioSink(const AudioSink &) = delete;
    AudioSink &operator=(const AudioSink &) = delete;

    // Interleaved, `channels` floats per frame. Thread-safety is the caller's: AudioRenderer owns one
    // mutex around every entry point.
    void push(const float *samples, std::size_t frames);

    // Pulls up to `frames` frames, applies gain and the fade, writes zeros for the rest.
    void fill(float *destination, std::size_t frames);

    // 0-100, clamped. Applied to the next fill; the stop fade is the only ramp.
    void setVolumePercent(float percent);
    void setMuted(bool muted);

    // Playout cushion. fill() writes silence until this many frames are queued and returns to that
    // state after a real underrun. 0 disables it (immediate playback), which is what the no-device
    // tests and seams use; the WASAPI renderer sets three endpoint periods.
    void setPrebufferFrames(std::size_t frames);

    // Linear ramp to exact zeros over `milliseconds`, then silence.
    void beginFadeOut(int milliseconds = 20);

    // Undo a fade and drop everything queued, for a fresh endpoint. A fade is one-way by design (the
    // stop path relies on it), so a renderer that reopens must restart the sink or it stays silent
    // forever; volume and mute survive because they are settings, not stream state.
    void restart();

    [[nodiscard]] float currentGain() const;
    [[nodiscard]] std::size_t fadeFrames() const;
    [[nodiscard]] double levelRms() const;
    [[nodiscard]] std::uint64_t underruns() const;
    [[nodiscard]] std::uint64_t droppedFrames() const;
    [[nodiscard]] std::uint64_t framesRendered() const;
    [[nodiscard]] std::size_t queuedFrames() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Audio's own time base against the stream's media time: offset = media seconds -
// (frames played / clock frequency + endpoint stream latency). Drift is trimmed by asking the audio
// engine to run the stream a fraction faster or slower, not by dropping audible blocks.
//
// Budget: 40 ms end to end, below the ITU-R BT.1359-1 perceptibility thresholds (sound more than
// 45 ms early or 125 ms late). A correction is only applied outside a 15 ms deadband, and the rate
// change is clamped to 0.5 % so a large offset cannot become an audible pitch shift.
class RenderClock {
  public:
    static constexpr int kBudgetMs = 40;
    static constexpr int kDeadbandMs = 15;
    static constexpr double kMaxRateCorrection = 0.005;
    static constexpr std::uint32_t kSampleRate = 48000;

    // framesPlayed and clockFrequency come from IAudioClock::GetPosition/GetFrequency: the position
    // is expressed in the clock's own units, which is not always 48 kHz (a shared-mode render client
    // can report byte-rate multiples), so dividing by a hardcoded sample rate is wrong. qpcHns is
    // IAudioClock's QPC position, kept for diagnostics.
    void onWrite(std::int64_t framesPlayed, std::uint32_t clockFrequency, std::int64_t qpcHns,
                 std::int64_t streamLatencyHns, double mediaSeconds);

    [[nodiscard]] int offsetMs() const;
    // True once onWrite() has compared a real IAudioClock position with media time. offsetMs() is
    // only meaningful (0 is a measurement, not "never measured") when this is true.
    [[nodiscard]] bool hasMeasurement() const;
    [[nodiscard]] bool withinBudget(int budgetMs = kBudgetMs) const;
    // 1.0 inside the deadband, otherwise 1.0 +- up to kMaxRateCorrection. A positive offset means the
    // render position is behind the media, so the engine must run faster (rate > 1); a negative one
    // means it is ahead and must slow down.
    [[nodiscard]] double rateCorrection() const;

  private:
    double offsetSeconds_ = 0.0;
    bool measured_ = false;
};

// One WASAPI render stream for one card. open() is synchronous: it starts the render thread and
// returns once the endpoint is initialized; the render thread owns every COM object.
class AudioRenderer {
  public:
    AudioRenderer();
    ~AudioRenderer();

    AudioRenderer(const AudioRenderer &) = delete;
    AudioRenderer &operator=(const AudioRenderer &) = delete;

    // Empty or "default" selects the system default endpoint. False means nothing is rendering and
    // lastError() says why; the caller keeps the card alive and reports the detail.
    bool open(const std::string &deviceId);
    void submit(const float *samples, std::size_t frames);
    void setVolumePercent(float percent);
    void setMuted(bool muted);
    // Fade to silence, keep the endpoint running for the grace window, then stop. Safe to call twice.
    void beginFadeOut(int milliseconds = 20);
    void close();

    // Media time at the END of the newest submitted block, supplied by the worker from the audio
    // packet's RTP timestamp. The renderer compares it with its played position and trims drift by up
    // to 0.5 %. Without a call the renderer plays 1:1 and reports no clock offset (hasOffset() stays
    // false), which is what --test-tone needs.
    void setMediaPositionSeconds(double seconds);

    // The reopen bookkeeping every fresh endpoint needs: restart the sink (undo the stop fade, drop
    // stale queued audio) and re-base the render clock. open() calls it before touching COM, so a
    // failed reopen still leaves the sink able to play the next attempt, and reconnect() calls it
    // before opening the replacement endpoint so that endpoint's queried IAudioClock::GetFrequency
    // survives. Public because it is exactly what a reopened renderer must do and because it is
    // testable without an audio device.
    void prepareForReopen();

    // Test seam: the real reconnect() sequence (release, reset, open) with a replacement endpoint
    // that reports `reportedClockFrequency`, as a shared-mode IAudioClock can (some drivers report
    // the byte rate). Zero means the endpoint never opened and no reconnect is reported. Production
    // reconnect() supplies openDevice(); only the endpoint is substituted.
    [[nodiscard]] bool reconnectForTesting(std::uint32_t reportedClockFrequency);

    // Test seam: one render-clock update exactly as pump() performs it after a fill, without WASAPI.
    // The caller advances sinkForTesting() to simulate startup silence and passes the endpoint
    // position IAudioClock::GetPosition would report, so the media-origin handling is testable on a
    // machine with no audio device.
    void updateClockForTesting(std::uint64_t renderedFrames, std::int64_t framesPlayed,
                               std::int64_t streamLatencyHns = 0);

    // Test seam: the rate trim RenderClock would apply now (1.0 while the offset is inside the
    // deadband).
    [[nodiscard]] double rateCorrectionForTesting() const;

    // Test/diagnostic seams: the sink is the whole sample stage, and the clock frequency is what the
    // endpoint actually reports (48000 until an endpoint says otherwise).
    [[nodiscard]] AudioSink &sinkForTesting();
    [[nodiscard]] std::uint32_t clockFrequency() const;

    [[nodiscard]] bool isOpen() const;
    [[nodiscard]] double levelRms() const;
    [[nodiscard]] std::uint64_t underruns() const;
    [[nodiscard]] int offsetMs() const;
    // True once the render clock has a real IAudioClock comparison. Until then offsetMs() is 0
    // because nothing was measured, and diagnostics must say null instead of a false zero.
    [[nodiscard]] bool hasOffset() const;
    [[nodiscard]] std::uint64_t reconnects() const;
    [[nodiscard]] std::string lastError() const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace versus::receiver
