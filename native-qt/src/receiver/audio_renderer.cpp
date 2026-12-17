#include "versus/receiver/audio_renderer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <windows.h>

#include <audioclient.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <propkeydef.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propvarutil.h>
#include <wrl/client.h>
#endif

// Per-stream WASAPI renderer for the receiver worker (receiver plan Task 9).
//
// The stream is always 48 kHz float stereo. AUTOCONVERTPCM lets the audio engine insert the channel
// matrixer and sample-rate converter when the endpoint mixes at 44.1 kHz, so the worker never needs
// a resampler of its own. Volume and mute are gain applied to the samples before they reach the
// endpoint, because an OS or Volume-Mixer mute silences the Streamlabs capture too: the capture is
// process loopback, which sees the render stream after the session volume.

namespace versus::receiver {

namespace {

#ifdef _WIN32
using Microsoft::WRL::ComPtr;

constexpr std::uint32_t kSampleRate = 48000;
constexpr std::uint32_t kChannels = 2;
constexpr std::size_t kFifoCapacityFrames = 24000;  // 500 ms at 48 kHz
constexpr int kDefaultFadeMs = 20;
constexpr int kStopSilenceMs = 200;
constexpr DWORD kBufferWaitMs = 50;
constexpr std::int64_t kHnsPerSecond = 10000000;
// A media-position step larger than this is a new timeline (track replacement), not drift.
constexpr double kClockOriginJumpSeconds = 0.5;

std::string wideToUtf8(const wchar_t *text)
{
    if (text == nullptr || *text == L'\0') {
        return {};
    }
    const int required = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (required <= 0) {
        return {};
    }
    std::string utf8(static_cast<std::size_t>(required), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8.data(), required, nullptr, nullptr) <= 0) {
        return {};
    }
    if (!utf8.empty() && utf8.back() == '\0') {
        utf8.pop_back();
    }
    return utf8;
}

std::wstring utf8ToWide(const std::string &text)
{
    if (text.empty()) {
        return {};
    }
    const int required = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (required <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(required), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), required) <= 0) {
        return {};
    }
    if (!wide.empty() && wide.back() == L'\0') {
        wide.pop_back();
    }
    return wide;
}

std::string describeHresult(const char *what, HRESULT status)
{
    std::uint32_t code = static_cast<std::uint32_t>(status);
    std::string text(what);
    text += " failed (0x";
    const char *digits = "0123456789ABCDEF";
    for (int shift = 28; shift >= 0; shift -= 4) {
        text.push_back(digits[(code >> shift) & 0xFU]);
    }
    text += ')';
    return text;
}

// One COM init/release pair for a helper called from an arbitrary thread. RPC_E_CHANGED_MODE means
// the caller's apartment is already initialized, so only a successful S_OK owns the uninit.
class ComScope {
  public:
    ComScope()
    {
        const HRESULT status = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        owns_ = SUCCEEDED(status);
    }
    ~ComScope()
    {
        if (owns_) {
            CoUninitialize();
        }
    }
    ComScope(const ComScope &) = delete;
    ComScope &operator=(const ComScope &) = delete;

  private:
    bool owns_ = false;
};

std::string deviceFriendlyName(IMMDevice *device)
{
    if (device == nullptr) {
        return {};
    }
    ComPtr<IPropertyStore> store;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &store)) || !store) {
        return {};
    }
    PROPVARIANT value{};
    if (FAILED(store->GetValue(PKEY_Device_FriendlyName, &value))) {
        return {};
    }
    std::string name;
    if (value.vt == VT_LPWSTR && value.pwszVal != nullptr) {
        name = wideToUtf8(value.pwszVal);
    }
    if (value.vt == VT_LPWSTR && value.pwszVal != nullptr) {
        CoTaskMemFree(value.pwszVal);
    }
    return name;
}

void fillMixFormat(IMMDevice *device, AudioDevice &info)
{
    if (device == nullptr) {
        return;
    }
    ComPtr<IAudioClient> client;
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void **>(client.GetAddressOf()))) ||
        !client) {
        return;
    }
    WAVEFORMATEX *raw = nullptr;
    if (FAILED(client->GetMixFormat(&raw)) || raw == nullptr) {
        return;
    }
    info.sampleRate = raw->nSamplesPerSec;
    info.channels = raw->nChannels;
    info.bitsPerSample = raw->wBitsPerSample;
    CoTaskMemFree(raw);
}

std::string deviceIdOf(IMMDevice *device)
{
    if (device == nullptr) {
        return {};
    }
    LPWSTR raw = nullptr;
    if (FAILED(device->GetId(&raw)) || raw == nullptr) {
        return {};
    }
    std::string id = wideToUtf8(raw);
    CoTaskMemFree(raw);
    return id;
}

