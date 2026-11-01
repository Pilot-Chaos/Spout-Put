#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <numeric>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "versus/video/encoder_output_config.h"
#include "versus/video/gpu_alpha_packer.h"
#include "versus/video/nv12_kernel.h"
#include "versus/video/sbs_alpha_pack.h"
#include "versus/video/pipeline_diag.h"
#include "versus/video/video_encoder.h"
#include "versus/video/window_capture.h"

#ifdef _WIN32
// NOMINMAX: this file uses std::min/std::max throughout, and windows.h's min/max
// macros would rewrite them.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#pragma comment(lib, "psapi.lib")
#endif

namespace {

using Clock = std::chrono::steady_clock;

struct BenchMode {
    std::string name;
    versus::video::HardwareEncoder preferredHardware;
    bool forceFfmpegNvenc;
};

struct BenchResult {
    std::string modeName;
    std::string frameSource;
    std::string codecName;
    bool alphaMask = false;
    bool initOk = false;
    std::string activeEncoder;
    bool hardwareActive = false;
    int framesAttempted = 0;
    int framesEncoded = 0;
    int bitrateUpdates = 0;
    int timestampViolations = 0;
    std::int64_t liveTimestampFloor = 300000000LL;
    std::int64_t firstPacketPts = -1;
    std::int64_t lastPacketPts = -1;
    int maxConsecutiveMisses = 0;
    std::uint64_t encodedBytes = 0;
    double elapsedSeconds = 0.0;
    double callMsTotal = 0.0;
    double callMsMax = 0.0;
    std::vector<double> callMsSamples;
};

std::string lowerCopy(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

double asSeconds(const Clock::duration d) {
    return std::chrono::duration_cast<std::chrono::duration<double>>(d).count();
}

versus::video::CapturedFrame makeFrame(int width, int height, int frameIndex, int frameRate) {
    versus::video::CapturedFrame frame;
    frame.width = width;
    frame.height = height;
    frame.stride = width * 4;
    frame.timestamp = static_cast<std::int64_t>(frameIndex) * (10000000LL / std::max(1, frameRate));
    frame.format = versus::video::CapturedFrame::Format::BGRA;
    frame.data.resize(static_cast<size_t>(frame.stride) * static_cast<size_t>(frame.height));

    for (int y = 0; y < height; ++y) {
        std::uint8_t *row = frame.data.data() + static_cast<size_t>(y) * static_cast<size_t>(frame.stride);
        for (int x = 0; x < width; ++x) {
            const int idx = x * 4;
            const std::uint8_t b = static_cast<std::uint8_t>((x + frameIndex * 3) & 0xFF);
            const std::uint8_t g = static_cast<std::uint8_t>((y + frameIndex * 2) & 0xFF);
            const std::uint8_t r = static_cast<std::uint8_t>((x + y + frameIndex * 5) & 0xFF);
            row[idx + 0] = b;
            row[idx + 1] = g;
            row[idx + 2] = r;
            row[idx + 3] = 255;
        }
    }

    return frame;
}

versus::video::CapturedFrame makeGrayFrame(int width, int height, int frameIndex, int frameRate) {
    versus::video::CapturedFrame frame;
    frame.width = width;
    frame.height = height;
    frame.stride = width;
    frame.timestamp = static_cast<std::int64_t>(frameIndex) * (10000000LL / std::max(1, frameRate));
    frame.format = versus::video::CapturedFrame::Format::Gray;
    frame.data.resize(static_cast<size_t>(frame.stride) * static_cast<size_t>(frame.height));

    const int boxSize = std::max(16, std::min(width, height) / 4);
    const int travel = std::max(1, width - boxSize);
    const int boxX = (frameIndex * 5) % travel;
    const int boxY = std::max(0, (height - boxSize) / 2);
    for (int y = 0; y < height; ++y) {
        std::uint8_t *row = frame.data.data() + static_cast<size_t>(y) * static_cast<size_t>(frame.stride);
        for (int x = 0; x < width; ++x) {
            row[x] = (x >= boxX && x < boxX + boxSize && y >= boxY && y < boxY + boxSize) ? 255 : 0;
        }
    }

    return frame;
}

const char *codecName(versus::video::VideoCodec codec) {
    switch (codec) {
        case versus::video::VideoCodec::VP8:
            return "vp8";
        case versus::video::VideoCodec::VP9:
            return "vp9";
        case versus::video::VideoCodec::AV1:
            return "av1";
        case versus::video::VideoCodec::H265:
            return "h265";
        case versus::video::VideoCodec::H264:
        default:
            return "h264";
    }
}

versus::video::VideoCodec parseCodec(std::string value) {
    value = lowerCopy(std::move(value));
    if (value == "vp8") {
        return versus::video::VideoCodec::VP8;
    }
    if (value == "vp9") {
        return versus::video::VideoCodec::VP9;
    }
    if (value == "av1") {
        return versus::video::VideoCodec::AV1;
    }
    if (value == "h265" || value == "hevc") {
        return versus::video::VideoCodec::H265;
    }
    return versus::video::VideoCodec::H264;
}

BenchResult runBench(const BenchMode &mode,
                     int width,
                     int height,
                     int fps,
                     int frameCount,
                     int bitrateKbps,
                     int progressEvery,
                     bool reuseFrame,
                     int precomputeFrames,
                     versus::video::VideoCodec codec,
                     bool alphaMask,
                     int bitrateUpdateFrame) {
    BenchResult result;
    result.modeName = mode.name;
    result.frameSource = reuseFrame
        ? "reuse"
        : (precomputeFrames > 0 ? "precompute" : "generated");
    result.codecName = codecName(codec);
    result.alphaMask = alphaMask;

    versus::video::EncoderConfig config;
    config.codec = codec;
    config.preferredHardware = mode.preferredHardware;
    config.forceFfmpegNvenc = mode.forceFfmpegNvenc;
    config.enableAlpha = alphaMask;
    config.width = width;
    config.height = height;
    config.frameRate = fps;
    config.bitrate = bitrateKbps;
    config.minBitrate = std::max(250, bitrateKbps / 2);
    config.maxBitrate = std::max(config.bitrate, bitrateKbps + 4000);
    config.gopSize = std::max(1, fps);
    config.bFrames = 0;
    config.lowLatency = true;

    versus::video::VideoEncoder encoder;
    if (!encoder.initialize(config)) {
        return result;
    }

    result.initOk = true;
    result.activeEncoder = encoder.activeEncoderName();
    result.hardwareActive = encoder.isHardwareEncoderActive();

    std::vector<versus::video::CapturedFrame> framePool;
    if (reuseFrame) {
        framePool.push_back(alphaMask ? makeGrayFrame(width, height, 0, fps) : makeFrame(width, height, 0, fps));
    } else if (precomputeFrames > 0) {
        framePool.reserve(static_cast<size_t>(precomputeFrames));
        for (int i = 0; i < precomputeFrames; ++i) {
            framePool.push_back(alphaMask ? makeGrayFrame(width, height, i, fps) : makeFrame(width, height, i, fps));
        }
    }

    const auto frameInterval = std::chrono::duration<double>(1.0 / static_cast<double>(std::max(1, fps)));
    auto nextFrameTime = Clock::now();
    const auto start = Clock::now();
    result.callMsSamples.reserve(static_cast<size_t>(frameCount));

    int consecutiveMisses = 0;
    for (int i = 0; i < frameCount; ++i) {
        versus::video::CapturedFrame generatedFrame;
        versus::video::CapturedFrame *frame = nullptr;
        if (!framePool.empty()) {
            frame = &framePool[static_cast<size_t>(i) % framePool.size()];
            frame->timestamp = static_cast<std::int64_t>(i) * (10000000LL / std::max(1, fps));
        } else {
            generatedFrame = alphaMask ? makeGrayFrame(width, height, i, fps) : makeFrame(width, height, i, fps);
            frame = &generatedFrame;
        }
        frame->timestamp = result.liveTimestampFloor
            + static_cast<std::int64_t>(i) * (10000000LL / std::max(1, fps));
        if (bitrateUpdateFrame > 0 && (i + 1) == bitrateUpdateFrame) {
            encoder.setBitrate(std::max(250, bitrateKbps * 3 / 4));
            result.bitrateUpdates++;
        }
        versus::video::EncodedPacket packet;
        const auto callStart = Clock::now();
        const bool ok = encoder.encode(*frame, packet);
        const double callMs = asSeconds(Clock::now() - callStart) * 1000.0;
        result.callMsTotal += callMs;
        result.callMsMax = std::max(result.callMsMax, callMs);
        result.callMsSamples.push_back(callMs);
        result.framesAttempted++;
        if (ok) {
            result.framesEncoded++;
            result.encodedBytes += packet.data.size();
            if (result.firstPacketPts < 0) {
                result.firstPacketPts = packet.pts;
            }
            if (packet.pts < result.liveTimestampFloor
                || (result.lastPacketPts >= 0 && packet.pts < result.lastPacketPts)) {
                result.timestampViolations++;
            }
            result.lastPacketPts = packet.pts;
            consecutiveMisses = 0;
        } else {
            consecutiveMisses++;
            result.maxConsecutiveMisses = std::max(result.maxConsecutiveMisses, consecutiveMisses);
        }

        if (progressEvery > 0 && (((i + 1) % progressEvery) == 0 || callMs > 150.0)) {
            std::cout << "# progress"
                      << " mode=" << mode.name
                      << " frame=" << (i + 1)
                      << " ok=" << (ok ? 1 : 0)
                      << " callMs=" << std::fixed << std::setprecision(2) << callMs
                      << std::endl;
        }

        nextFrameTime += std::chrono::duration_cast<Clock::duration>(frameInterval);
        std::this_thread::sleep_until(nextFrameTime);
    }

    result.elapsedSeconds = std::max(0.001, asSeconds(Clock::now() - start));
    encoder.shutdown();
    return result;
}

void printResult(const BenchResult &r) {
    const double encodedFps = (r.elapsedSeconds > 0.0)
        ? static_cast<double>(r.framesEncoded) / r.elapsedSeconds
        : 0.0;
    const double successPct = (r.framesAttempted > 0)
        ? (100.0 * static_cast<double>(r.framesEncoded) / static_cast<double>(r.framesAttempted))
        : 0.0;
    const double avgKbitsPerFrame = (r.framesEncoded > 0)
        ? (8.0 * static_cast<double>(r.encodedBytes) / 1000.0) / static_cast<double>(r.framesEncoded)
        : 0.0;
    const double avgCallMs = (r.framesAttempted > 0)
        ? r.callMsTotal / static_cast<double>(r.framesAttempted)
        : 0.0;
    double p95CallMs = 0.0;
    if (!r.callMsSamples.empty()) {
        std::vector<double> samples = r.callMsSamples;
        std::sort(samples.begin(), samples.end());
        const size_t idx = std::min(samples.size() - 1,
                                    static_cast<size_t>(std::ceil(static_cast<double>(samples.size()) * 0.95)) - 1);
        p95CallMs = samples[idx];
    }

    std::cout << "{"
              << "\"mode\":\"" << r.modeName << "\","
              << "\"frameSource\":\"" << r.frameSource << "\","
              << "\"codec\":\"" << r.codecName << "\","
              << "\"alphaMask\":" << (r.alphaMask ? "true" : "false") << ","
              << "\"initOk\":" << (r.initOk ? "true" : "false") << ","
              << "\"activeEncoder\":\"" << r.activeEncoder << "\","
              << "\"hardwareActive\":" << (r.hardwareActive ? "true" : "false") << ","
              << "\"framesAttempted\":" << r.framesAttempted << ","
              << "\"framesEncoded\":" << r.framesEncoded << ","
              << "\"bitrateUpdates\":" << r.bitrateUpdates << ","
              << "\"liveTimestampFloor\":" << r.liveTimestampFloor << ","
              << "\"firstPacketPts\":" << r.firstPacketPts << ","
              << "\"lastPacketPts\":" << r.lastPacketPts << ","
              << "\"timestampViolations\":" << r.timestampViolations << ","
              << "\"timestampValidationOk\":"
              << ((r.framesEncoded > 0 && r.timestampViolations == 0) ? "true" : "false") << ","
              << "\"successPct\":" << std::fixed << std::setprecision(2) << successPct << ","
              << "\"encodedFps\":" << std::fixed << std::setprecision(2) << encodedFps << ","
              << "\"maxConsecutiveMisses\":" << r.maxConsecutiveMisses << ","
              << "\"avgKbitsPerFrame\":" << std::fixed << std::setprecision(2) << avgKbitsPerFrame << ","
              << "\"avgCallMs\":" << std::fixed << std::setprecision(2) << avgCallMs << ","
              << "\"p95CallMs\":" << std::fixed << std::setprecision(2) << p95CallMs << ","
              << "\"maxCallMs\":" << std::fixed << std::setprecision(2) << r.callMsMax
              << "}" << std::endl;
}

// ===========================================================================
// Packed-path baseline.
//
// Per frame this runs what VersusApp::packAlphaFrameForHq plus the HQ encode do,
// with nothing of the app present: pack a base-geometry BGRA frame into the
// packed 2W x H NV12 frame, declare that frame's geometry with the same
// predicate the app calls (nv12_kernel.h:declarePackedFrameGeometry), then hand
// it to VideoEncoder::encode, configured through primaryVideoEncoderConfig with
// alphaPacking=SideBySideHorizontal so the width is doubled in ONE place
// (encoder_output_config.h:188) and never by hand here.
//
// The goal is RESOURCE USE, not latency: per frame it records where the wall
// time and the CPU time go (upload / dispatch / readback / pack total / encode),
// the process CPU time, peak working set, steady-state RSS and RSS growth. The
// readback is a CPU memcpy, so wall time and process CPU time legitimately
// differ, and both are reported rather than one standing in for the other.
//
// Measurement only. No product behaviour is touched, and nothing here is
// reachable from the app.
// ===========================================================================

struct StageSummary {
    int samples = 0;
    double meanUs = 0.0;
    double p50Us = 0.0;
    double p95Us = 0.0;
    double maxUs = 0.0;
};

// The same percentile rule the existing call-latency summary uses:
// ceil(p * n) - 1, clamped into range.
std::size_t percentileIndex(std::size_t count, double fraction) {
    if (count == 0) {
        return 0;
    }
    const double raw = std::ceil(static_cast<double>(count) * fraction);
    const std::size_t idx = raw < 1.0 ? 0 : static_cast<std::size_t>(raw) - 1;
    return std::min(count - 1, idx);
}

StageSummary summarize(const std::vector<double> &rawSamples) {
    StageSummary summary;
    if (rawSamples.empty()) {
        return summary;
    }
    std::vector<double> samples = rawSamples;
    std::sort(samples.begin(), samples.end());
    const double total = std::accumulate(samples.begin(), samples.end(), 0.0);
    summary.samples = static_cast<int>(samples.size());
    summary.meanUs = total / static_cast<double>(samples.size());
    summary.p50Us = samples[percentileIndex(samples.size(), 0.50)];
    summary.p95Us = samples[percentileIndex(samples.size(), 0.95)];
    summary.maxUs = samples.back();
    return summary;
}

// The four fields the diagnostic line reads, plus the residual that is what
// readbackOutput() does NOT report: the two host copies inside packPixels after
// the readback (stagingBytes_ -> stagingFrame_ -> the caller's vector). Computed
// rather than measured, so it is reported as a residual and its accuracy depends
// on dispatchUs being resolved for the same frame (the count of unresolved
// samples is reported beside it).
double steadyNowUs() {
    return std::chrono::duration<double, std::micro>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

#ifdef _WIN32
double processCpuSeconds() {
    FILETIME creation{};
    FILETIME exitTime{};
    FILETIME kernelTime{};
    FILETIME userTime{};
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exitTime, &kernelTime, &userTime)) {
        return 0.0;
    }
    const auto toTicks = [](const FILETIME &ft) {
        ULARGE_INTEGER value{};
        value.LowPart = ft.dwLowDateTime;
        value.HighPart = ft.dwHighDateTime;
        return static_cast<double>(value.QuadPart);
    };
    // 100 ns units, kernel + user, which is what "process CPU time" means here.
    return (toTicks(kernelTime) + toTicks(userTime)) * 1e-7;
}

std::size_t workingSetBytes() {
    PROCESS_MEMORY_COUNTERS counters{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) {
        return 0;
    }
    return static_cast<std::size_t>(counters.WorkingSetSize);
}

std::size_t peakWorkingSetBytes() {
    PROCESS_MEMORY_COUNTERS counters{};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) {
        return 0;
    }
    return static_cast<std::size_t>(counters.PeakWorkingSetSize);
}
#else
double processCpuSeconds() { return 0.0; }
std::size_t workingSetBytes() { return 0; }
std::size_t peakWorkingSetBytes() { return 0; }
#endif

