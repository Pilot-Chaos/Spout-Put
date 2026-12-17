#include "versus/diagnostics/codec_probe.h"

#include "versus/video/window_capture.h"
#include "versus/video/video_encoder.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <d3d11_4.h>
#include <mfapi.h>
#include <wrl/client.h>
#endif

#if defined(VERSUS_HAVE_RECEIVER_DECODER)
#include "versus/receiver/video_decoder.h"
#endif

#include <mbedtls/sha256.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace versus::diag {

constexpr int kEncodeProbeWidth = 640;
constexpr int kEncodeProbeHeight = 360;

namespace {

constexpr int kDecodeProbeWidth = 160;
constexpr int kDecodeProbeHeight = 128;

// Verified single-frame keyframes: H.264 Annex-B and AV1 OBU at 160x128, HEVC Annex-B at
// 320x180 (the HEVC branch below sizes the decoder to match).
static constexpr uint8_t kProbeH264Frame[] = {
    0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x14, 0x8c, 0x68, 0x28, 0x44, 0xc0, 0x40, 0x78,
    0x44, 0x23, 0x50, 0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x3c, 0x80, 0x00, 0x00, 0x00, 0x01,
    0x65, 0xb8, 0x00, 0x04, 0x09, 0xe4, 0xc5, 0x00, 0x01, 0x19, 0xf9, 0x39, 0x39, 0x39, 0x39,
    0x39, 0x39, 0x39, 0x39, 0x3a, 0xeb, 0xae, 0xba, 0xeb, 0xae, 0xba, 0xeb, 0xae, 0xba, 0xeb,
    0xae, 0xba, 0xeb, 0xae, 0xba, 0xeb, 0xae, 0xba, 0xeb, 0xae, 0xba, 0xeb, 0xae, 0xba, 0xeb,
    0xae, 0xba, 0xeb, 0xae, 0xba, 0xeb, 0xae, 0xba, 0xeb, 0xae, 0xba, 0xeb, 0xae, 0xba, 0xeb,
    0xae, 0xba, 0xeb, 0xae, 0xba, 0x92, 0xba, 0xeb, 0xae, 0xba, 0xeb, 0xae, 0xbc};

static constexpr uint8_t kProbeH265Frame[] = {
    0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03,
    0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x5a, 0x99, 0xc0, 0x90, 0x00, 0x00,
    0x00, 0x01, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03,
    0x00, 0x00, 0x03, 0x00, 0x5a, 0xa0, 0x0a, 0x08, 0x0c, 0x1f, 0x3e, 0x59, 0x9d, 0x29, 0x08,
    0x46, 0x46, 0xfd, 0x43, 0x01, 0x01, 0x00, 0x00, 0x03, 0x00, 0x01, 0x00, 0x00, 0x03, 0x00,
    0x1e, 0x60, 0x05, 0xde, 0x51, 0x00, 0x00, 0x92, 0x7c, 0x00, 0x00, 0x3d, 0x09, 0x01, 0x00,
    0x00, 0x00, 0x01, 0x44, 0x01, 0xc1, 0xa5, 0x7c, 0x0c, 0xc9, 0x00, 0x00, 0x00, 0x01, 0x4e,
    0x01, 0x01, 0x03, 0x00, 0x00, 0x0a, 0x80, 0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xaf, 0x0e,
    0xe0, 0x5e, 0x2d, 0xad, 0x8f, 0xf0, 0xf5, 0x22, 0x83, 0x70, 0xb7, 0x90, 0xc0, 0xf5, 0x68,
    0x6d, 0x0a, 0xee, 0x45, 0xe7, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
    0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x02, 0x02};

static constexpr uint8_t kProbeAv1Frame[] = {
    0x12, 0x00, 0x0a, 0x0b, 0x00, 0x00, 0x00, 0xf9, 0xde, 0x7d, 0xfc, 0x02, 0x19, 0x80, 0x40,
    0x32, 0x1c, 0x10, 0x01, 0x03, 0x41, 0x00, 0x82, 0x08, 0x20, 0x40, 0x00, 0x40, 0x08, 0x01,
    0x20, 0x18, 0x20, 0x08, 0x55, 0x4a, 0x6f, 0x0d, 0xe7, 0xf9, 0x98, 0x10, 0x4a, 0xf0, 0x80};

std::string sha256HexString(const std::string &input)
{
    unsigned char hash[32] = {};
    mbedtls_sha256(reinterpret_cast<const unsigned char *>(input.data()), input.size(), hash, 0);
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (unsigned char byte : hash) {
        out << std::setw(2) << static_cast<int>(byte);
    }
    return out.str();
}

std::string defaultUtcNowIso()
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t raw = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
#if defined(_WIN32)
    gmtime_s(&utc, &raw);
#else
    gmtime_r(&raw, &utc);
#endif
    char buf[32] = {};
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(buf);
}