WAVEFORMATEXTENSIBLE renderFormat()
{
    WAVEFORMATEXTENSIBLE format{};
    format.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    format.Format.nChannels = static_cast<WORD>(kChannels);
    format.Format.nSamplesPerSec = kSampleRate;
    format.Format.wBitsPerSample = 32;
    format.Format.nBlockAlign =
        static_cast<WORD>((format.Format.nChannels * format.Format.wBitsPerSample) / 8);
    format.Format.nAvgBytesPerSec = format.Format.nSamplesPerSec * format.Format.nBlockAlign;
    format.Format.cbSize = static_cast<WORD>(sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX));
    format.Samples.wValidBitsPerSample = 32;
    format.dwChannelMask = KSAUDIO_SPEAKER_STEREO;
    format.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    return format;
}
#endif  // _WIN32

}  // namespace

// -------------------------------------------------------------------------------------------------
// AudioSink
// -------------------------------------------------------------------------------------------------

struct AudioSink::Impl {
    Impl(std::uint32_t rate, std::uint32_t channelCount, std::size_t capacity)
        : sampleRate(rate)
        , channels(channelCount == 0 ? 2U : channelCount)
        , capacityFrames(capacity == 0 ? 1U : capacity)
        , ring(static_cast<std::size_t>(capacityFrames) * channels, 0.0f)
    {
    }

    std::uint32_t sampleRate;
    std::uint32_t channels;
    std::size_t capacityFrames;
    std::vector<float> ring;
    std::size_t readFrame = 0;
    std::size_t queued = 0;
    float volumePercent = 100.0f;
    bool muted = false;
    float fadeGain = 1.0f;
    float fadeStep = 0.0f;
    std::size_t fadeLength = 0;
    bool fading = false;
    // Playout cushion. The worker delivers packets in bursts (its pump runs on a ~15.6 ms Windows
    // sleep while the endpoint asks for ~10 ms periods), so an unarmed sink is empty at most fills
    // and writes a zero block per boundary - the audible ticking. fill() stays silent until this many
    // frames are queued, and returns to that state after a real underrun.
    std::size_t prefillFrames = 0;
    bool armed = true;
    double rms = 0.0;
    std::uint64_t underruns = 0;
    std::uint64_t dropped = 0;
    std::uint64_t rendered = 0;
};

AudioSink::AudioSink(std::uint32_t sampleRate, std::uint32_t channels, std::size_t capacityFrames)
    : impl_(std::make_unique<Impl>(sampleRate, channels, capacityFrames))
{
}

AudioSink::~AudioSink() = default;

void AudioSink::push(const float *samples, std::size_t frames)
{
    if (samples == nullptr || frames == 0) {
        return;
    }
    auto &state = *impl_;
    const std::size_t channels = state.channels;
    const float *incoming = samples;
    std::size_t incomingFrames = frames;

    // A push larger than the whole buffer keeps the newest tail, so a late decoder burst cannot
    // stretch the latency of everything that follows it.
    if (incomingFrames > state.capacityFrames) {
        const std::size_t skipped = incomingFrames - state.capacityFrames;
        state.dropped += skipped;
        incoming = samples + (skipped * channels);
        incomingFrames = state.capacityFrames;
    }

    if (state.queued + incomingFrames > state.capacityFrames) {
        const std::size_t overflow = state.queued + incomingFrames - state.capacityFrames;
        const std::size_t dropNow = std::min(overflow, state.queued);
        state.readFrame = (state.readFrame + dropNow) % state.capacityFrames;
        state.queued -= dropNow;
        state.dropped += dropNow;
    }

    const std::size_t start = (state.readFrame + state.queued) % state.capacityFrames;
    for (std::size_t frame = 0; frame < incomingFrames; ++frame) {
        const std::size_t destination =
            ((start + frame) % state.capacityFrames) * channels;
        for (std::size_t channel = 0; channel < channels; ++channel) {
            state.ring[destination + channel] = incoming[(frame * channels) + channel];
        }
    }
    state.queued += incomingFrames;
}