// CPU time of this process's own ffmpeg.exe children - the external encoder the
// AV1 arm runs. Its cost is NOT in our GetProcessTimes, and the answer to "what
// does the external-ffmpeg ingest path cost per frame" is only honest if the
// child's own read/copy/encode is measured rather than ignored. Matched on
// PARENT PID as well as image name, so an unrelated ffmpeg on the machine cannot
// be counted.
#ifdef _WIN32
double ffmpegChildCpuSeconds() {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0.0;
    }
    const DWORD selfPid = GetCurrentProcessId();
    double total = 0.0;
    PROCESSENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    if (Process32First(snapshot, &entry)) {
        do {
            if (entry.th32ParentProcessID != selfPid) {
                continue;
            }
            if (_wcsicmp(entry.szExeFile, L"ffmpeg.exe") != 0) {
                continue;
            }
            HANDLE child = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
            if (child == nullptr) {
                continue;
            }
            FILETIME creation{};
            FILETIME exitTime{};
            FILETIME kernelTime{};
            FILETIME userTime{};
            if (GetProcessTimes(child, &creation, &exitTime, &kernelTime, &userTime)) {
                ULARGE_INTEGER kernel{};
                ULARGE_INTEGER user{};
                kernel.LowPart = kernelTime.dwLowDateTime;
                kernel.HighPart = kernelTime.dwHighDateTime;
                user.LowPart = userTime.dwLowDateTime;
                user.HighPart = userTime.dwHighDateTime;
                total += static_cast<double>(kernel.QuadPart + user.QuadPart) * 1e-7;
            }
            CloseHandle(child);
        } while (Process32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return total;
}
#else
double ffmpegChildCpuSeconds() { return 0.0; }
#endif

// Samples the process's resident set once a second for the whole run, the rate
// the later RSS-growth claim is defined at, and - when asked - this process's
// ffmpeg children's cumulative CPU on the same tick. Sampling from a second
// thread keeps the frame loop free of any per-second branch and keeps a sample
// off the measured path.
class ProcessSampler {
  public:
    void start(bool sampleFfmpegChild) {
        sampleFfmpegChild_ = sampleFfmpegChild;
        running_.store(true);
        thread_ = std::thread([this]() {
            while (running_.load()) {
                const std::size_t bytes = workingSetBytes();
                const double childCpu = sampleFfmpegChild_ ? ffmpegChildCpuSeconds() : 0.0;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    samples_.push_back(bytes);
                    childCpuSamples_.push_back(childCpu);
                }
                for (int i = 0; i < 10 && running_.load(); ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }
        });
    }

    void stop() {
        running_.store(false);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    std::vector<std::size_t> samples() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return samples_;
    }

    std::vector<double> childCpuSamples() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return childCpuSamples_;
    }

  private:
    bool sampleFfmpegChild_ = false;
    std::atomic<bool> running_{false};
    std::thread thread_;
    mutable std::mutex mutex_;
    std::vector<std::size_t> samples_;
    std::vector<double> childCpuSamples_;
};

// Least-squares slope of RSS over time, converted to bytes per minute. Samples
// are one second apart, so the abscissa is the sample index.
//
// The FIRST sample is dropped: it is taken while the device, shader, encoder and
// fixtures are still being created, so including it reports start-up allocation
// as if it were steady growth - measured here as ~160 MB/min on a 10 s run whose
// working set was flat afterwards. Growth is the slope over the steady window.
double rssGrowthBytesPerMinute(const std::vector<std::size_t> &allSamples) {
    if (allSamples.size() < 4) {
        return 0.0;
    }
    const std::vector<std::size_t> samples(allSamples.begin() + 1, allSamples.end());
    const double n = static_cast<double>(samples.size());
    double sumX = 0.0;
    double sumY = 0.0;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        sumX += static_cast<double>(i);
        sumY += static_cast<double>(samples[i]);
    }
    const double meanX = sumX / n;
    const double meanY = sumY / n;
    double numerator = 0.0;
    double denominator = 0.0;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const double dx = static_cast<double>(i) - meanX;
        numerator += dx * (static_cast<double>(samples[i]) - meanY);
        denominator += dx * dx;
    }
    if (denominator <= 0.0) {
        return 0.0;
    }
    return (numerator / denominator) * 60.0;
}

// Steady state is defined as the median of every sample taken after the first
// second: the first sample is dominated by start-up allocations (device, shader,
// encoder, fixture) and is not a steady-state number.
std::size_t steadyStateRss(const std::vector<std::size_t> &samples) {
    if (samples.empty()) {
        return 0;
    }
    std::vector<std::size_t> kept(samples.begin() + (samples.size() > 1 ? 1 : 0), samples.end());
    std::sort(kept.begin(), kept.end());
    return kept[kept.size() / 2];
}

enum class PackVariant { GpuBytes, GpuTexture, GpuTextureZeroCopy, Cpu };

const char *packVariantName(PackVariant variant) {
    switch (variant) {
        case PackVariant::GpuTexture:
            return "gpu-texture";
        case PackVariant::GpuTextureZeroCopy:
            return "texture-zerocopy";
        case PackVariant::Cpu:
            return "cpu";
        case PackVariant::GpuBytes:
        default:
            return "gpu-bytes";
    }
}

bool isGpuPackVariant(PackVariant variant) {
    return variant == PackVariant::GpuBytes || variant == PackVariant::GpuTexture ||
           variant == PackVariant::GpuTextureZeroCopy;
}

