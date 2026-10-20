#pragma once

#include <cstddef>

// First-run defaults shared by the GUI, CLI, core and output workers.
// Saved profiles and explicit user settings take precedence.
//
// Fork divergence from upstream: this fork ships 1080p60 at a 12000 kbps
// ceiling because it targets VP9 alpha streaming, where every local release
// validation and document assumes those figures. Upstream v0.2.65 ships
// 1280x720 at 4000 here. Change these numbers, not the call sites: they are the
// single source of truth every consumer reads.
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