void AudioSink::fill(float *destination, std::size_t frames)
{
    if (destination == nullptr || frames == 0) {
        return;
    }
    auto &state = *impl_;
    const std::size_t channels = state.channels;
    const float targetGain =
        state.muted ? 0.0f : std::clamp(state.volumePercent / 100.0f, 0.0f, 1.0f);

    // Refilling after starvation: stay silent until the cushion is back. This silence is not an
    // underrun - it is the deliberate playout delay that keeps a burst boundary out of the output.
    if (!state.armed) {
        if (state.queued < state.prefillFrames) {
            std::fill(destination, destination + (frames * channels), 0.0f);
            state.rendered += frames;
            state.rms *= 0.75;
            return;
        }
        state.armed = true;
    }

    const std::size_t available = std::min(frames, state.queued);

    double sumSquares = 0.0;
    for (std::size_t frame = 0; frame < frames; ++frame) {
        const float gain = targetGain * state.fadeGain;
        for (std::size_t channel = 0; channel < channels; ++channel) {
            float sample = 0.0f;
            if (frame < available) {
                const std::size_t source =
                    ((state.readFrame + frame) % state.capacityFrames) * channels;
                sample = state.ring[source + channel] * gain;
            }
            destination[(frame * channels) + channel] = sample;
            sumSquares += static_cast<double>(sample) * static_cast<double>(sample);
        }
        if (state.fading) {
            state.fadeGain = std::max(0.0f, state.fadeGain - state.fadeStep);
            if (state.fadeGain <= 0.0f) {
                state.fadeGain = 0.0f;
                state.fading = false;
            }
        }
    }

    state.readFrame = (state.readFrame + available) % state.capacityFrames;
    state.queued -= available;
    state.rendered += frames;
    if (available < frames) {
        ++state.underruns;
        state.armed = false;  // refill the cushion before playing again
    }
    const double blockRms =
        std::sqrt(sumSquares / static_cast<double>(frames * channels));
    state.rms = (0.75 * state.rms) + (0.25 * blockRms);
}

void AudioSink::setVolumePercent(float percent)
{
    impl_->volumePercent = percent;
}

void AudioSink::setMuted(bool muted)
{
    impl_->muted = muted;
}

void AudioSink::setPrebufferFrames(std::size_t frames)
{
    auto &state = *impl_;
    state.prefillFrames = frames;
    // Re-arm immediately only when the cushion is already there; otherwise the next fills are the
    // silent refill and must not be mistaken for playback.
    state.armed = frames == 0 || state.queued >= frames;
}

void AudioSink::beginFadeOut(int milliseconds)
{
    auto &state = *impl_;
    const int span = std::max(1, milliseconds);
    state.fadeLength =
        std::max<std::size_t>(1U, static_cast<std::size_t>(state.sampleRate) *
                                       static_cast<std::size_t>(span) / 1000U);
    state.fadeStep = 1.0f / static_cast<float>(state.fadeLength);
    state.fading = true;
}

void AudioSink::restart()
{
    auto &state = *impl_;
    // The fade is one-way by design (the stop path depends on it), so a fresh endpoint starts from a
    // full gain again. Queued audio belongs to the old endpoint and is dropped; volume and mute are
    // settings and survive.
    state.fadeGain = 1.0f;
    state.fadeStep = 0.0f;
    state.fadeLength = 0;
    state.fading = false;
    state.readFrame = 0;
    state.queued = 0;
    state.rms = 0.0;
    state.underruns = 0;
    state.armed = state.prefillFrames == 0;
    state.dropped = 0;
    state.rendered = 0;
}

float AudioSink::currentGain() const
{
    const auto &state = *impl_;
    const float targetGain =
        state.muted ? 0.0f : std::clamp(state.volumePercent / 100.0f, 0.0f, 1.0f);
    return targetGain * state.fadeGain;
}

std::size_t AudioSink::fadeFrames() const
{
    return impl_->fadeLength;
}

double AudioSink::levelRms() const
{
    return impl_->rms;
}

std::uint64_t AudioSink::underruns() const
{
    return impl_->underruns;
}

std::uint64_t AudioSink::droppedFrames() const
{
    return impl_->dropped;
}

std::uint64_t AudioSink::framesRendered() const
{
    return impl_->rendered;
}

std::size_t AudioSink::queuedFrames() const
{
    return impl_->queued;
}

// -------------------------------------------------------------------------------------------------
// RenderClock
// -------------------------------------------------------------------------------------------------

void RenderClock::onWrite(std::int64_t framesPlayed, std::uint32_t clockFrequency,
                          std::int64_t qpcHns, std::int64_t streamLatencyHns, double mediaSeconds)
{
    (void)qpcHns;  // IAudioClock's QPC position; the offset only needs position and latency.
    // The position is in the clock's units, not necessarily samples at 48 kHz: a shared-mode render
    // client commonly reports the byte rate, so dividing by a hardcoded 48000 was wrong by 8x.
    const std::uint32_t frequency = clockFrequency > 0 ? clockFrequency : kSampleRate;
    const double playedSeconds =
        static_cast<double>(framesPlayed) / static_cast<double>(frequency);
    const double latencySeconds =
        static_cast<double>(streamLatencyHns) / static_cast<double>(kHnsPerSecond);
    offsetSeconds_ = mediaSeconds - (playedSeconds + latencySeconds);
    measured_ = true;
}