// The app's capture delivers a frame whose alpha the packed path divides by or
// copies, so a fixture with no alpha variation would measure a branch the live
// path does not take in full: a soft gradient, a hard matte edge, a fully
// transparent region and an opaque region are all present, and each fixture in
// the set is displaced so the encoder is handed changing content rather than a
// still picture it can skip.
std::vector<std::uint8_t> makePackedFixture(int width, int height, int seed) {
    std::vector<std::uint8_t> bgra(static_cast<std::size_t>(width) *
                                   static_cast<std::size_t>(height) * 4u);
    const int boxSize = std::max(16, std::min(width, height) / 3);
    const int travel = std::max(1, width - boxSize);
    const int boxX = (seed * 173) % travel;
    const int boxY = std::max(0, (height - boxSize) / 2 + (seed % 2 == 0 ? -60 : 60));
    for (int y = 0; y < height; ++y) {
        std::uint8_t *row = bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4u;
        for (int x = 0; x < width; ++x) {
            const bool insideBox =
                x >= boxX && x < boxX + boxSize && y >= boxY && y < boxY + boxSize;
            const int idx = x * 4;
            const std::uint8_t r = static_cast<std::uint8_t>((x + seed * 37) & 0xFF);
            const std::uint8_t g = static_cast<std::uint8_t>((y + seed * 53) & 0xFF);
            const std::uint8_t b = static_cast<std::uint8_t>((x + y + seed * 97) & 0xFF);
            // Straight alpha: opaque inside the box, a horizontal soft ramp
            // outside it, and one fully transparent column band.
            std::uint8_t a = 255;
            if (!insideBox) {
                const int ramp = (x * 255) / std::max(1, width - 1);
                a = static_cast<std::uint8_t>(std::clamp(ramp, 24, 235));
                if (x > width / 3 && x < width / 3 + 8) {
                    a = 0;
                }
            }
            row[idx + 0] = b;
            row[idx + 1] = g;
            row[idx + 2] = r;
            row[idx + 3] = a;
        }
    }
    return bgra;
}

struct PackedArmResult {
    std::string arm;
    std::string packVariant;
    std::string codecName;
    int baseWidth = 0;
    int baseHeight = 0;
    int wireWidth = 0;
    int wireHeight = 0;
    int fps = 0;
    int bitrateKbps = 0;
    bool packerAvailable = false;
    bool initOk = false;
    std::string activeEncoder;
    std::string fallbackReason;
    bool zeroCopyActive = false;
    std::string activeInputFormat;
    bool hardwareActive = false;
    int framesAttempted = 0;
    int packOkFrames = 0;
    int encodeOkFrames = 0;
    int declareFailures = 0;
    int dispatchResolved = 0;
    int dispatchSkipped = 0;
    std::vector<double> uploadUs;
    std::vector<double> dispatchUs;
    std::vector<double> readbackUs;
    std::vector<double> packTotalUs;
    std::vector<double> packerResidualUs;
    std::vector<double> encodeUs;
    std::vector<double> frameWallUs;
    // Process CPU time is reported per frame as the RUN AVERAGE, not per frame:
    // GetProcessTimes on Windows updates on the scheduler's ~15.6 ms tick, so a
    // per-frame delta on a 16.7 ms frame is quantised into one or two ticks and
    // measures the tick, not the frame. The run total divided by the frames is
    // the honest number and is what the CPU share of a frame period is computed
    // from.
    double cpuUsPerFrame = 0.0;
    double runCpuSeconds = 0.0;
    std::size_t packedBytes = 0;
    std::size_t fixtureBytes = 0;
    std::size_t textureSourceBytes = 0;
    double textureUploadUs = 0.0;
    // Host copies per frame DERIVED from the code path, not measured: which
    // copies are being counted is stated in the baseline document.
    std::size_t derivedHostCopyBytesPerFrame = 0;
    std::size_t derivedHostCopyCountPerFrame = 0;
    bool outputPointerStable = true;
    bool paced = true;
    // A memcpy of one packed frame, measured on this host inside this arm, so the
    // readback's Map() stall can be separated from the host copy that shares the
    // same call: readbackUs spans CopyResource + Map + the row-wise memcpy +
    // Unmap, and only the memcpy share is knowable independently.
    double memcpyPackedFrameUs = 0.0;
    double mapStallUsDerived = 0.0;
    // This process's own ffmpeg.exe children's CPU, in CPU-ms per frame, measured
    // over the run. Zero for the in-process arms, which have no child.
    double ffmpegChildCpuMsPerFrame = 0.0;
    // The zero-copy arm: whether the encoder took the packed texture (rather than
    // refusing it and leaving the arm's frames unencoded) and whether the surface
    // the encoder read was byte-identical to the CPU kernel's output. The second is
    // the gate that proves the hand-off moved the RIGHT surface: an encoded byte
    // count alone cannot tell a texture the encoder read from one it ignored.
    // The transport gate: one hash and one byte count per encoded packet, so the
    // two transports can be compared frame by frame without keeping 600 packets of
    // coded data in the process this arm also measures RSS in. The count is carried
    // beside the hash so a truncated packet cannot collide with a short one.
    std::vector<std::uint64_t> packetHashes;
    std::vector<std::uint32_t> packetSizes;
    unsigned long long packedTextureHandoffs = 0;
    unsigned long long packedTextureHandoffRefusals = 0;
    // Frames the ownership rule blocked, recovered on the host path instead of dropped.
    int handoffFallbackFrames = 0;
    // The shipped [PipelineDiag] ingest fields, read out of the encoder's own sink at
    // the end of the arm: the surface path has to record them exactly as the
    // host-byte path does, or the live line prints ingestFrames=0 while frames encode.
    long long ingestBytes = -1;
    long long ingestFrames = -1;
    long long ingestSizeMismatches = -1;
    // Every frame's surface, re-mapped AFTER the encode returned and compared with
    // the CPU kernel: on in gate mode, where timing is not claimed.
    bool verifySurfaceAfterEncode = false;
    int surfaceCheckedFrames = 0;
    int surfaceCheckedMismatches = 0;
    int surfacePreCheckedFrames = 0;
    int surfacePreCheckMismatches = 0;
    int firstSurfaceMismatchFrame = -1;
    long long firstSurfaceMismatchByte = -1;
    std::size_t surfaceBytesAtMismatch = 0;
    std::size_t kernelBytesAtMismatch = 0;
    bool zeroCopy = false;
    bool acceptsPackedTexture = false;
    bool surfaceMatchesKernel = false;
    int surfaceMismatchBytes = -1;
    int packedTextureWidth = 0;
    int packedTextureHeight = 0;
    std::size_t peakRssBytes = 0;
    std::size_t steadyRssBytes = 0;
    double rssGrowthBytesPerMinute = 0.0;
    std::vector<std::size_t> rssSamples;
    std::uint64_t encodedBytes = 0;
    double elapsedSeconds = 0.0;
};

void printStage(const char *name, const StageSummary &summary) {
    std::cout << "\"" << name << "\":{"
              << "\"samples\":" << summary.samples << ","
              << "\"meanUs\":" << std::fixed << std::setprecision(1) << summary.meanUs << ","
              << "\"p50Us\":" << summary.p50Us << ","
              << "\"p95Us\":" << summary.p95Us << ","
              << "\"maxUs\":" << summary.maxUs << "}";
}

