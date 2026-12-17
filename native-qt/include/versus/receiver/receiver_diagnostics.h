#pragma once

#include <functional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

// Receiver diagnostics for remote testers: what hardware this machine is, what a card is doing, and
// what the decoders can do. Everything here is additive to the spout-put-diagnostics-v1 document
// and nothing here may throw into the diagnostics path: a failed probe becomes a named field.
namespace versus::receiver {

struct ReceiverCardDiagnostics {
    int card = -1;
    std::string state;
    std::uint64_t pid = 0;
    std::string logPath;
    std::string url;  // the redacted URL, never a live password
    std::string senderName;
    std::string codec;
    std::string decoderBackend;
    int codedWidth = 0;
    int codedHeight = 0;
    int displayWidth = 0;
    int displayHeight = 0;
    double fps = 0.0;
    int bitrateKbps = 0;
    int bufferMs = 0;
    int lateDrops = 0;
    double decodeMs = 0.0;
    double avOffsetMs = 0.0;
    int reconnects = 0;
    std::string lastError;
};

struct HardwareCapabilities {
    std::string gpuVendor;
    std::string gpuDevice;
    std::string gpuDriver;
    std::string osBuild;
    std::string osVersion;
    // 1 = an MFT for that codec was found, 0 = none, -1 = the probe did not answer (an enumeration
    // failure, never a silent "this machine has no decoder").
    int mfH264 = -1;
    int mfHevc = -1;
    int mfAv1 = -1;
    // The same counts split by kind. A D3D11-aware hardware MFT can keep a 4K stream on the GPU and
    // a software one cannot, so the totals above are not enough to judge a machine by.
    int mfH264Hardware = -1;
    int mfH264Software = -1;
    int mfHevcHardware = -1;
    int mfHevcSoftware = -1;
    int mfAv1Hardware = -1;
    int mfAv1Software = -1;
    // The bundled FFmpeg DLLs are the source of the in-process decoders; presence is what this
    // machine can actually load at runtime, so it is reported as a file check and labelled so.
    bool ffmpegPresent = false;
    int ffmpegH264 = -1;
    int ffmpegHevc = -1;
    int ffmpegAv1 = -1;
    std::string error;  // named probe failure; empty when the probe completed
};

// The real probe. Never throws.
HardwareCapabilities probeHardwareCapabilities();

#if defined(_WIN32)
// UTF-16 to UTF-8, for text Win32 hands back as wchar_t (the DXGI adapter description). Exposed
// because it is the one place a non-ASCII character can be lost, and a test cannot otherwise feed a
// real Unicode adapter name into the probe.
std::string wideToUtf8(const wchar_t *text);
#endif

// Probed once per process and then reused: GET /diagnostics is polled, and the probe starts Media
// Foundation and enumerates decoder MFTs, which is far too expensive to repeat per request.
const HardwareCapabilities &cachedHardwareCapabilities();

nlohmann::json hardwareReportJson(const HardwareCapabilities &capabilities);

// Wraps a probe: a throwing probe yields a named "error" field and an otherwise complete shape, so
// one broken driver call cannot take the diagnostics document down. The seam exists for tests.
nlohmann::json hardwareReportFrom(const std::function<HardwareCapabilities()> &probe);
nlohmann::json hardwareReport();

// receive[]: one object per active card, every field always present (zeros and empty strings when
// unknown) so a consumer never has to guess whether a key exists.
nlohmann::json receiveDiagnosticsJson(const std::vector<ReceiverCardDiagnostics> &cards);

}  // namespace versus::receiver