int RenderClock::offsetMs() const
{
    return static_cast<int>(std::lround(offsetSeconds_ * 1000.0));
}

bool RenderClock::hasMeasurement() const
{
    return measured_;
}

bool RenderClock::withinBudget(int budgetMs) const
{
    return std::abs(offsetMs()) <= budgetMs;
}

double RenderClock::rateCorrection() const
{
    const int offset = offsetMs();
    const int magnitude = std::abs(offset);
    if (magnitude <= kDeadbandMs) {
        return 1.0;
    }
    // 0.05 % per millisecond outside the deadband, clamped at the documented 0.5 %. The sign follows
    // the error: a positive offset means the render position is behind the media, so the engine runs
    // faster; the previous inverted sign fed the error instead of correcting it.
    const double trim =
        static_cast<double>(magnitude - kDeadbandMs) * 0.0005;
    const double clamped = std::min(trim, kMaxRateCorrection);
    return offset > 0 ? 1.0 + clamped : 1.0 - clamped;
}

// -------------------------------------------------------------------------------------------------
// Device enumeration
// -------------------------------------------------------------------------------------------------

#ifdef _WIN32

std::vector<AudioDevice> enumerateRenderDevices()
{
    std::vector<AudioDevice> devices;
    ComScope com;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator))) ||
        !enumerator) {
        return devices;
    }

    std::string defaultId;
    {
        ComPtr<IMMDevice> defaultDevice;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &defaultDevice)) &&
            defaultDevice) {
            defaultId = deviceIdOf(defaultDevice.Get());
        }
    }

    ComPtr<IMMDeviceCollection> collection;
    if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) ||
        !collection) {
        return devices;
    }

    UINT count = 0;
    if (FAILED(collection->GetCount(&count))) {
        return devices;
    }
    for (UINT index = 0; index < count; ++index) {
        ComPtr<IMMDevice> device;
        if (FAILED(collection->Item(index, &device)) || !device) {
            continue;
        }
        AudioDevice info;
        info.id = deviceIdOf(device.Get());
        if (info.id.empty()) {
            continue;
        }
        info.name = deviceFriendlyName(device.Get());
        if (info.name.empty()) {
            info.name = "Output device";
        }
        info.isDefault = !defaultId.empty() && info.id == defaultId;
        fillMixFormat(device.Get(), info);
        devices.push_back(std::move(info));
    }

    std::sort(devices.begin(), devices.end(), [](const AudioDevice &left, const AudioDevice &right) {
        if (left.isDefault != right.isDefault) {
            return left.isDefault;
        }
        return left.name < right.name;
    });
    return devices;
}

std::string defaultRenderDeviceId()
{
    ComScope com;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                IID_PPV_ARGS(&enumerator))) ||
        !enumerator) {
        return {};
    }
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) || !device) {
        return {};
    }
    return deviceIdOf(device.Get());
}

// -------------------------------------------------------------------------------------------------
// AudioRenderer
// -------------------------------------------------------------------------------------------------

struct AudioRenderer::Impl {
    std::mutex sinkMutex;
    AudioSink sink{kSampleRate, kChannels, kFifoCapacityFrames};

    std::mutex clockMutex;
    RenderClock clock;

    std::atomic<bool> open{false};
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> reconnects{0};
    std::atomic<std::uint64_t> mediaBaseFrames{0};
    std::atomic<double> mediaBaseSeconds{0.0};
    // Guarded by clockMutex. Set once real media time is submitted and cleared on reopen, so the
    // render clock does not measure startup silence.
    bool hasMediaPosition = false;
    // Guarded by clockMutex. The clock origin is latched on the first measurement and re-latched
    // after a discontinuous media jump.
    bool hasClockOrigin = false;
    double clockOriginSeconds = 0.0;

    mutable std::mutex errorMutex;
    std::string lastError;

    std::string deviceId;
    std::thread thread;
    std::promise<bool> ready;
    HANDLE bufferEvent = nullptr;

    // Render-thread state. Only the render thread touches these after open() handed off.
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    ComPtr<IAudioClock> audioClock;
    ComPtr<IAudioClockAdjustment> clockAdjustment;
    UINT32 bufferFrames = 0;
    std::int64_t streamLatencyHns = 0;
    // IAudioClock::GetPosition is expressed in this many units per second (44100, 48000, or the byte
    // rate on some drivers). Queried per endpoint; 48000 until one reports its own.
    std::atomic<std::uint32_t> clockFrequency{kSampleRate};