void printPackedResult(const PackedArmResult &r) {
    const StageSummary upload = summarize(r.uploadUs);
    const StageSummary dispatch = summarize(r.dispatchUs);
    const StageSummary readback = summarize(r.readbackUs);
    const StageSummary packTotal = summarize(r.packTotalUs);
    const StageSummary residual = summarize(r.packerResidualUs);
    const StageSummary encode = summarize(r.encodeUs);
    const StageSummary wall = summarize(r.frameWallUs);
    const double encodedFps = r.elapsedSeconds > 0.0
        ? static_cast<double>(r.encodeOkFrames) / r.elapsedSeconds
        : 0.0;
    const double encodedKbps = (r.elapsedSeconds > 0.0)
        ? (8.0 * static_cast<double>(r.encodedBytes) / 1000.0) / r.elapsedSeconds
        : 0.0;
    const double periodUs = r.fps > 0 ? 1e6 / static_cast<double>(r.fps) : 0.0;

    std::cout << "{"
              << "\"kind\":\"packed-arm\","
              << "\"arm\":\"" << r.arm << "\","
              << "\"packVariant\":\"" << r.packVariant << "\","
              << "\"codec\":\"" << r.codecName << "\","
              << "\"baseWidth\":" << r.baseWidth << ","
              << "\"baseHeight\":" << r.baseHeight << ","
              << "\"wireWidth\":" << r.wireWidth << ","
              << "\"wireHeight\":" << r.wireHeight << ","
              << "\"fps\":" << r.fps << ","
              << "\"bitrateKbps\":" << r.bitrateKbps << ","
              << "\"packerAvailable\":" << (r.packerAvailable ? "true" : "false") << ","
              << "\"initOk\":" << (r.initOk ? "true" : "false") << ","
              << "\"activeEncoder\":\"" << r.activeEncoder << "\","
              << "\"activeInputFormat\":\"" << r.activeInputFormat << "\","
              << "\"hardwareActive\":" << (r.hardwareActive ? "true" : "false") << ","
              << "\"framesAttempted\":" << r.framesAttempted << ","
              << "\"packOkFrames\":" << r.packOkFrames << ","
              << "\"encodeOkFrames\":" << r.encodeOkFrames << ","
              << "\"declareFailures\":" << r.declareFailures << ","
              << "\"dispatchResolved\":" << r.dispatchResolved << ","
              << "\"dispatchSkipped\":" << r.dispatchSkipped << ",";
    printStage("uploadUs", upload);
    std::cout << ",";
    printStage("dispatchUs", dispatch);
    std::cout << ",";
    printStage("readbackUs", readback);
    std::cout << ",";
    printStage("packTotalUs", packTotal);
    std::cout << ",";
    printStage("packerResidualUs", residual);
    std::cout << ",";
    printStage("encodeUs", encode);
    std::cout << ",";
    printStage("frameWallUs", wall);
    std::cout << ","
              << "\"cpuUsPerFrame\":" << std::fixed << std::setprecision(1)
              << r.cpuUsPerFrame << ","
              << "\"runCpuSeconds\":" << std::fixed << std::setprecision(2)
              << r.runCpuSeconds << ","
              << "\"framePeriodUs\":" << std::fixed << std::setprecision(1) << periodUs << ","
              << "\"paced\":" << (r.paced ? "true" : "false") << ","
              << "\"packTotalMsOfPeriod\":"
              << (periodUs > 0.0 ? packTotal.p50Us / periodUs : 0.0) << ","
              << "\"encodeMsOfPeriod\":"
              << (periodUs > 0.0 ? encode.p50Us / periodUs : 0.0) << ","
              << "\"dispatchMsOfPeriod\":"
              << (periodUs > 0.0 ? dispatch.p50Us / periodUs : 0.0) << ","
              << "\"readbackMsOfPeriod\":"
              << (periodUs > 0.0 ? readback.p50Us / periodUs : 0.0) << ","
              << "\"frameWallMsOfPeriod\":"
              << (periodUs > 0.0 ? wall.p50Us / periodUs : 0.0) << ","
              << "\"cpuFractionOfPeriod\":"
              << (periodUs > 0.0 ? r.cpuUsPerFrame / periodUs : 0.0) << ","
              << "\"memcpyPackedFrameUs\":" << std::fixed << std::setprecision(1)
              << r.memcpyPackedFrameUs << ","
              << "\"mapStallUsDerived\":" << std::fixed << std::setprecision(1)
              << r.mapStallUsDerived << ","
              << "\"mapStallMsOfPeriod\":"
              << (periodUs > 0.0 ? r.mapStallUsDerived / periodUs : 0.0) << ","
              << "\"ffmpegChildCpuMsPerFrame\":" << std::fixed << std::setprecision(2)
              << r.ffmpegChildCpuMsPerFrame << ","
              << "\"packedBytes\":" << r.packedBytes << ","
              << "\"fixtureBytes\":" << r.fixtureBytes << ","
              << "\"textureSourceBytes\":" << r.textureSourceBytes << ","
              << "\"textureUploadUs\":" << std::fixed << std::setprecision(1)
              << r.textureUploadUs << ","
              << "\"derivedHostCopyBytesPerFrame\":" << r.derivedHostCopyBytesPerFrame << ","
              << "\"derivedHostCopyCountPerFrame\":" << r.derivedHostCopyCountPerFrame << ","
              << "\"derivedHostCopyGigabytesPerSecond\":"
              << (periodUs > 0.0
                      ? static_cast<double>(r.derivedHostCopyBytesPerFrame) /
                            (periodUs * 1e-6) / 1e9
                      : 0.0)
              << ","
              << "\"outputPointerStable\":" << (r.outputPointerStable ? "true" : "false") << ","
              << "\"peakWorkingSetBytes\":" << r.peakRssBytes << ","
              << "\"steadyRssBytes\":" << r.steadyRssBytes << ","
              << "\"rssGrowthBytesPerMinute\":" << std::fixed << std::setprecision(0)
              << r.rssGrowthBytesPerMinute << ","
              << "\"rssSampleCount\":" << r.rssSamples.size() << ","
              << "\"rssSamples\":[";
    for (std::size_t i = 0; i < r.rssSamples.size(); ++i) {
        if (i != 0) {
            std::cout << ",";
        }
        std::cout << r.rssSamples[i];
    }
    std::cout << "],"
              << "\"zeroCopy\":" << (r.zeroCopy ? "true" : "false") << ","
              << "\"packedTextureHandoffs\":" << r.packedTextureHandoffs << ","
              << "\"packedTextureHandoffRefusals\":" << r.packedTextureHandoffRefusals << ","
              << "\"handoffFallbackFrames\":" << r.handoffFallbackFrames << ","
              << "\"ingestBytes\":" << r.ingestBytes << ","
              << "\"ingestFrames\":" << r.ingestFrames << ","
              << "\"ingestSizeMismatches\":" << r.ingestSizeMismatches << ","
              << "\"acceptsPackedTexture\":" << (r.acceptsPackedTexture ? "true" : "false") << ","
              << "\"surfaceMatchesKernel\":" << (r.surfaceMatchesKernel ? "true" : "false") << ","
              << "\"surfaceMismatchBytes\":" << r.surfaceMismatchBytes << ","
              << "\"packedTextureWidth\":" << r.packedTextureWidth << ","
              << "\"packedTextureHeight\":" << r.packedTextureHeight << ","
              << "\"elapsedSeconds\":" << std::fixed << std::setprecision(2) << r.elapsedSeconds << ","
              << "\"encodedFps\":" << std::fixed << std::setprecision(2) << encodedFps << ","
              << "\"encodedKbps\":" << std::fixed << std::setprecision(1) << encodedKbps
              << "}" << std::endl;
}

// A memcpy at the two sizes this path moves, so the copy share of a candidate is
// a measured bandwidth rather than an assumption about one. Reported once per
// invocation, before any arm runs.
void printMemcpyBandwidth(std::size_t bytes, int iterations) {
    if (bytes == 0 || iterations <= 0) {
        return;
    }
    std::vector<std::uint8_t> source(bytes, 0x5A);
    std::vector<std::uint8_t> destination(bytes, 0);
    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(iterations));
    for (int i = 0; i < iterations; ++i) {
        const double start = steadyNowUs();
        std::memcpy(destination.data(), source.data(), bytes);
        samples.push_back(steadyNowUs() - start);
    }
    const StageSummary summary = summarize(samples);
    std::cout << "{\"kind\":\"memcpy-bandwidth\",\"bytes\":" << bytes
              << ",\"iterations\":" << iterations
              << ",\"p50Us\":" << std::fixed << std::setprecision(1) << summary.p50Us
              << ",\"meanUs\":" << summary.meanUs
              << ",\"gigabytesPerSecond\":"
              << (summary.p50Us > 0.0
                      ? (static_cast<double>(bytes) / summary.p50Us) / 1000.0
                      : 0.0)
              << "}" << std::endl;
}