std::optional<versus::video::VideoCodec> toEncoderCodec(const std::string &codec)
{
    if (codec == "H264") {
        return versus::video::VideoCodec::H264;
    }
    if (codec == "H265") {
        return versus::video::VideoCodec::H265;
    }
    if (codec == "AV1") {
        return versus::video::VideoCodec::AV1;
    }
    return std::nullopt;
}

void probeHardwareEncode(
#if defined(_WIN32)
    ID3D11Device *device,
#else
    void *device,
#endif
    const std::string &codec,
    CodecProbeEntry *entry)
{
    const auto encCodec = toEncoderCodec(codec);
    if (!encCodec.has_value()) {
        entry->hwEncode = false;
        entry->encodeBackend = "Unsupported";
        entry->encodeNote = "unknown codec";
        return;
    }

    versus::video::CapturedFrame frame;
    frame.width = kEncodeProbeWidth;
    frame.height = kEncodeProbeHeight;
    frame.stride = kEncodeProbeWidth * 4;
    frame.format = versus::video::CapturedFrame::Format::BGRA;
    frame.timestampIsSteadyClock = true;
    frame.data.assign(static_cast<size_t>(frame.stride * frame.height), 0x40);

    std::string lastNote;
    std::string lastBackend;
    // Probe the shipping Auto route first (in-process zero-copy MF hardware MFTs such as
    // AMDh264Encoder/AMDh265Encoder or NVENC MFTs, with FFmpeg hardware fallbacks), then explicit
    // per-vendor routes. Software-only outputs are rejected below so only hardware encodes pass.
    const std::vector<versus::video::EncoderConfig> probeConfigs = {
        codecProbeAutoEncoderConfig(*encCodec),
        codecProbeEncoderConfig(*encCodec, versus::video::HardwareEncoder::NVENC),
        codecProbeEncoderConfig(*encCodec, versus::video::HardwareEncoder::QuickSync),
        codecProbeEncoderConfig(*encCodec, versus::video::HardwareEncoder::AMF),
    };
    for (const versus::video::EncoderConfig &config : probeConfigs) {

        versus::video::VideoEncoder encoder;
#if defined(_WIN32)
        if (device != nullptr) {
            encoder.adoptD3D11Device(device);
        }
#else
        (void)device;
#endif
        if (!encoder.initialize(config)) {
            if (lastNote.empty() && !encoder.encoderFallbackReason().empty()) {
                lastNote = encoder.encoderFallbackReason();
            }
            continue;
        }
        const bool hardwareActive = encoder.isHardwareEncoderActive();
        const std::string backendName = encoder.activeEncoderName();
        if (!hardwareActive) {
            encoder.shutdown();
            if (lastBackend.empty()) {
                lastBackend = backendName.empty() ? "Software only" : backendName;
            }
            lastNote = "only software encoding available (not hardware-accelerated)";
            continue;
        }
        bool producedPacket = false;
        for (int i = 0; i < 6; ++i) {
            frame.timestamp = static_cast<int64_t>(i + 1) * 333333LL;
            frame.captureEntryTimestamp = frame.timestamp;
            versus::video::EncodedPacket packet;
            if (encoder.encode(frame, packet)) {
                if (!packet.data.empty()) {
                    producedPacket = true;
                    break;
                }
                const auto pending = encoder.takePendingPackets();
                for (const auto &p : pending) {
                    if (!p.data.empty()) {
                        producedPacket = true;
                        break;
                    }
                }
                if (producedPacket) {
                    break;
                }
            }
        }
        encoder.shutdown();
        if (producedPacket) {
            entry->hwEncode = true;
            entry->encodeBackend = backendName.empty() ? "Hardware" : backendName;
            return;
        }
        lastBackend = backendName;
        lastNote = "hardware encoder initialized but produced no output packet";
    }

    entry->hwEncode = false;
    entry->encodeBackend = lastBackend.empty() ? "None" : lastBackend;
    entry->encodeNote = lastNote.empty() ? "no hardware encoder initialized" : lastNote;
}