    void setError(const std::string &message)
    {
        std::lock_guard<std::mutex> lock(errorMutex);
        lastError = message;
    }

    [[nodiscard]] std::string error() const
    {
        std::lock_guard<std::mutex> lock(errorMutex);
        return lastError;
    }

    bool fail(const char *what, HRESULT status)
    {
        setError(describeHresult(what, status));
        return false;
    }

    void releaseDevice()
    {
        if (client) {
            client->Stop();
        }
        clockAdjustment.Reset();
        audioClock.Reset();
        render.Reset();
        client.Reset();
        bufferFrames = 0;
        streamLatencyHns = 0;
    }

    bool createClient(const ComPtr<IMMDevice> &device, DWORD flags)
    {
        client.Reset();
        render.Reset();
        audioClock.Reset();
        clockAdjustment.Reset();

        if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void **>(client.GetAddressOf()))) ||
            !client) {
            setError("render endpoint activation failed");
            return false;
        }

        WAVEFORMATEXTENSIBLE format = renderFormat();
        HRESULT status = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags,
                                            /*hnsBufferDuration=*/0,
                                            /*hnsPeriodicity=*/0,
                                            reinterpret_cast<WAVEFORMATEX *>(&format), nullptr);
        if (FAILED(status)) {
            releaseDevice();
            return fail("IAudioClient::Initialize", status);
        }

        if (FAILED(client->SetEventHandle(bufferEvent)) ||
            FAILED(client->GetBufferSize(&bufferFrames)) ||
            FAILED(client->GetService(IID_PPV_ARGS(render.GetAddressOf()))) || !render) {
            setError("render client setup failed");
            releaseDevice();
            return false;
        }

        // Both are optional: without them there is no offset readout and no drift trim, but audio
        // still plays.
        if (FAILED(client->GetService(IID_PPV_ARGS(audioClock.GetAddressOf())))) {
            audioClock.Reset();
        }
        clockFrequency.store(kSampleRate, std::memory_order_relaxed);
        if (audioClock) {
            UINT64 frequency = 0;
            if (SUCCEEDED(audioClock->GetFrequency(&frequency)) && frequency > 0 &&
                frequency <= 100000000ULL) {
                clockFrequency.store(static_cast<std::uint32_t>(frequency),
                                     std::memory_order_relaxed);
            }
        }
        if (FAILED(client->GetService(IID_PPV_ARGS(clockAdjustment.GetAddressOf())))) {
            clockAdjustment.Reset();
        }
        if (FAILED(client->GetStreamLatency(&streamLatencyHns))) {
            streamLatencyHns = 0;
        }
        // The worker delivers audio in bursts (its pump runs on a ~15.6 ms Windows sleep while the
        // endpoint asks for ~10 ms periods), so a bare period-sized sink starves at almost every
        // boundary and fill() writes a zero block - the ticking this cushion removes.
        {
            std::lock_guard<std::mutex> lock(sinkMutex);
            sink.setPrebufferFrames(static_cast<std::size_t>(bufferFrames) * 3);
        }
        if (FAILED(client->Start())) {
            setError("IAudioClient::Start failed");
            releaseDevice();
            return false;
        }
        return true;
    }

    bool openDevice()
    {
        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    IID_PPV_ARGS(&enumerator))) ||
            !enumerator) {
            setError("MMDeviceEnumerator unavailable");
            return false;
        }

        ComPtr<IMMDevice> device;
        HRESULT status = E_FAIL;
        if (deviceId.empty() || deviceId == "default") {
            status = enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device);
        } else {
            status = enumerator->GetDevice(utf8ToWide(deviceId).c_str(), &device);
            if (FAILED(status) || !device) {
                // A saved device can disappear between settings load and start: fall back to the
                // default endpoint instead of failing the card, and say so in lastError().
                setError("selected render device is unavailable; using the system default");
                status = enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device);
            }
        }
        if (FAILED(status) || !device) {
            return fail("render endpoint", status);
        }

        const DWORD fullFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY |
                                AUDCLNT_STREAMFLAGS_RATEADJUST;
        if (createClient(device, fullFlags)) {
            return true;
        }
        // Older drivers can refuse RATEADJUST; the format conversion is the part that must work.
        const DWORD withoutTrim = fullFlags & ~static_cast<DWORD>(AUDCLNT_STREAMFLAGS_RATEADJUST);
        return createClient(device, withoutTrim);
    }

    void updateClock(std::uint64_t renderedFrames, std::int64_t framesPlayed,
                     std::int64_t qpcPosition)
    {
        // The base pair is written together under clockMutex (setMediaPositionSeconds /
        // prepareForReopen), so the media position cannot be half-updated here.
        std::lock_guard<std::mutex> lock(clockMutex);
        // Startup silence plays before any packet carries media time: with no submitted position
        // there is nothing to compare, so hasOffset() stays false.
        if (!hasMediaPosition) {
            return;
        }
        const double baseSeconds = mediaBaseSeconds.load();
        const std::uint64_t baseFrames = mediaBaseFrames.load();
        // Signed difference: a base frame count set between two fills must not wrap.
        const auto elapsedFrames = static_cast<std::int64_t>(renderedFrames) -
                                   static_cast<std::int64_t>(baseFrames);
        const double mediaSeconds = baseSeconds + (static_cast<double>(elapsedFrames) /
                                                    static_cast<double>(kSampleRate));
        const std::uint32_t frequency = clockFrequency.load(std::memory_order_relaxed);
        const double streamSeconds =
            static_cast<double>(framesPlayed) /
                static_cast<double>(frequency > 0 ? frequency : kSampleRate) +
            static_cast<double>(streamLatencyHns) / static_cast<double>(kHnsPerSecond);
        // The endpoint clock starts at Start, but media time 0.0 arrives with the first RTP audio
        // packet, which can be seconds later. Latch the origin on the first measurement and re-latch
        // on a discontinuous media jump (track replacement); otherwise the unaligned origin is a
        // permanent multi-second offset that pins the rate trim at its 0.5 % clamp.
        if (!hasClockOrigin ||
            std::abs(mediaSeconds - (streamSeconds - clockOriginSeconds)) >
                kClockOriginJumpSeconds) {
            clockOriginSeconds = streamSeconds - mediaSeconds;
            hasClockOrigin = true;
        }
        clock.onWrite(framesPlayed, frequency, qpcPosition, streamLatencyHns,
                      mediaSeconds + clockOriginSeconds);
    }

    bool pump()
    {
        UINT32 padding = 0;
        HRESULT status = client->GetCurrentPadding(&padding);
        if (status == AUDCLNT_E_DEVICE_INVALIDATED) {
            return reconnect();
        }
        if (FAILED(status)) {
            return fail("GetCurrentPadding", status);
        }
        if (bufferFrames <= padding) {
            return true;
        }

        const UINT32 frames = bufferFrames - padding;
        BYTE *data = nullptr;
        status = render->GetBuffer(frames, &data);
        if (status == AUDCLNT_E_DEVICE_INVALIDATED) {
            return reconnect();
        }
        if (FAILED(status)) {
            return fail("GetBuffer", status);
        }

        std::uint64_t renderedFrames = 0;
        {
            std::lock_guard<std::mutex> lock(sinkMutex);
            sink.fill(reinterpret_cast<float *>(data), frames);
            renderedFrames = sink.framesRendered();
        }
        render->ReleaseBuffer(frames, 0);

        if (audioClock) {
            UINT64 framesPlayed = 0;
            UINT64 qpcPosition = 0;
            if (SUCCEEDED(audioClock->GetPosition(&framesPlayed, &qpcPosition))) {
                updateClock(renderedFrames, static_cast<std::int64_t>(framesPlayed),
                            static_cast<std::int64_t>(qpcPosition));
            }
        }

        trimClockOncePerSecond();
        return true;
    }

    void trimClockOncePerSecond()
    {
        if (!clockAdjustment) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - lastTrim < std::chrono::seconds(1)) {
            return;
        }
        lastTrim = now;
        double correction = 1.0;
        {
            std::lock_guard<std::mutex> lock(clockMutex);
            correction = clock.rateCorrection();
        }
        clockAdjustment->SetSampleRate(static_cast<double>(kSampleRate) * correction);
    }

    bool reconnect()
    {
        return reconnectWith([this]() { return openDevice(); });
    }

    // The endpoint-swap sequence. Production passes openDevice(); the test seam supplies a function
    // that reports the replacement endpoint's clock frequency, so the reset-before-open ordering is
    // reachable without WASAPI.
    bool reconnectWith(const std::function<bool()> &openEndpoint)
    {
        const std::uint64_t attempt = reconnects.fetch_add(1) + 1;
        setError("render endpoint changed; reconnecting (attempt " + std::to_string(attempt) + ")");
        releaseDevice();
        // Reset sink and clock state before opening the replacement endpoint so openDevice()'s
        // newly queried IAudioClock::GetFrequency value is preserved rather than clobbered.
        prepareForReopen();
        for (int backoff = 0; backoff < 20 && !stop.load(); ++backoff) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (openEndpoint()) {
                lastTrim = std::chrono::steady_clock::now();
                return true;
            }
        }
        return false;
    }

    void prepareForReopen()
    {
        {
            std::lock_guard<std::mutex> lock(sinkMutex);
            sink.restart();
        }
        {
            std::lock_guard<std::mutex> lock(clockMutex);
            clock = RenderClock{};
            mediaBaseFrames.store(0);
            mediaBaseSeconds.store(0.0);
            hasMediaPosition = false;
            hasClockOrigin = false;
            clockOriginSeconds = 0.0;
        }
        clockFrequency.store(kSampleRate, std::memory_order_relaxed);
    }

    void run()
    {
        const HRESULT comStatus = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool comOwned = SUCCEEDED(comStatus);
        if (!comOwned && comStatus != RPC_E_CHANGED_MODE) {
            setError("COM initialization failed on the render thread");
            ready.set_value(false);
            return;
        }

        const bool opened = openDevice();
        ready.set_value(opened);
        if (opened) {
            open.store(true);
            lastTrim = std::chrono::steady_clock::now();
            while (!stop.load()) {
                const DWORD wait = WaitForSingleObject(bufferEvent, kBufferWaitMs);
                if (stop.load()) {
                    break;
                }
                if (wait != WAIT_OBJECT_0) {
                    continue;
                }
                if (!pump()) {
                    break;
                }
            }
            releaseDevice();
            open.store(false);
        }

        if (comOwned) {
            CoUninitialize();
        }
    }

    std::chrono::steady_clock::time_point lastTrim = std::chrono::steady_clock::now();
};