PackedArmResult runPackedArm(PackVariant variant,
                             versus::video::VideoCodec codec,
                             int baseWidth,
                             int baseHeight,
                             int fps,
                             int frameCount,
                             int bitrateKbps,
                             bool paced,
                             bool verifyEveryFrame = false,
                             bool inProcessMf = false) {
    using versus::video::AlphaAssociation;
    using versus::video::AlphaPacking;
    using versus::video::CapturedFrame;
    using versus::video::GpuAlphaPacker;

    PackedArmResult result;
    result.packVariant = packVariantName(variant);
    result.codecName = codecName(codec);
    result.arm = std::string("pack=") + result.packVariant + ",encoder=" + result.codecName +
                 ",route=" + (inProcessMf ? "mf" : "auto");
    result.baseWidth = baseWidth;
    result.baseHeight = baseHeight;
    result.fps = fps;
    result.bitrateKbps = bitrateKbps;
    result.paced = paced;

    // Four fixtures, cycled: enough that the encoder is handed changing content
    // on every frame, and bounded so this process's own RSS is not dominated by
    // its fixture set.
    constexpr int kFixtureCount = 4;
    std::vector<std::vector<std::uint8_t>> fixtures;
    fixtures.reserve(kFixtureCount);
    for (int i = 0; i < kFixtureCount; ++i) {
        fixtures.push_back(makePackedFixture(baseWidth, baseHeight, i));
    }
    result.fixtureBytes = fixtures.front().size() * static_cast<std::size_t>(kFixtureCount);

    CapturedFrame frame;
    frame.width = baseWidth;
    frame.height = baseHeight;
    frame.stride = baseWidth * 4;
    frame.format = CapturedFrame::Format::BGRA;
    frame.data = fixtures.front();

    GpuAlphaPacker packer;
    result.packerAvailable = packer.available();
    if (isGpuPackVariant(variant) && !packer.available()) {
        std::cerr << "# no D3D11 device: the " << result.packVariant << " arm cannot run" << std::endl;
        return result;
    }
    result.zeroCopy = variant == PackVariant::GpuTextureZeroCopy;
    result.verifySurfaceAfterEncode = verifyEveryFrame && result.zeroCopy;

    // The Spout texture route, modelled: the fixture is uploaded ONCE into a
    // BGRA texture on the packer's own device, and every frame's pack samples it
    // where it lies, exactly as packScaledToNv12(texture,...) does for the
    // receiver-owned frame the Spout path hands it.
    Microsoft::WRL::ComPtr<ID3D11Texture2D> sourceTexture;
    if (variant == PackVariant::GpuTexture || variant == PackVariant::GpuTextureZeroCopy) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(baseWidth);
        desc.Height = static_cast<UINT>(baseHeight);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        const D3D11_SUBRESOURCE_DATA initial{fixtures.front().data(),
                                             static_cast<UINT>(baseWidth * 4),
                                             0};
        const double uploadStart = steadyNowUs();
        if (FAILED(packer.device()->CreateTexture2D(&desc, &initial, sourceTexture.GetAddressOf()))) {
            std::cerr << "# could not create the source texture: the gpu-texture arm cannot run"
                      << std::endl;
            sourceTexture.Reset();
            return result;
        }
        result.textureUploadUs = steadyNowUs() - uploadStart;
        result.textureSourceBytes = fixtures.front().size();
    }

    // The app's packed-path config, derived through the one function that applies
    // packing. The width is BASE here and doubled by primaryVideoEncoderConfig;
    // doubling it by hand would be the defect that function exists to prevent.
    versus::video::EncoderConfig base;
    base.codec = codec;
    base.preferredHardware = versus::video::HardwareEncoder::NVENC;
    base.forceFfmpegNvenc = false;
    base.enableAlpha = false;
    base.alphaPacking = AlphaPacking::SideBySideHorizontal;
    base.width = baseWidth;
    base.height = baseHeight;
    base.frameRate = fps;
    base.bitrate = bitrateKbps;
    base.minBitrate = std::max(250, bitrateKbps / 2);
    base.maxBitrate = std::max(base.bitrate, bitrateKbps + 4000);
    base.gopSize = std::max(1, fps);
    base.bFrames = 0;
    base.lowLatency = true;
    versus::video::EncoderConfig config = versus::video::primaryVideoEncoderConfig(base);
    // The harness selects the route itself; the derivation states the shipping default.
    config.preferInProcessMf = inProcessMf;
    result.wireWidth = config.width;
    result.wireHeight = config.height;
    result.packedBytes = versus::video::nv12FrameBytes(config.width, config.height);

    versus::video::VideoEncoder encoder;
    versus::diag::PipelineDiag armDiag;
    armDiag.setReportIntervalUs(0);
    encoder.setPipelineDiag(&armDiag);
    // The zero-copy arm runs the encoder on the PACKER's device: a DXGI surface
    // buffer is only usable by the device its manager holds, so this is the
    // precondition of the hand-off and nothing else about the encoder changes.
    if (result.zeroCopy) {
        encoder.adoptD3D11Device(packer.device());
    }
    if (!encoder.initialize(config)) {
        std::cerr << "# encoder did not initialise for " << result.arm << std::endl;
        return result;
    }
    result.initOk = true;
    result.activeEncoder = encoder.activeEncoderName();
    result.activeInputFormat = encoder.activeInputFormatName();
    result.hardwareActive = encoder.isHardwareEncoderActive();
    result.acceptsPackedTexture = encoder.acceptsPackedNv12Texture(config.width, config.height);
    result.fallbackReason = encoder.encoderFallbackReason();
    result.zeroCopyActive = encoder.zeroCopyActive();
    // The route that was actually taken, not the one requested: a child run gets
    // here with the flag off, and H.264 auto is in-process either way.
    const bool externalChildForLabel = result.activeEncoder.rfind("FFmpeg", 0) == 0;
    result.arm = std::string("pack=") + result.packVariant + ",encoder=" + result.codecName +
                 ",route=" + (externalChildForLabel ? "child" : "mf");

    // The frame the encoder is handed, reused every frame exactly as
    // packedFrame_ is in the app: a per-frame allocation here would be this
    // harness's, not the product's.
    CapturedFrame packedFrame;
    packedFrame.format = CapturedFrame::Format::NV12;
    const std::uint8_t *firstOutputPointer = nullptr;

    // Host copies per frame, DERIVED from the code path each variant takes (the
    // baseline document states which copies these are):
    //   gpu-bytes   : source upload + readback map copy + stagingFrame_ assign +
    //                 nv12Out assign + encoder out=input.data + MF sample memcpy
    //   gpu-texture : the same host copies without the source upload
    //   cpu         : pack writes the caller's buffer directly, then the two
    //                 encoder-side copies
    switch (variant) {
        case PackVariant::GpuBytes:
            result.derivedHostCopyCountPerFrame = 6;
            result.derivedHostCopyBytesPerFrame =
                static_cast<std::size_t>(baseWidth) * static_cast<std::size_t>(baseHeight) * 4u +
                result.packedBytes * 5u;
            break;
        case PackVariant::GpuTexture:
            result.derivedHostCopyCountPerFrame = 5;
            result.derivedHostCopyBytesPerFrame = result.packedBytes * 5u;
            break;
        case PackVariant::GpuTextureZeroCopy:
            // The whole point: the readback's map copy, the two packer-side
            // assignments and the encoder's ingest copy are all gone, because the
            // surface never leaves the GPU. The external-FFmpeg ingest is the one
            // host copy this design still has and this arm does not run it.
            result.derivedHostCopyCountPerFrame = 0;
            result.derivedHostCopyBytesPerFrame = 0;
            break;
        case PackVariant::Cpu:
        default:
            result.derivedHostCopyCountPerFrame = 2;
            result.derivedHostCopyBytesPerFrame = result.packedBytes * 2u;
            break;
    }

    // The host copy that shares readbackOutput()'s call with the Map: one
    // packed-frame memcpy, measured here so the Map stall can be separated from
    // it rather than assumed to be either zero or dominant.
    {
        std::vector<double> copySamples;
        constexpr int kCopyIterations = 60;
        std::vector<std::uint8_t> copySource(result.packedBytes, 0x33);
        std::vector<std::uint8_t> copyDestination(result.packedBytes, 0);
        copySamples.reserve(kCopyIterations);
        for (int i = 0; i < kCopyIterations; ++i) {
            const double start = steadyNowUs();
            std::memcpy(copyDestination.data(), copySource.data(), result.packedBytes);
            copySamples.push_back(steadyNowUs() - start);
        }
        result.memcpyPackedFrameUs = summarize(copySamples).p50Us;
    }

    // The external FFmpeg encoder is a child process, so its own CPU is not in
    // GetProcessTimes for this one. Sampled only when this arm actually runs one.
    const bool externalChild =
        result.activeEncoder.find("FFmpeg") != std::string::npos;
    ProcessSampler sampler;
    sampler.start(externalChild);

    const auto frameInterval =
        std::chrono::duration<double>(1.0 / static_cast<double>(std::max(1, fps)));
    auto nextFrameTime = Clock::now();
    const auto runStart = Clock::now();
    const double cpuAtRunStart = processCpuSeconds();
    result.uploadUs.reserve(static_cast<std::size_t>(frameCount));
    result.dispatchUs.reserve(static_cast<std::size_t>(frameCount));
    result.readbackUs.reserve(static_cast<std::size_t>(frameCount));
    result.packTotalUs.reserve(static_cast<std::size_t>(frameCount));
    result.packerResidualUs.reserve(static_cast<std::size_t>(frameCount));
    result.encodeUs.reserve(static_cast<std::size_t>(frameCount));
    result.frameWallUs.reserve(static_cast<std::size_t>(frameCount));

    for (int i = 0; i < frameCount; ++i) {
        frame.data = fixtures[static_cast<std::size_t>(i) % fixtures.size()];
        frame.timestamp = static_cast<std::int64_t>(300000000LL) +
                          static_cast<std::int64_t>(i) * (10000000LL / std::max(1, fps));

        const double frameWallStart = steadyNowUs();

        const double packStart = steadyNowUs();
        bool packed = false;
        switch (variant) {
            case PackVariant::GpuBytes:
                packed = packer.packToNv12(frame, AlphaAssociation::Straight, packedFrame.data);
                break;
            case PackVariant::GpuTexture:
                packed = packer.packScaledToNv12(sourceTexture.Get(),
                                                 baseWidth,
                                                 baseHeight,
                                                 baseWidth,
                                                 baseHeight,
                                                 AlphaAssociation::Straight,
                                                 packedFrame.data);
                break;
            case PackVariant::GpuTextureZeroCopy:
                // The same pack, stopping at the surface: no readback, no host
                // bytes, and the encoder is handed the texture below.
                packed = packer.packToPackedTexture(sourceTexture.Get(),
                                                    baseWidth,
                                                    baseHeight,
                                                    baseWidth,
                                                    baseHeight,
                                                    AlphaAssociation::Straight);
                break;
            case PackVariant::Cpu:
            default:
                packed = versus::video::fuseToPackedNv12(frame.data.data(),
                                                         frame.data.size(),
                                                         frame.width,
                                                         frame.height,
                                                         static_cast<std::size_t>(frame.stride),
                                                         AlphaAssociation::Straight,
                                                         packedFrame.data);
                break;
        }
        const double packTotal = steadyNowUs() - packStart;
        result.framesAttempted++;
        result.packTotalUs.push_back(packTotal);
        if (!packed) {
            continue;
        }
        result.packOkFrames++;

        if (isGpuPackVariant(variant)) {
            const double uploadUs = static_cast<double>(packer.lastUploadUs());
            const double readbackUs = static_cast<double>(packer.lastReadbackUs());
            const bool dispatchMeasured = packer.lastDispatchWasMeasured();
            const double dispatchUs = static_cast<double>(packer.lastDispatchUs());
            result.uploadUs.push_back(uploadUs);
            result.readbackUs.push_back(readbackUs);
            if (dispatchMeasured) {
                result.dispatchResolved++;
                result.dispatchUs.push_back(dispatchUs);
            } else {
                result.dispatchSkipped++;
            }
            // What readbackOutput() does not report: the two host copies inside
            // packPixels after it. See packerResidualUs' comment.
            result.packerResidualUs.push_back(packTotal - uploadUs - readbackUs -
                                              (dispatchMeasured ? dispatchUs : 0.0));
        }

        if (variant == PackVariant::GpuTextureZeroCopy) {
            // The surface the encoder is about to take, mapped and compared against
            // the CPU kernel's own output for THIS frame's fixture, once per run.
            // Encoding proves the transform accepted a sample; only this proves it
            // was handed the right pixels - a compensating pair of errors inside the
            // packer would encode a wrong picture with no error anywhere.
            if (i == 0) {
                // Read from the SURFACE, not from the config: these two fields are
                // meant to say what the packer produced, and a value copied from the
                // configuration would agree with itself no matter what the driver
                // allocated.
                D3D11_TEXTURE2D_DESC surfaceDesc{};
                if (packer.outputTexture() != nullptr) {
                    packer.outputTexture()->GetDesc(&surfaceDesc);
                }
                result.packedTextureWidth = static_cast<int>(surfaceDesc.Width);
                result.packedTextureHeight = static_cast<int>(surfaceDesc.Height);
                const std::vector<std::uint8_t> surface = packer.mapResourceForVerification();
                std::vector<std::uint8_t> fromKernel;
                const bool kernelOk = versus::video::fuseToPackedNv12(
                    frame.data.data(), frame.data.size(), frame.width, frame.height,
                    static_cast<std::size_t>(frame.stride), AlphaAssociation::Straight, fromKernel);
                int mismatches = (-1);
                if (kernelOk && surface.size() == fromKernel.size()) {
                    mismatches = 0;
                    for (std::size_t b = 0; b < surface.size(); ++b) {
                        if (surface[b] != fromKernel[b]) {
                            mismatches = static_cast<int>(b);
                            break;
                        }
                    }
                }
                result.surfaceMismatchBytes = mismatches;
                result.surfaceMatchesKernel = kernelOk && mismatches == 0;
                // The packer's own byte accounting must still describe the frame
                // the encoder's wire geometry owes it.
                if (packer.lastBytesOut() != result.packedBytes) {
                    std::cerr << "# packed texture byte count " << packer.lastBytesOut()
                              << " disagrees with the wire geometry's " << result.packedBytes
                              << std::endl;
                }
            }
            versus::video::EncodedPacket packet;
            double encodeUs = 0.0;
            bool encoded = false;
            const auto hostFallback = [&]() {
                // What VersusApp does for the same frame: pack it to host bytes - off
                // the hand-off pool - and encode it once.
                std::vector<std::uint8_t> packedBytes;
                bool packedOk = false;
                if (sourceTexture != nullptr) {
                    packedOk = packer.packScaledToNv12(sourceTexture.Get(), baseWidth, baseHeight,
                                                       baseWidth, baseHeight,
                                                       AlphaAssociation::Straight, packedBytes);
                } else {
                    packedOk = packer.packToNv12(frame, AlphaAssociation::Straight, packedBytes);
                }
                if (!packedOk) {
                    return false;
                }
                versus::video::CapturedFrame byteFrame;
                byteFrame.format = versus::video::CapturedFrame::Format::NV12;
                byteFrame.width = config.width;
                byteFrame.height = config.height;
                byteFrame.stride = config.width;
                byteFrame.data = std::move(packedBytes);
                byteFrame.timestamp = frame.timestamp;
                result.handoffFallbackFrames++;
                const double start = steadyNowUs();
                const bool ok = encoder.encodeWithSourceTimestamp(byteFrame, packet, frame.timestamp);
                encodeUs = steadyNowUs() - start;
                return ok;
            };
            if (!encoder.acceptsPackedNv12Texture(config.width, config.height)) {
                // The ownership rule is blocking the hand-off for this frame; the app
                // takes the host path here, and so does this arm.
                encoded = hostFallback();
            } else {
                const double encodeStart = steadyNowUs();
                encoded = encoder.encodePackedTextureWithSourceTimestamp(
                    packer.outputTexture(),
                    config.width,
                    config.height,
                    frame.timestamp,
                    packet,
                    frame.timestamp);
                encodeUs = steadyNowUs() - encodeStart;
                if (!encoded) {
                    // A refused or missed hand-off is recovered on the host path,
                    // exactly as the app's refusal fallback does it.
                    const auto kind = encoder.lastEncodeFailureKind();
                    if (kind == versus::video::EncodeFailureKind::Timeout ||
                        kind == versus::video::EncodeFailureKind::InvalidInput ||
                        kind == versus::video::EncodeFailureKind::Unsupported ||
                        kind == versus::video::EncodeFailureKind::Backpressure) {
                        encoded = hostFallback();
                    }
                }
            }
            result.encodeUs.push_back(encodeUs);
            if (encoded) {
                result.encodeOkFrames++;
                result.encodedBytes += packet.data.size();
            }
            if (verifyEveryFrame) {
                // AFTER the encode returned, on EVERY frame: the surface the transform
                // was just handed, mapped again and held to the CPU kernel. If the
                // transform had read it before the dispatch finished, or had read a
                // surface the packer then rewrote, this is where it shows.
                //
                // The same comparison is ALSO made before the hand-off, and both
                // counts are reported: a post-encode map runs while the transform may
                // still hold the surface, and CopyResource against a resource another
                // context is reading is not ordered. Separation is therefore what
                // tells a real content defect apart from a racing verification copy.
                {
                    const std::vector<std::uint8_t> surfaceBefore = packer.mapResourceForVerification();
                    std::vector<std::uint8_t> kernelBefore;
                    // The texture route samples a source texture uploaded ONCE, so the
                    // packed content is that fixture for every frame - the cycling
                    // `frame.data` is what the BYTE arms pack, not this one.
                    const std::vector<std::uint8_t> &packedSource = fixtures.front();
                    const bool kernelPreOk = versus::video::fuseToPackedNv12(
                        packedSource.data(), packedSource.size(), baseWidth, baseHeight,
                        static_cast<std::size_t>(baseWidth) * 4u, AlphaAssociation::Straight,
                        kernelBefore);
                    bool preEqual = kernelPreOk && !surfaceBefore.empty() &&
                                    surfaceBefore.size() == kernelBefore.size();
                    if (preEqual) {
                        for (std::size_t b = 0; b < surfaceBefore.size(); ++b) {
                            if (surfaceBefore[b] != kernelBefore[b]) {
                                preEqual = false;
                                break;
                            }
                        }
                    }
                    result.surfacePreCheckedFrames++;
                    if (!preEqual) {
                        result.surfacePreCheckMismatches++;
                        if (result.firstSurfaceMismatchFrame < 0) {
                            result.firstSurfaceMismatchFrame = i;
                            for (std::size_t b = 0; b < surfaceBefore.size(); ++b) {
                                if (surfaceBefore[b] != kernelBefore[b]) {
                                    result.firstSurfaceMismatchByte = static_cast<long long>(b);
                                    break;
                                }
                            }
                            result.surfaceBytesAtMismatch = surfaceBefore.size();
                            result.kernelBytesAtMismatch = kernelBefore.size();
                        }
                    }
                }
                const std::vector<std::uint8_t> surfaceAfter = packer.mapResourceForVerification();
                std::vector<std::uint8_t> kernelAfter;
                const std::vector<std::uint8_t> &packedSourceAfter = fixtures.front();
                const bool kernelOk = versus::video::fuseToPackedNv12(
                    packedSourceAfter.data(), packedSourceAfter.size(), baseWidth, baseHeight,
                    static_cast<std::size_t>(baseWidth) * 4u, AlphaAssociation::Straight,
                    kernelAfter);
                const std::size_t compareBytes =
                    std::min(surfaceAfter.size(), kernelAfter.size());
                bool equal = kernelOk && !surfaceAfter.empty() &&
                             surfaceAfter.size() == kernelAfter.size();
                if (equal) {
                    for (std::size_t b = 0; b < compareBytes; ++b) {
                        if (surfaceAfter[b] != kernelAfter[b]) {
                            equal = false;
                            break;
                        }
                    }
                }
                result.surfaceCheckedFrames++;
                if (!equal) {
                    result.surfaceCheckedMismatches++;
                }
            }
            if (encoded) {
                std::uint64_t hash = 1469598103934665603ull;
                for (std::uint8_t byte : packet.data) {
                    hash ^= byte;
                    hash *= 1099511628211ull;
                }
                result.packetHashes.push_back(hash);
                result.packetSizes.push_back(static_cast<std::uint32_t>(packet.data.size()));
            }
            result.frameWallUs.push_back(steadyNowUs() - frameWallStart);
            nextFrameTime += std::chrono::duration_cast<Clock::duration>(frameInterval);
            if (paced) {
                std::this_thread::sleep_until(nextFrameTime);
            }
            continue;
        }

        // The app's own declaration, called at the same point in the sequence.
        if (!versus::video::declarePackedFrameGeometry(packedFrame, baseWidth, baseHeight)) {
            result.declareFailures++;
            continue;
        }
        if (firstOutputPointer == nullptr) {
            firstOutputPointer = packedFrame.data.data();
        } else if (packedFrame.data.data() != firstOutputPointer) {
            // A moved buffer is a per-frame reallocation, which is exactly the
            // heap-churn question this arm is asked to answer.
            result.outputPointerStable = false;
        }

        versus::video::EncodedPacket packet;
        const double encodeStart = steadyNowUs();
        const bool encoded = encoder.encode(packedFrame, packet);
        const double encodeUs = steadyNowUs() - encodeStart;
        result.encodeUs.push_back(encodeUs);
        if (encoded) {
            result.encodeOkFrames++;
            result.encodedBytes += packet.data.size();
            std::uint64_t hash = 1469598103934665603ull;
            for (std::uint8_t byte : packet.data) {
                hash ^= byte;
                hash *= 1099511628211ull;
            }
            result.packetHashes.push_back(hash);
            result.packetSizes.push_back(static_cast<std::uint32_t>(packet.data.size()));
        }

        result.frameWallUs.push_back(steadyNowUs() - frameWallStart);

        nextFrameTime += std::chrono::duration_cast<Clock::duration>(frameInterval);
        if (paced) {
            std::this_thread::sleep_until(nextFrameTime);
        }
    }

    result.runCpuSeconds = std::max(0.0, processCpuSeconds() - cpuAtRunStart);
    result.cpuUsPerFrame = result.framesAttempted > 0
        ? result.runCpuSeconds * 1e6 / static_cast<double>(result.framesAttempted)
        : 0.0;

    // The encoder's ingest telemetry, as the shipped diag line would print it.
    {
        const std::string diagLine = armDiag.report();
        const auto field = [&diagLine](const std::string &key) -> long long {
            const std::size_t at = diagLine.find(" " + key + "=");
            if (at == std::string::npos) {
                return -1;
            }
            const std::size_t from = at + key.size() + 2;
            const std::size_t to = diagLine.find(' ', from);
            return std::stoll(diagLine.substr(from, to == std::string::npos ? to : to - from));
        };
        result.ingestBytes = field("ingestBytes");
        result.ingestFrames = field("ingestFrames");
        result.ingestSizeMismatches = field("ingestSizeMismatches");
    }
    // Read once the run is over: how often the hand-off was actually taken, and how
    // often the encoder refused it because the previous sample had not been released.
    result.packedTextureHandoffs = encoder.packedTextureHandoffs();
    result.packedTextureHandoffRefusals = encoder.packedTextureHandoffRefusals();
    result.elapsedSeconds = std::max(0.001, asSeconds(Clock::now() - runStart));
    sampler.stop();
    const std::vector<std::size_t> rssSamples = sampler.samples();
    result.rssSamples = rssSamples;
    result.steadyRssBytes = steadyStateRss(result.rssSamples);
    result.rssGrowthBytesPerMinute = rssGrowthBytesPerMinute(result.rssSamples);

    // The readback call is CopyResource + Map + a row-wise memcpy + Unmap, and
    // Map is where the encode thread waits for the GPU. readbackUs spans all of
    // it, so the stall is the part of it that one frame's host memcpy does not
    // explain - derived, and reported beside both numbers it is derived from.
    const StageSummary readbackSummary = summarize(result.readbackUs);
    result.mapStallUsDerived =
        std::max(0.0, readbackSummary.p50Us - result.memcpyPackedFrameUs);

    if (externalChild) {
        const std::vector<double> childCpu = sampler.childCpuSamples();
        if (childCpu.size() >= 2) {
            // The delta spans whole seconds of run between the first and last
            // sample, converted to frames by this run's own measured rate.
            const double childCpuSecondsDelta = childCpu.back() - childCpu.front();
            const double framesPerSecond =
                result.elapsedSeconds > 0.0
                    ? static_cast<double>(result.packOkFrames) / result.elapsedSeconds
                    : 0.0;
            const double framesInWindow =
                static_cast<double>(childCpu.size() - 1) * framesPerSecond;
            result.ffmpegChildCpuMsPerFrame = framesInWindow > 0.0
                ? childCpuSecondsDelta * 1000.0 / framesInWindow
                : 0.0;
        }
    }
    result.peakRssBytes = peakWorkingSetBytes();
    encoder.shutdown();
    return result;
}

}  // namespace