void probeHardwareDecode(
#if defined(_WIN32)
    ID3D11Device *device,
#else
    void *device,
#endif
    const std::string &codec,
    CodecProbeEntry *entry)
{
#if !defined(_WIN32) || !defined(VERSUS_HAVE_RECEIVER_DECODER)
    (void)device;
    (void)codec;
    entry->hwDecode = false;
    entry->decodeBackend = "Unavailable";
    entry->decodeNote = "hardware decoder component not built";
#else
    if (device == nullptr) {
        entry->hwDecode = false;
        entry->decodeBackend = "None";
        entry->decodeNote = "D3D11 hardware device creation failed";
        return;
    }

    versus::receiver::VideoCodec decCodec = versus::receiver::VideoCodec::H264;
    const uint8_t *payload = nullptr;
    size_t payloadSize = 0;
    int probeWidth = kDecodeProbeWidth;
    int probeHeight = kDecodeProbeHeight;
    if (codec == "H264") {
        decCodec = versus::receiver::VideoCodec::H264;
        payload = kProbeH264Frame;
        payloadSize = sizeof(kProbeH264Frame);
    } else if (codec == "H265") {
        decCodec = versus::receiver::VideoCodec::H265;
        payload = kProbeH265Frame;
        payloadSize = sizeof(kProbeH265Frame);
        probeWidth = 320;
        probeHeight = 180;
    } else if (codec == "AV1") {
        decCodec = versus::receiver::VideoCodec::AV1;
        payload = kProbeAv1Frame;
        payloadSize = sizeof(kProbeAv1Frame);
    } else {
        entry->hwDecode = false;
        entry->decodeBackend = "Unsupported";
        entry->decodeNote = "unknown codec";
        return;
    }

    auto tryBackend = [&](versus::receiver::DecoderBackend preferred, std::string *reasonOut) -> bool {
        std::string reason;
        versus::receiver::DecoderBackend chosen = preferred;
        auto decoder = versus::receiver::makeDecoder(device, decCodec, preferred, &reason, &chosen);
        if (!decoder) {
            if (reasonOut) {
                *reasonOut = reason.empty() ? "unavailable" : reason;
            }
            return false;
        }
        if (!decoder->init(device, decCodec, probeWidth, probeHeight)) {
            if (reasonOut) {
                *reasonOut = decoder->lastError().empty() ? "decoder init failed" : decoder->lastError();
            }
            return false;
        }
        bool gotFrame = false;
        if (decoder->decode(payload, payloadSize, 0)) {
            if (decoder->take().has_value()) {
                gotFrame = true;
            } else {
                // Some MFTs / D3D11VA decoders require a duplicate access unit before draining
                // frame 0. Feed at most two retries with distinct timestamps.
                for (int i = 1; i <= 2 && !gotFrame; ++i) {
                    decoder->decode(payload, payloadSize, static_cast<int64_t>(i) * 33333LL);
                    if (decoder->take().has_value()) {
                        gotFrame = true;
                    }
                }
            }
        }
        if (!gotFrame && reasonOut) {
            *reasonOut = decoder->lastError().empty() ? "decoder produced no frame" : decoder->lastError();
        }
        return gotFrame;
    };

    std::string mfReason;
    if (tryBackend(versus::receiver::DecoderBackend::MediaFoundation, &mfReason)) {
        entry->hwDecode = true;
        entry->decodeBackend = "Media Foundation";
        entry->decodeNote.clear();
        return;
    }

    std::string ffReason;
    if (tryBackend(versus::receiver::DecoderBackend::Ffmpeg, &ffReason)) {
        entry->hwDecode = true;
        entry->decodeBackend = "FFmpeg D3D11VA";
        entry->decodeNote.clear();
        return;
    }

    entry->hwDecode = false;
    entry->decodeBackend = "None";
    std::string note;
    if (!mfReason.empty()) {
        note += "MF: " + mfReason;
    }
    if (!ffReason.empty()) {
        if (!note.empty()) {
            note += "; ";
        }
        note += "FFmpeg: " + ffReason;
    }
    entry->decodeNote = note.empty() ? "no hardware decoder succeeded" : note;
#endif
}

}  // namespace