AudioRenderer::AudioRenderer() : impl_(std::make_unique<Impl>()) {}

AudioRenderer::~AudioRenderer()
{
    close();
}

bool AudioRenderer::open(const std::string &deviceId)
{
    close();

    auto &state = *impl_;
    // Before anything can fail: a renderer that was faded to silence must come back with a full
    // gain. Leaving this to a successful open is what made a device change permanent silence.
    prepareForReopen();
    state.deviceId = deviceId;
    state.stop.store(false);
    state.reconnects.store(0);
    state.setError({});
    state.bufferEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (state.bufferEvent == nullptr) {
        state.setError("could not create the render event");
        return false;
    }

    state.ready = std::promise<bool>();
    auto result = state.ready.get_future();
    state.thread = std::thread([this]() { impl_->run(); });

    if (result.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        state.setError("render endpoint did not initialize within 5 s");
        state.stop.store(true);
        if (state.bufferEvent != nullptr) {
            SetEvent(state.bufferEvent);
        }
        state.thread.join();
        CloseHandle(state.bufferEvent);
        state.bufferEvent = nullptr;
        return false;
    }

    const bool opened = result.get();
    if (!opened) {
        state.stop.store(true);
        if (state.bufferEvent != nullptr) {
            SetEvent(state.bufferEvent);
        }
        state.thread.join();
        CloseHandle(state.bufferEvent);
        state.bufferEvent = nullptr;
        return false;
    }
    return true;
}

