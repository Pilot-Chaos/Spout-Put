#pragma once

#include <cstddef>

// First-run defaults shared by the GUI, CLI, core and output workers.
// Saved profiles and explicit user settings take precedence.
//
// Fork divergence from upstream: this fork ships 1080p60 at a 12000 kbps
// ceiling because side-by-side alpha packing is the project's alpha path, and a
// 1920x1080 base is encoded as a 3840x1080 frame - colour in one half, alpha mask
// in the other - so the default has to carry a doubled pixel count. The packed
// bitrate guidance is 1.5x for that doubling, and packing uses hardware-
// encodable codecs (AV1 default, H.264 NVENC fallback) precisely to avoid the
// software VP9 dual-track path. Upstream v0.2.65 ships 1280x720 at 4000 here.
// Change these numbers, not the call sites: they are the single source of truth
// every consumer reads.
namespace versus::defaults {
inline constexpr int VideoWidth = 1920;
inline constexpr int VideoHeight = 1080;
inline constexpr int VideoFps = 60;
inline constexpr int VideoBitrateKbps = 12000;
inline constexpr int AudioBitrateKbps = 128;
// RTP codec fragment, not the complete encrypted IP packet. Leave room for
// RTP extensions, RTX and SRTP on ordinary IPv6/UDP paths.
inline constexpr std::size_t RtpVideoFragmentBytes = 1200;
} // namespace versus::defaults