// Encoder-level quality harness: raw packed NV12 frames in, an elementary stream
// out - no packer and no transport. G1q uses it to compare the in-process MFT with
// the FFmpeg child on the same decoded capture frames, including the MFT's own
// quality/speed lever, which FFmpeg's *_mf wrapper does not expose.
namespace {

struct Nv12EncodeResult {
    bool initOk = false;
    bool dumpOk = false;
    bool complete = false;
    int framesEncoded = 0;
    int dumpFrames = 0;
    int keyframes = 0;
    std::size_t bytes = 0;
    double elapsedSeconds = 0.0;
    double encodeUsP50 = 0.0;
    double encodeUsP95 = 0.0;
    double achievedKbps = 0.0;
    std::string activeEncoder;
    std::string fallbackReason;
    std::string codecName;
    std::string route;
};

void writeIvfHeader(std::ostream &out, int width, int height, int fps, int frames) {
    const char signature[4] = {'D', 'K', 'I', 'F'};
    out.write(signature, 4);
    const std::uint16_t version = 0;
    const std::uint16_t headerSize = 32;
    out.write(reinterpret_cast<const char *>(&version), 2);
    out.write(reinterpret_cast<const char *>(&headerSize), 2);
    const char codec[4] = {'A', 'V', '0', '1'};
    out.write(codec, 4);
    const std::uint16_t w = static_cast<std::uint16_t>(width);
    const std::uint16_t h = static_cast<std::uint16_t>(height);
    out.write(reinterpret_cast<const char *>(&w), 2);
    out.write(reinterpret_cast<const char *>(&h), 2);
    const std::uint32_t rate = static_cast<std::uint32_t>(std::max(1, fps));
    const std::uint32_t scale = 1;
    const std::uint32_t count = static_cast<std::uint32_t>(std::max(0, frames));
    const std::uint32_t unused = 0;
    out.write(reinterpret_cast<const char *>(&rate), 4);
    out.write(reinterpret_cast<const char *>(&scale), 4);
    out.write(reinterpret_cast<const char *>(&count), 4);
    out.write(reinterpret_cast<const char *>(&unused), 4);
}

Nv12EncodeResult runNv12Encode(const std::string &rawPath,
                               const std::string &dumpPath,
                               versus::video::VideoCodec codec,
                               int baseWidth,
                               int baseHeight,
                               int fps,
                               int frameCount,
                               int bitrateKbps,
                               bool inProcessMf) {
    using namespace versus::video;

    Nv12EncodeResult result;
    result.codecName = codecName(codec);
    // Overridden from the active encoder after initialize(): the flag says what was
    // requested, not which route was taken (H.264 auto is in-process without it).
    result.route = inProcessMf ? "mf" : "child";
    if (codec == VideoCodec::VP9) {
        // The child VP9 encoder emits IVF, which this harness does not containerise;
        // a raw concatenation would not be a valid elementary stream.
        std::cerr << "# --encode-nv12 cannot dump VP9: the child emits IVF, not Annex-B"
                  << std::endl;
        return result;
    }

    EncoderConfig base;
    base.codec = codec;
    base.preferredHardware = HardwareEncoder::NVENC;
    base.forceFfmpegNvenc = false;
    base.enableAlpha = false;
    base.alphaPacking = AlphaPacking::SideBySideHorizontal;
    base.width = baseWidth;
    base.height = baseHeight;
    base.frameRate = fps;
    base.bitrate = bitrateKbps;
    base.minBitrate = std::max(250, bitrateKbps / 2);
    base.maxBitrate = std::max(bitrateKbps, bitrateKbps + 4000);
    base.gopSize = std::max(1, fps);
    base.bFrames = 0;
    base.lowLatency = true;
    EncoderConfig config = primaryVideoEncoderConfig(base);
    config.preferInProcessMf = inProcessMf;

    const std::size_t frameSize =
        static_cast<std::size_t>(config.width) * static_cast<std::size_t>(config.height) * 3u / 2u;
    std::ifstream raw(rawPath, std::ios::binary);
    if (!raw) {
        std::cerr << "# cannot open raw fixture " << rawPath << std::endl;
        return result;
    }
    raw.seekg(0, std::ios::end);
    const std::size_t fileBytes = static_cast<std::size_t>(raw.tellg());
    raw.seekg(0, std::ios::beg);
    const int available = static_cast<int>(fileBytes / frameSize);
    const int frames = std::min(frameCount, available);
    if (frames <= 0) {
        std::cerr << "# raw fixture " << rawPath << " holds no complete "
                  << config.width << "x" << config.height << " NV12 frame" << std::endl;
        return result;
    }

    std::ofstream dump(dumpPath, std::ios::binary);
    result.dumpOk = static_cast<bool>(dump);
    if (codec == VideoCodec::AV1) {
        writeIvfHeader(dump, config.width, config.height, fps, frames);
    }

    VideoEncoder encoder;
    if (!encoder.initialize(config)) {
        std::cerr << "# encoder did not initialise (codec=" << result.codecName
                  << " route=" << result.route << ")" << std::endl;
        return result;
    }
    result.initOk = true;
    result.activeEncoder = encoder.activeEncoderName();
    // The route that was actually taken, not the one requested. The child's
    // activeEncoderName begins with "FFmpeg"; the in-process MFT names the vendor.
    const bool externalChild = result.activeEncoder.rfind("FFmpeg", 0) == 0;
    result.route = externalChild ? "child" : "mf";
    result.fallbackReason = encoder.encoderFallbackReason();

    std::vector<std::uint8_t> bytes(frameSize);
    std::vector<double> encodeSamples;
    encodeSamples.reserve(static_cast<std::size_t>(frames));
    int framesWritten = 0;
    const auto writePacket = [&](const EncodedPacket &packet, int index) {
        ++framesWritten;
        result.bytes += packet.data.size();
        if (packet.isKeyframe) {
            ++result.keyframes;
        }
        if (codec == VideoCodec::AV1) {
            const std::uint32_t size = static_cast<std::uint32_t>(packet.data.size());
            const std::uint64_t pts = static_cast<std::uint64_t>(index);
            dump.write(reinterpret_cast<const char *>(&size), 4);
            dump.write(reinterpret_cast<const char *>(&pts), 8);
        }
        dump.write(reinterpret_cast<const char *>(packet.data.data()),
                   static_cast<std::streamsize>(packet.data.size()));
    };

    const auto start = Clock::now();
    for (int i = 0; i < frames; ++i) {
        raw.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(frameSize));
        if (raw.gcount() != static_cast<std::streamsize>(frameSize)) {
            break;
        }
        CapturedFrame frame;
        frame.format = CapturedFrame::Format::NV12;
        frame.width = config.width;
        frame.height = config.height;
        frame.stride = config.width;
        frame.data = bytes;
        frame.timestamp = static_cast<std::int64_t>(300000000LL) +
                          static_cast<std::int64_t>(i) * (10000000LL / std::max(1, fps));

        EncodedPacket packet;
        const double encodeStart = steadyNowUs();
        const bool ok = encoder.encode(frame, packet);
        encodeSamples.push_back(steadyNowUs() - encodeStart);
        if (!ok) {
            continue;
        }
        result.framesEncoded++;
        writePacket(packet, i);
    }
    // The child encoder is asynchronous: its last packets can still be held when
    // the input loop ends. Drain them so the dump and its declared count are
    // complete, and fail the run when they cannot be.
    for (int attempt = 0; attempt < 100 && framesWritten < frames; ++attempt) {
        for (const auto &held : encoder.takePendingPackets()) {
            writePacket(held, framesWritten);
            ++result.framesEncoded;
        }
        if (framesWritten < frames) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    result.dumpFrames = framesWritten;
    encoder.shutdown();

    if (codec == VideoCodec::AV1 && dump) {
        // The header was written before encoding; replace the intended count with
        // the one actually written, so the dump cannot declare frames it lacks.
        dump.seekp(24, std::ios::beg);
        const std::uint32_t declared = static_cast<std::uint32_t>(framesWritten);
        dump.write(reinterpret_cast<const char *>(&declared), 4);
    }
    dump.flush();
    if (!dump.good()) {
        // A failed write leaves the pre-encoding count in the header; that must not
        // be allowed to pass as a complete dump.
        std::cerr << "# dump write failed (codec=" << result.codecName
                  << " route=" << result.route << ")" << std::endl;
        result.dumpOk = false;
    }
    if (framesWritten != frames) {
        std::cerr << "# dump holds " << framesWritten << " of " << frames << " frames (codec="
                  << result.codecName << " route=" << result.route << ")" << std::endl;
        result.dumpOk = false;
    }
    result.complete = result.initOk && result.dumpOk;
    result.elapsedSeconds = std::max(0.001, asSeconds(Clock::now() - start));
    if (!encodeSamples.empty()) {
        result.encodeUsP50 = summarize(encodeSamples).p50Us;
        result.encodeUsP95 = summarize(encodeSamples).p95Us;
    }
    const double seconds = static_cast<double>(frames) / static_cast<double>(std::max(1, fps));
    result.achievedKbps = 8.0 * static_cast<double>(result.bytes) / 1000.0 / seconds;

    std::cout << "{\"kind\":\"nv12-encode\","
              << "\"codec\":\"" << result.codecName << "\","
              << "\"route\":\"" << result.route << "\","
              << "\"timing\":\"" << (externalChild ? "submit-only" : "full-encode") << "\","
              << "\"initOk\":" << (result.initOk ? "true" : "false") << ","
              << "\"dumpOk\":" << (result.dumpOk ? "true" : "false") << ","
              << "\"complete\":" << (result.complete ? "true" : "false") << ","
              << "\"frames\":" << result.framesEncoded << ","
              << "\"dumpFrames\":" << result.dumpFrames << ","
              << "\"keyframes\":" << result.keyframes << ","
              << "\"bytes\":" << result.bytes << ","
              << "\"achievedKbps\":" << std::fixed << std::setprecision(1)
              << result.achievedKbps << ","
              << "\"encodeUsP50\":" << std::setprecision(1) << result.encodeUsP50 << ","
              << "\"encodeUsP95\":" << std::setprecision(1) << result.encodeUsP95 << ","
              << "\"elapsedSeconds\":" << std::setprecision(2) << result.elapsedSeconds << ","
              << "\"activeEncoder\":\"" << result.activeEncoder << "\","
              << "\"fallbackReason\":\"" << result.fallbackReason << "\""
              << "}" << std::endl;
    return result;
}

}  // namespace