void AudioRenderer::submit(const float *samples, std::size_t frames)
{
    if (samples == nullptr || frames == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->sinkMutex);
    impl_->sink.push(samples, frames);
}

void AudioRenderer::setVolumePercent(float percent)
{
    std::lock_guard<std::mutex> lock(impl_->sinkMutex);
    impl_->sink.setVolumePercent(percent);
}

void AudioRenderer::setMuted(bool muted)
{
    std::lock_guard<std::mutex> lock(impl_->sinkMutex);
    impl_->sink.setMuted(muted);
}

void AudioRenderer::beginFadeOut(int milliseconds)
{
    std::lock_guard<std::mutex> lock(impl_->sinkMutex);
    impl_->sink.beginFadeOut(milliseconds);
}

void AudioRenderer::close()
{
    auto &state = *impl_;
    if (!state.thread.joinable()) {
        return;
    }

    // Fade first over kDefaultFadeMs (20 ms), then leave the endpoint running for kStopSilenceMs
    // (200 ms) of trailing silence so Streamlabs never sees the render stream vanish mid-frame.
    {
        std::lock_guard<std::mutex> lock(state.sinkMutex);
        state.sink.beginFadeOut(kDefaultFadeMs);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(kDefaultFadeMs + kStopSilenceMs));

    state.stop.store(true);
    if (state.bufferEvent != nullptr) {
        SetEvent(state.bufferEvent);
    }
    state.thread.join();
    if (state.bufferEvent != nullptr) {
        CloseHandle(state.bufferEvent);
        state.bufferEvent = nullptr;
    }
    state.open.store(false);
}

