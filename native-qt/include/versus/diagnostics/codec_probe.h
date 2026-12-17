#pragma once

#include "versus/receiver/receiver_diagnostics.h"
#include "versus/video/video_encoder.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace versus::diag {

struct CodecProbeEntry {
    std::string codec;  // "H264", "H265", "AV1"
    bool hwEncode = false;
    std::string encodeBackend;
    std::string encodeNote;
    bool hwDecode = false;
    std::string decodeBackend;
    std::string decodeNote;

    bool operator==(const CodecProbeEntry &) const = default;
};

struct CodecCompatibilityReport {
    std::string fingerprint;
    std::string gpuVendor;
    std::string gpuDevice;
    std::string gpuDriver;
    std::string osBuild;
    bool ffmpegPresent = false;
    std::string checkedAtUtc;
    std::vector<CodecProbeEntry> entries;
    std::string error;

    // Canonical codec names ("H264", "H265", "AV1") confirmed hardware-decodable.
    // Empty when unprobed, empty report, or report carries a top-level probe error.
    [[nodiscard]] std::vector<std::string> allowedDecodeCodecs() const;

    bool operator==(const CodecCompatibilityReport &) const = default;
};

// Pure SHA-256 fingerprint of hardware/driver/OS/FFmpeg identity.
// Changes whenever the GPU vendor/device/driver, Windows build, or staged FFmpeg changes.
[[nodiscard]] std::string computeHardwareCodecFingerprint(
    const versus::receiver::HardwareCapabilities &caps);

// Convenience wrapper that uses cachedHardwareCapabilities().
[[nodiscard]] std::string currentHardwareCodecFingerprint();

// Seams for testing without real GPU drivers.
struct CodecProbeOps {
    std::function<versus::receiver::HardwareCapabilities()> queryHardware;
    std::function<CodecProbeEntry(const std::string &codec)> probeCodec;
    std::function<std::string()> utcNowIso;
};

[[nodiscard]] CodecCompatibilityReport runCodecCompatibilityProbeWith(const CodecProbeOps &ops);

// The encoder configuration the hardware-encode probe builds for one vendor. Exposed so the
// explicit-selection route it exercises (in-process MFT vs. the FFmpeg child) can be pinned
// without a GPU; the probe itself calls this, so the test and the live probe cannot diverge.
[[nodiscard]] video::EncoderConfig codecProbeAutoEncoderConfig(video::VideoCodec codec);
[[nodiscard]] video::EncoderConfig codecProbeEncoderConfig(video::VideoCodec codec,
                                                          video::HardwareEncoder vendor);

// Runs a real independent hardware encode (strict hardware, no CPU fallback) and hardware decode
// (D3D11 Media Foundation first, FFmpeg D3D11VA second) probe for H.264, HEVC, and AV1.
// Safe to call in an isolated worker process; never throws.
[[nodiscard]] CodecCompatibilityReport runCodecCompatibilityProbe();

[[nodiscard]] std::string encodeCodecCompatibilityReportJson(const CodecCompatibilityReport &report);
[[nodiscard]] std::optional<CodecCompatibilityReport> decodeCodecCompatibilityReportJson(
    const std::string &jsonText, std::string *error = nullptr);

// Entrypoint for `spout-put.exe --codec-probe`: executes runCodecCompatibilityProbe(), writes a
// single-line JSON object to stdout, and exits 0 unless stdout write fails.
int runCodecProbeCli(int argc, char *argv[]);

}  // namespace versus::diag