int main(int argc, char **argv) {
    int width = 1920;
    int height = 1080;
    int fps = 60;
    int frameCount = 600;
    int bitrateKbps = 12000;
    bool includeSoftware = false;
    int progressEvery = 0;
    bool reuseFrame = false;
    int precomputeFrames = 0;
    int bitrateUpdateFrame = 0;
    bool requireLivePts = false;
    bool alphaMask = false;
    versus::video::VideoCodec codec = versus::video::VideoCodec::H264;
    std::set<std::string> modeFilter;
    bool packedPath = false;
    // The transport gate: encode the same fixtures through the host-byte path and
    // through the surface path with identical settings and require identical coded
    // output, frame by frame, while re-mapping the surface after every encode.
    bool packGate = false;
    std::string packVariantFilter;
    bool paced = true;
    // Bench-only: route a non-H.264 codec through the in-process MF encoder instead
    // of the FFmpeg child, and optionally give the MFT a quality/speed hint. Both
    // stay off unless asked for; the shipping route is untouched.
    bool inProcessMf = false;
    // Test-only route-fallback exercises: force the in-process MFT attempt to
    // fail, and/or the child's vendor encoder to fail, then observe which stage
    // of Native -> FFmpeg(vendor) -> FFmpeg(software) actually produced frames.
    bool forceMfFailure = false;
    bool forceChildVendorFailure = false;
    bool forceUnaware = false;
    // Encoder-level quality harness (no packer, no transport): raw packed NV12
    // frames from a file, an elementary stream out.
    std::string encodeNv12Path;
    std::string dumpPath;

    // The [PipelineDiag] ingest fields are read back out of the encoder's sink at the
    // end of each arm (ingestFrames=, ingestBytes=). They are recorded only when
    // GAME_CAPTURE_PIPELINE_DIAG is set in the ENVIRONMENT BEFORE THIS PROCESS
    // STARTS: setting it from inside main() does not reach the diag on this build
    // (measured - the fields read -1 with it set in-process and populate when the
    // shell sets it), because the harness links the static CRT while Qt reads its
    // own copy of the environment. So a run started with the variable unset reports
    // -1, which the arm prints as "not measured" rather than as zero.
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.rfind("--width=", 0) == 0) {
            width = std::max(160, std::stoi(arg.substr(8)));
        } else if (arg.rfind("--height=", 0) == 0) {
            height = std::max(90, std::stoi(arg.substr(9)));
        } else if (arg.rfind("--fps=", 0) == 0) {
            fps = std::clamp(std::stoi(arg.substr(6)), 10, 120);
        } else if (arg.rfind("--frames=", 0) == 0) {
            frameCount = std::max(60, std::stoi(arg.substr(9)));
        } else if (arg.rfind("--bitrate-kbps=", 0) == 0) {
            bitrateKbps = std::max(250, std::stoi(arg.substr(15)));
        } else if (arg.rfind("--codec=", 0) == 0) {
            codec = parseCodec(arg.substr(8));
        } else if (arg == "--packed-path") {
            packedPath = true;
        } else if (arg == "--pack-gate") {
            packGate = true;
        } else if (arg == "--unpaced") {
            // No frame pacing: the pack+encode sequence runs back to back, which
            // is how a late pipeline behaves and what makes the readback's Map()
            // wait for the GPU instead of idling.
            paced = false;
        } else if (arg == "--in-process-mf") {
            inProcessMf = true;
        } else if (arg.rfind("--encode-nv12=", 0) == 0) {
            encodeNv12Path = arg.substr(std::string("--encode-nv12=").size());
        } else if (arg.rfind("--dump=", 0) == 0) {
            dumpPath = arg.substr(7);
        } else if (arg == "--force-mf-failure") {
            forceMfFailure = true;
        } else if (arg == "--force-child-vendor-failure") {
            forceChildVendorFailure = true;
        } else if (arg == "--force-unaware") {
            forceUnaware = true;
        } else if (arg.rfind("--pack=", 0) == 0) {
            packVariantFilter = lowerCopy(arg.substr(7));
        } else if (arg == "--alpha-mask") {
            alphaMask = true;
        } else if (arg == "--with-software") {
            includeSoftware = true;
        } else if (arg.rfind("--progress-every=", 0) == 0) {
            progressEvery = std::max(0, std::stoi(arg.substr(17)));
        } else if (arg.rfind("--mode=", 0) == 0) {
            std::string raw = arg.substr(7);
            size_t pos = 0;
            while (pos < raw.size()) {
                const size_t comma = raw.find(',', pos);
                const std::string token = raw.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                if (!token.empty()) {
                    modeFilter.insert(lowerCopy(token));
                }
                if (comma == std::string::npos) {
                    break;
                }
                pos = comma + 1;
            }
        } else if (arg == "--reuse-frame") {
            reuseFrame = true;
            precomputeFrames = 0;
        } else if (arg.rfind("--precompute-frames=", 0) == 0) {
            precomputeFrames = std::clamp(std::stoi(arg.substr(20)), 0, 120);
            if (precomputeFrames > 0) {
                reuseFrame = false;
            }
        } else if (arg.rfind("--bitrate-update-frame=", 0) == 0) {
            bitrateUpdateFrame = std::max(0, std::stoi(arg.substr(23)));
        } else if (arg == "--require-live-pts") {
            requireLivePts = true;
        }
    }

    if (forceMfFailure) {
        versus::video::VideoEncoder::testOnlyForceInProcessMfFailure(true);
    }
    if (forceChildVendorFailure) {
        versus::video::VideoEncoder::testOnlyForceExternalVendorFailure(true);
    }
    if (forceUnaware) {
        versus::video::VideoEncoder::testOnlyForceD3d11Unaware(true);
    }

    if (!encodeNv12Path.empty()) {
        if (dumpPath.empty()) {
            dumpPath = (codec == versus::video::VideoCodec::AV1) ? "nv12-encode.ivf"
                                                                 : "nv12-encode.es";
        }
        const Nv12EncodeResult result = runNv12Encode(encodeNv12Path, dumpPath, codec, width,
                                                      height, fps, frameCount, bitrateKbps,
                                                      inProcessMf);
        return result.complete ? 0 : 3;
    }

    std::vector<BenchMode> allModes = {
        {"nvenc-mf", versus::video::HardwareEncoder::NVENC, false},
        {"nvenc-ffmpeg", versus::video::HardwareEncoder::NVENC, true},
        {"qsv", versus::video::HardwareEncoder::QuickSync, false},
        {"amf", versus::video::HardwareEncoder::AMF, false},
    };
    if (includeSoftware) {
        allModes.push_back({"software", versus::video::HardwareEncoder::None, false});
    }

    std::vector<BenchMode> modes;
    for (const auto &mode : allModes) {
        if (modeFilter.empty() || modeFilter.count(lowerCopy(mode.name)) > 0) {
            modes.push_back(mode);
        }
    }

    if (packedPath) {
        // The packed-path baseline: the app's HQ sequence per frame, measured on
        // an idle host. Only the packs the app can take are offered, and each is
        // its own arm so a run-to-run spread is per arm.
        std::cout << "# bench_video_encoder packed-path"
                  << " base=" << width << "x" << height
                  << " wire=" << (width * 2) << "x" << height
                  << " fps=" << fps
                  << " frames=" << frameCount
                  << " bitrateKbps=" << bitrateKbps
                  << " codec=" << codecName(codec)
                  << " pack=" << (packVariantFilter.empty() ? "gpu-bytes,gpu-texture,texture-zerocopy,cpu"
                                                            : packVariantFilter)
                  << " route=" << (inProcessMf ? "mf" : "auto")
                  << " paced=" << (paced ? 1 : 0)
                  << std::endl;

        // The copy bandwidth the readback chain's cost is judged against, at the
        // two sizes this path moves: the packed NV12 frame and the base BGRA
        // source.
        printMemcpyBandwidth(versus::video::nv12FrameBytes(width * 2, height), 400);
        printMemcpyBandwidth(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u,
                             400);

        const std::vector<PackVariant> variants = {
            PackVariant::GpuBytes,
            PackVariant::GpuTexture,
            PackVariant::GpuTextureZeroCopy,
            PackVariant::Cpu,
        };
        if (packGate) {
            // One fixture, one config, two transports. The host-byte arm runs
            // first and its coded packets are the reference; the surface arm then
            // encodes the same frames and every packet must match byte for byte. A
            // transform that read a surface before the pack dispatch finished, or
            // read one the packer had already rewritten, cannot produce the same
            // H.264 as the path that fed it the same bytes through memory.
            const PackedArmResult reference =
                runPackedArm(PackVariant::GpuTexture, codec, width, height, fps, frameCount,
                             bitrateKbps, paced, false, inProcessMf);
            const PackedArmResult surface =
                runPackedArm(PackVariant::GpuTextureZeroCopy, codec, width, height, fps, frameCount,
                             bitrateKbps, paced, true, inProcessMf);
            int firstMismatch = -1;
            const std::size_t comparable =
                std::min(reference.packetHashes.size(), surface.packetHashes.size());
            for (std::size_t i = 0; i < comparable; ++i) {
                if (reference.packetHashes[i] != surface.packetHashes[i] ||
                    reference.packetSizes[i] != surface.packetSizes[i]) {
                    firstMismatch = static_cast<int>(i);
                    break;
                }
            }
            const bool codedBytesIdentical =
                firstMismatch < 0 &&
                reference.packetHashes.size() == surface.packetHashes.size() &&
                reference.encodedBytes == surface.encodedBytes &&
                reference.encodeOkFrames == surface.encodeOkFrames &&
                surface.surfaceCheckedMismatches == 0 &&
                surface.surfaceCheckedFrames == surface.encodeOkFrames;
            // The gate must prove the surface path was USED: identical output
            // through host bytes is not a zero-copy pass, and a way to disable the
            // hand-off (D3D11 awareness) must not pass green.
            const bool surfacePathUsed =
                surface.packedTextureHandoffs == surface.encodeOkFrames &&
                surface.packedTextureHandoffRefusals == 0 &&
                surface.handoffFallbackFrames == 0;
            const bool gatePassed = codedBytesIdentical && surfacePathUsed;
            std::cout << "{\"kind\":\"pack-gate\","
                      << "\"frames\":" << frameCount << ","
                      << "\"referenceArm\":\"" << reference.packVariant << "\","
                      << "\"surfaceArm\":\"" << surface.packVariant << "\","
                      << "\"referenceFrames\":" << reference.encodeOkFrames << ","
                      << "\"surfaceFrames\":" << surface.encodeOkFrames << ","
                      << "\"identicalCodedOutput\":" << (codedBytesIdentical ? "true" : "false") << ","
                      << "\"surfacePathUsed\":" << (surfacePathUsed ? "true" : "false") << ","
                      << "\"gatePassed\":" << (gatePassed ? "true" : "false") << ","
                      << "\"comparedPackets\":" << comparable << ","
                      << "\"firstMismatchFrame\":" << firstMismatch << ","
                      << "\"referenceBytes\":" << reference.encodedBytes << ","
                      << "\"surfaceBytes\":" << surface.encodedBytes << ","
                      << "\"surfaceCheckedFrames\":" << surface.surfaceCheckedFrames << ","
                      << "\"surfaceMismatches\":" << surface.surfaceCheckedMismatches << ","
                      << "\"surfacePreCheckedFrames\":" << surface.surfacePreCheckedFrames << ","
                      << "\"surfacePreCheckMismatches\":" << surface.surfacePreCheckMismatches << ","
                      << "\"firstSurfaceMismatchFrame\":" << surface.firstSurfaceMismatchFrame << ","
                      << "\"firstSurfaceMismatchByte\":" << surface.firstSurfaceMismatchByte << ","
                      << "\"surfaceBytesAtMismatch\":" << surface.surfaceBytesAtMismatch << ","
                      << "\"kernelBytesAtMismatch\":" << surface.kernelBytesAtMismatch << ","
                      << "\"surfaceHandoffs\":" << surface.packedTextureHandoffs << ","
                      << "\"surfaceHandoffRefusals\":" << surface.packedTextureHandoffRefusals << ","
                      << "\"surfaceFallbackFrames\":" << surface.handoffFallbackFrames << ","
                      << "\"fallbackReason\":\"" << surface.fallbackReason << "\","
                      << "\"zeroCopyActive\":" << (surface.zeroCopyActive ? "true" : "false")
                      << "}" << std::endl;
            return gatePassed ? 0 : 1;
        }

        int armsRun = 0;
        for (const auto &variant : variants) {
            const std::string name = packVariantName(variant);
            if (!packVariantFilter.empty() &&
                packVariantFilter.find(name) == std::string::npos) {
                continue;
            }
            const PackedArmResult result =
                runPackedArm(variant, codec, width, height, fps, frameCount, bitrateKbps, paced,
                             false, inProcessMf);
            printPackedResult(result);
            armsRun++;
        }

        if (armsRun == 0) {
            std::cerr << "No packed arms selected via --pack" << std::endl;
            return 2;
        }
        return 0;
    }

    std::cout << "# bench_video_encoder"
              << " width=" << width
              << " height=" << height
              << " fps=" << fps
              << " frames=" << frameCount
              << " bitrateKbps=" << bitrateKbps
              << " codec=" << codecName(codec)
              << " alphaMask=" << (alphaMask ? 1 : 0)
              << " frameSource=" << (reuseFrame ? "reuse" : (precomputeFrames > 0 ? "precompute" : "generated"));
    if (precomputeFrames > 0) {
        std::cout << " precomputeFrames=" << precomputeFrames;
    }
    if (!modeFilter.empty()) {
        std::cout << " modeFilter=";
        bool first = true;
        for (const auto &entry : modeFilter) {
            if (!first) {
                std::cout << ",";
            }
            std::cout << entry;
            first = false;
        }
    }
    std::cout
              << std::endl;

    if (modes.empty()) {
        std::cerr << "No modes selected via --mode" << std::endl;
        return 2;
    }

    bool livePtsFailure = false;
    for (const auto &mode : modes) {
        const BenchResult result = runBench(mode,
                                            width,
                                            height,
                                            fps,
                                            frameCount,
                                            bitrateKbps,
                                            progressEvery,
                                            reuseFrame,
                                            precomputeFrames,
                                            codec,
                                            alphaMask,
                                            bitrateUpdateFrame);
        printResult(result);
        if (requireLivePts
            && (!result.initOk || result.framesEncoded == 0 || result.timestampViolations != 0)) {
            livePtsFailure = true;
        }
    }

    return livePtsFailure ? 3 : 0;
}