void AudioRenderer::setMediaPositionSeconds(double seconds)
{
    auto &state = *impl_;
    // `seconds` is the media time at the END of the newest submitted block, i.e. at the stream
    // position written so far (rendered + queued). Anchoring it to framesRendered alone put the
    // anchor at the start of the queue, so the playhead read `queued` frames too early - a permanent
    // offset of one prefill cushion. Both values are stored together for pump()'s reader.
    std::lock_guard<std::mutex> clockLock(state.clockMutex);
    {
        std::lock_guard<std::mutex> lock(state.sinkMutex);
        state.mediaBaseFrames.store(state.sink.framesRendered() + state.sink.queuedFrames());
    }
    state.mediaBaseSeconds.store(seconds);
    state.hasMediaPosition = true;
}

void AudioRenderer::prepareForReopen()
{
    impl_->prepareForReopen();
}

bool AudioRenderer::reconnectForTesting(std::uint32_t reportedClockFrequency)
{
    if (reportedClockFrequency == 0) {
        return false;  // an endpoint that reports no clock never opened; nothing to preserve
    }
    return impl_->reconnectWith([this, reportedClockFrequency]() {
        // The same store Impl::openDevice() performs after IAudioClock::GetFrequency succeeds.
        impl_->clockFrequency.store(reportedClockFrequency, std::memory_order_relaxed);
        return true;
    });
}

AudioSink &AudioRenderer::sinkForTesting()
{
    return impl_->sink;
}

std::uint32_t AudioRenderer::clockFrequency() const
{
    return impl_->clockFrequency.load(std::memory_order_relaxed);
}

void AudioRenderer::updateClockForTesting(std::uint64_t renderedFrames, std::int64_t framesPlayed,
                                          std::int64_t streamLatencyHns)
{
    impl_->streamLatencyHns = streamLatencyHns;
    impl_->updateClock(renderedFrames, framesPlayed, 0);
}

double AudioRenderer::rateCorrectionForTesting() const
{
    std::lock_guard<std::mutex> lock(impl_->clockMutex);
    return impl_->clock.rateCorrection();
}

bool AudioRenderer::isOpen() const
{
    return impl_->open.load();
}

double AudioRenderer::levelRms() const
{
    std::lock_guard<std::mutex> lock(impl_->sinkMutex);
    return impl_->sink.levelRms();
}

std::uint64_t AudioRenderer::underruns() const
{
    std::lock_guard<std::mutex> lock(impl_->sinkMutex);
    return impl_->sink.underruns();
}

int AudioRenderer::offsetMs() const
{
    std::lock_guard<std::mutex> lock(impl_->clockMutex);
    return impl_->clock.offsetMs();
}

bool AudioRenderer::hasOffset() const
{
    std::lock_guard<std::mutex> lock(impl_->clockMutex);
    return impl_->clock.hasMeasurement();
}

std::uint64_t AudioRenderer::reconnects() const
{
    return impl_->reconnects.load();
}

std::string AudioRenderer::lastError() const
{
    return impl_->error();
}

#else  // !_WIN32

std::vector<AudioDevice> enumerateRenderDevices()
{
    return {};
}

std::string defaultRenderDeviceId()
{
    return {};
}

struct AudioRenderer::Impl {
    AudioSink sink{RenderClock::kSampleRate, 2, 24000};
};

AudioRenderer::AudioRenderer() : impl_(std::make_unique<Impl>()) {}
AudioRenderer::~AudioRenderer() = default;
bool AudioRenderer::open(const std::string &) { return false; }
void AudioRenderer::submit(const float *, std::size_t) {}
void AudioRenderer::setVolumePercent(float) {}
void AudioRenderer::setMuted(bool) {}
void AudioRenderer::beginFadeOut(int) {}
void AudioRenderer::close() {}
void AudioRenderer::setMediaPositionSeconds(double) {}
void AudioRenderer::prepareForReopen() {}
bool AudioRenderer::reconnectForTesting(std::uint32_t) { return false; }
void AudioRenderer::updateClockForTesting(std::uint64_t, std::int64_t, std::int64_t) {}
double AudioRenderer::rateCorrectionForTesting() const { return 1.0; }
AudioSink &AudioRenderer::sinkForTesting()
{
    return impl_->sink;
}
std::uint32_t AudioRenderer::clockFrequency() const
{
    return RenderClock::kSampleRate;
}
bool AudioRenderer::isOpen() const { return false; }
double AudioRenderer::levelRms() const { return 0.0; }
std::uint64_t AudioRenderer::underruns() const { return 0; }
int AudioRenderer::offsetMs() const { return 0; }
bool AudioRenderer::hasOffset() const { return false; }
std::uint64_t AudioRenderer::reconnects() const { return 0; }
std::string AudioRenderer::lastError() const { return "Windows only"; }

#endif  // _WIN32

}  // namespace versus::receiver
