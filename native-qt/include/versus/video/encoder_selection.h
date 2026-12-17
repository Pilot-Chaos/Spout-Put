#pragma once

#include <functional>
#include <string>
#include <vector>

#include "versus/video/video_encoder.h"

namespace versus::video::detail {

struct AdapterVendors {
    bool amd = false;
    bool nvidia = false;
    bool intel = false;
};

// Candidate vendor order for Auto non-H.264 selection. Emits present physical
// vendors in priority order (NVENC -> QuickSync -> AMF) followed by Software,
// or all four if no known vendor was detected (e.g. DXGI enumeration failed).
std::vector<HardwareEncoder> autoEncoderCandidateOrder(const AdapterVendors &vendors);

// Hardware vendor order for H.264 Auto FFmpeg child fallback after in-process
// hardware MFTs fail. Emits detected physical vendors (NVENC -> QuickSync -> AMF)
// and returns empty if none are detected so missing vendor runtimes are not probed.
std::vector<HardwareEncoder> autoH264HardwareChildOrder(const AdapterVendors &vendors);

// True when the config must start on the external FFmpeg child instead of
// trying an in-process Media Foundation transform first. Explicit AMD is in this
// set because FFmpeg exposes AMF on a host that registers no native AMD MFT.
bool requiresExternalFfmpeg(const EncoderConfig &config);

// True when a failed in-process Media Foundation attempt may fall through to
// the external FFmpeg child.
bool allowsExternalChildFallback(const EncoderConfig &config);

// True when the H.264 Auto path may fall back to the software FFmpeg child
// (libopenh264) after hardware MFTs, Auto FFmpeg hardware children, and
// software MFTs have failed.
bool allowsH264SoftwareChildFallback(const EncoderConfig &config);

// Codec-specific AMF FFmpeg arguments (without the shared input/output/rate-control prefix).
std::vector<std::string> amfEncoderArgs(VideoCodec codec);

// Priority tier for hardware MFTs in Auto mode (lower is preferred):
//   0: Vendor-named hardware MFT (NVIDIA/NVENC/GeForce, AMD/Radeon/AMF, Intel/Quick Sync/QSV)
//   1: Generic DX12 hardware MFT (e.g. "Microsoft AVC DX12 Encoder", "Microsoft HEVC DX12 Encoder")
//   2: Unbranded/generic MFT (e.g. "H264 Encoder MFT", "HEVCVideoExtensionEncoder")
int autoHardwareMftPriority(const std::string &encoderName);

enum class AsyncShutdownQuery {
    NotInitiated,
    Initiated,
    Completed,
    Unavailable
};

struct MftActivationShutdownOps {
    // Calls IMFActivate::ShutdownObject(); returns true on SUCCEEDED(hr).
    std::function<bool()> shutdownObject;
    // True when an async transform's IMFShutdown interface is held for completion verification.
    bool hasAsyncShutdown = false;
    // Queries IMFShutdown::GetShutdownStatus on the held transform.
    std::function<AsyncShutdownQuery()> queryShutdownStatus;
    // Calls IMFShutdown::Shutdown() directly (fallback only if ShutdownObject did not initiate shutdown).
    std::function<bool()> shutdownDirect;
    // Waits boundedly for IMFShutdown::GetShutdownStatus to report Completed.
    std::function<void()> waitForShutdownCompletion;
};

// Shuts down an activated Media Foundation transform without double-calling
// IMFShutdown::Shutdown(). Standard Windows CMFTActivate::ShutdownObject()
// calls IMFShutdown::Shutdown() internally and returns E_FAIL (0x80004005) on
// AMD MFTs (AMDav1Encoder, AMDh265Encoder) if Shutdown() was already called.
bool shutdownMftActivation(const MftActivationShutdownOps &ops);

}  // namespace versus::video::detail