video::EncoderConfig codecProbeAutoEncoderConfig(video::VideoCodec codec)
{
    video::EncoderConfig config = codecProbeEncoderConfig(codec, video::HardwareEncoder::NVENC);
    config.explicitEncoderSelection = false;
    config.preferInProcessMf = true;
    return config;
}

video::EncoderConfig codecProbeEncoderConfig(video::VideoCodec codec, video::HardwareEncoder vendor)
{
    video::EncoderConfig config;
    config.codec = codec;
    config.preferredHardware = vendor;
    config.explicitEncoderSelection = true;
    // Keep the native MFT route eligible so AV1/HEVC probe the in-process encoder first; the
    // explicit vendor still decides whether the FFmpeg child is the route (AMD) or the fallback.
    config.preferInProcessMf = true;
    config.width = kEncodeProbeWidth;
    config.height = kEncodeProbeHeight;
    config.frameRate = 30;
    config.bitrate = 1000;
    config.minBitrate = 500;
    config.maxBitrate = 1000;
    config.gopSize = 30;
    config.lowLatency = true;
    return config;
}

std::vector<std::string> CodecCompatibilityReport::allowedDecodeCodecs() const
{
    std::vector<std::string> allowed;
    if (!error.empty()) {
        return allowed;
    }
    for (const auto &entry : entries) {
        if (entry.hwDecode && !entry.codec.empty()) {
            allowed.push_back(entry.codec);
        }
    }
    return allowed;
}

std::string computeHardwareCodecFingerprint(const versus::receiver::HardwareCapabilities &caps)
{
    const std::string raw = caps.gpuVendor + "|" + caps.gpuDevice + "|" + caps.gpuDriver + "|" +
                            caps.osBuild + "|" + (caps.ffmpegPresent ? "ffmpeg=1" : "ffmpeg=0");
    return sha256HexString(raw);
}

std::string currentHardwareCodecFingerprint()
{
    return computeHardwareCodecFingerprint(versus::receiver::cachedHardwareCapabilities());
}

CodecCompatibilityReport runCodecCompatibilityProbeWith(const CodecProbeOps &ops)
{
    CodecCompatibilityReport report;
    report.checkedAtUtc = ops.utcNowIso ? ops.utcNowIso() : defaultUtcNowIso();

    try {
        const auto caps =
            ops.queryHardware ? ops.queryHardware() : versus::receiver::probeHardwareCapabilities();
        report.fingerprint = computeHardwareCodecFingerprint(caps);
        report.gpuVendor = caps.gpuVendor;
        report.gpuDevice = caps.gpuDevice;
        report.gpuDriver = caps.gpuDriver;
        report.osBuild = caps.osBuild;
        report.ffmpegPresent = caps.ffmpegPresent;
        report.error = caps.error;

        for (const char *codecName : {"H264", "H265", "AV1"}) {
            if (ops.probeCodec) {
                report.entries.push_back(ops.probeCodec(codecName));
            } else {
                CodecProbeEntry empty;
                empty.codec = codecName;
                report.entries.push_back(std::move(empty));
            }
        }
    } catch (const std::exception &ex) {
        report.error = std::string("codec probe exception: ") + ex.what();
    } catch (...) {
        report.error = "codec probe unknown exception";
    }
    return report;
}

CodecCompatibilityReport runCodecCompatibilityProbe()
{
#if defined(_WIN32)
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comOwned = SUCCEEDED(comHr);
    const HRESULT mfHr = MFStartup(MF_VERSION);
    const bool mfOwned = SUCCEEDED(mfHr);

    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    auto createProbeDevice = [&](UINT flags) {
        return D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                                 static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                 device.ReleaseAndGetAddressOf(), nullptr,
                                 context.ReleaseAndGetAddressOf());
    };
    if (FAILED(createProbeDevice(D3D11_CREATE_DEVICE_BGRA_SUPPORT |
                                 D3D11_CREATE_DEVICE_VIDEO_SUPPORT))) {
        (void)createProbeDevice(D3D11_CREATE_DEVICE_BGRA_SUPPORT);
    }
    if (device != nullptr) {
        Microsoft::WRL::ComPtr<ID3D11Multithread> multithread;
        if (SUCCEEDED(device.As(&multithread)) && multithread != nullptr) {
            multithread->SetMultithreadProtected(TRUE);
        }
    }
    ID3D11Device *rawDevice = device.Get();
