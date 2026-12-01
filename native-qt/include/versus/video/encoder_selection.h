#pragma once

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

// True when the config must start on the external FFmpeg child instead of
// trying an in-process Media Foundation transform first.
bool requiresExternalFfmpeg(const EncoderConfig &config);

// True when a failed in-process Media Foundation attempt may fall through to
// the external FFmpeg child.
bool allowsExternalChildFallback(const EncoderConfig &config);

// True when the H.264 Auto path may fall back to the software FFmpeg child
// (libopenh264) after hardware MFTs, Auto AMF, and software MFTs have failed.
bool allowsH264SoftwareChildFallback(const EncoderConfig &config);

// Codec-specific AMF FFmpeg arguments (without the shared input/output/rate-control prefix).
std::vector<std::string> amfEncoderArgs(VideoCodec codec);

}  // namespace versus::video::detail