#else
    void *rawDevice = nullptr;
#endif

    CodecProbeOps ops;
    ops.queryHardware = []() { return versus::receiver::probeHardwareCapabilities(); };
    ops.probeCodec = [rawDevice](const std::string &codec) {
        CodecProbeEntry entry;
        entry.codec = codec;
        probeHardwareEncode(rawDevice, codec, &entry);
        probeHardwareDecode(rawDevice, codec, &entry);
        return entry;
    };
    ops.utcNowIso = defaultUtcNowIso;

    auto report = runCodecCompatibilityProbeWith(ops);

#if defined(_WIN32)
    device.Reset();
    context.Reset();
    if (mfOwned) {
        MFShutdown();
    }
    if (comOwned) {
        CoUninitialize();
    }
#endif
    return report;
}

std::string encodeCodecCompatibilityReportJson(const CodecCompatibilityReport &report)
{
    nlohmann::json entries = nlohmann::json::array();
    for (const auto &entry : report.entries) {
        entries.push_back({
            {"codec", entry.codec},
            {"hwEncode", entry.hwEncode},
            {"encodeBackend", entry.encodeBackend},
            {"encodeNote", entry.encodeNote},
            {"hwDecode", entry.hwDecode},
            {"decodeBackend", entry.decodeBackend},
            {"decodeNote", entry.decodeNote},
        });
    }
    const nlohmann::json root = {
        {"fingerprint", report.fingerprint},
        {"gpuVendor", report.gpuVendor},
        {"gpuDevice", report.gpuDevice},
        {"gpuDriver", report.gpuDriver},
        {"osBuild", report.osBuild},
        {"ffmpegPresent", report.ffmpegPresent},
        {"checkedAtUtc", report.checkedAtUtc},
        {"error", report.error},
        {"entries", std::move(entries)},
    };
    return root.dump();
}

std::optional<CodecCompatibilityReport> decodeCodecCompatibilityReportJson(
    const std::string &jsonText, std::string *error)
{
    try {
        const auto root = nlohmann::json::parse(jsonText);
        if (!root.is_object()) {
            if (error) {
                *error = "codec compatibility JSON root must be an object";
            }
            return std::nullopt;
        }
        CodecCompatibilityReport report;
        report.fingerprint = root.value("fingerprint", std::string{});
        report.gpuVendor = root.value("gpuVendor", std::string{});
        report.gpuDevice = root.value("gpuDevice", std::string{});
        report.gpuDriver = root.value("gpuDriver", std::string{});
        report.osBuild = root.value("osBuild", std::string{});
        report.ffmpegPresent = root.value("ffmpegPresent", false);
        report.checkedAtUtc = root.value("checkedAtUtc", std::string{});
        report.error = root.value("error", std::string{});

        if (root.contains("entries")) {
            if (!root.at("entries").is_array()) {
                if (error) {
                    *error = "entries must be an array";
                }
                return std::nullopt;
            }
            for (const auto &item : root.at("entries")) {
                if (!item.is_object()) {
                    continue;
                }
                CodecProbeEntry entry;
                entry.codec = item.value("codec", std::string{});
                entry.hwEncode = item.value("hwEncode", false);
                entry.encodeBackend = item.value("encodeBackend", std::string{});
                entry.encodeNote = item.value("encodeNote", std::string{});
                entry.hwDecode = item.value("hwDecode", false);
                entry.decodeBackend = item.value("decodeBackend", std::string{});
                entry.decodeNote = item.value("decodeNote", std::string{});
                if (!entry.codec.empty()) {
                    report.entries.push_back(std::move(entry));
                }
            }
        }
        return report;
    } catch (const std::exception &ex) {
        if (error) {
            *error = ex.what();
        }
        return std::nullopt;
    }
}

int runCodecProbeCli(int argc, char *argv[])
{
    (void)argc;
    (void)argv;
    spdlog::set_level(spdlog::level::off);
    const auto report = runCodecCompatibilityProbe();
    std::cout << encodeCodecCompatibilityReportJson(report) << "\n" << std::flush;
    return std::cout.good() ? 0 : 1;
}

}  // namespace versus::diag
