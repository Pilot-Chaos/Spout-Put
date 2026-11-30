<p align="center">
  <img src="native-qt/resources/spout-put.png" alt="Spout Put" width="96" height="96">
</p>

<h1 align="center">Spout Put</h1>

<p align="center">
  <strong>Stream transparent VTuber avatars, webcams, and screenshares directly into your collab partners' OBS—no green screens, no subscriptions, no heavy PC load.</strong>
</p>

<p align="center">
  <img src="https://img.shields.io/badge/platform-Windows%2010%20%2F%2011%20(64--bit)-0078D6?style=flat-square" alt="Windows 10/11 64-bit" height="20">
  <a href="https://obsproject.com/"><img src="https://img.shields.io/badge/OBS%20Studio-31%2B%20(33%2B%20HEVC)-302E31?style=flat-square" alt="OBS Studio 31+" height="20"></a>
  <a href="https://vdo.ninja/"><img src="https://img.shields.io/badge/powered%20by-VDO.Ninja-1B76FF?style=flat-square" alt="Powered by VDO.Ninja" height="20"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-AGPL--3.0-blue?style=flat-square" alt="AGPL-3.0 License" height="20"></a>
  <a href="https://ko-fi.com/pilot_chaos"><img src="https://img.shields.io/badge/Ko--fi-Support%20Spout%20Put-FF5E5B?style=flat-square&logo=ko-fi&logoColor=white" alt="Support Spout Put on Ko-fi" height="20"></a>
</p>

---

**Spout Put** is a free, open-source Windows app forked from [steveseguin/game-capture](https://github.com/steveseguin/game-capture) and powered by **VDO.Ninja**. Send clean, transparent avatars from **VTube Studio**, **Warudo**, **VSeeFace**, or **VNyan**—along with standard **webcams** and **art or game windows**—straight into a regular **OBS Browser Source**.
- This fork rewrites the capture-processing and encoding pipeline to use GPU acceleration wherever possible, reducing system resource usage.

- In a side-by-side 30-minute test, streaming the same 1080p60 transparent video source to the same OBS instance, Spout Put used about 75% less CPU time than the upstream game-capture project. Task Manager reported approximately 4.5 minutes of CPU time for Spout Put. The tests were started manually, so their start times may have differed slightly.

- Encoder fallbacks help keep streams running: the pipeline can fall back from hardware encoding to FFmpeg-based hardware encoding, then to software encoding, aiming to minimize dropped frames.

- Custom shaders handle source capture and Spout transparency packing across supported encoder types. A custom OBS shader filter enables low-resource transparency compositing on the receiving side.
  
https://github.com/user-attachments/assets/ddf04c5e-14fd-4adb-90f5-930a5236b853

---

## Why Spout Put?

- **No More Green Screens:** Hair wisps, soft glows, glasses, and blue or green outfits stay completely clean—no color spill, no halo edges, and no tweaking chroma-key sliders every time someone changes outfits.
- **Barely Touches Your PC:** Completely rebuilt video pipeline to run on your GPU so your game, tracking app, and OBS stay smooth—typically using **under 2% CPU** and **200 MB RAM**.
- **Easy on Everyone's GPU & VRAM:** Partners only decode a video feed instead of rendering multiple heavy Live2D or 3D models on their own PC. *(See [Spout Put vs. Game Capture & VTS Collab](https://spout-put.gitbook.io/spout-put-docs/docs/getting-started/why-spout-put) for a full comparison.)*
- **Full Quality, Zero Paywalls:** Pick your own resolution, FPS, and bitrate (AV1, H.264, or HEVC)—no Nitro limits or sudden quality drops mid-collab.
- **Built for Fast Collab Setup:**
  - **One-Click Presets:** Save your favorite collab groups and switch quality presets without overwriting anyone's room info.
  - **Stream-Safe Links:** Copy your share link before going live; once you hit **GO LIVE**, the URL hides automatically so you won't leak it on stream.
  - **Automatic OBS Setup:** Run [`setup-spout-put.lua`](receiver/obs/setup-spout-put.lua) in OBS, paste your partners' links, and it builds your whole transparent collab scene for you.
  - **Works for Mixed Groups:** Use it for 2D/3D VTubers, facecams, and drawing/game screenshares all in the same collab—even overseas with built-in smoothing for long-distance connections.

---

## Requirements

| | Requirement |
| --- | --- |
| **Sending** | Windows 10 or 11 (64-bit) |
| **Receiving** | OBS Studio 31+ (`33+` for HEVC) on Windows, macOS, or Linux<br>[obs-shaderfilter](https://obsproject.com/forum/resources/obs-shaderfilter.1736/) *(required only for transparent avatars)* |
| **Upload Bandwidth** | Scales per watching partner (e.g. `6,000 kbps × 3 partners = 18 Mbps` on top of your Twitch/YouTube stream). Plan ahead with the [Interactive Collab Calculators](https://pilot-chaos.github.io/Spout-Put/) and [GPU Capacity Matrix](https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/hardware-capacity-and-calculators). |

---

## Quick Start

> [!WARNING]
> **Unsigned Windows Releases:** Spout Put is an independent open-source project and does not currently have a paid code-signing certificate. Because `spout-put-setup.exe` and portable builds are **unsigned**, Windows SmartScreen (*"Windows protected your PC"*) may warn you on first launch. If you downloaded the release directly from this repository's Releases page, click **More info → Run anyway**—or you are always welcome to inspect the code and [build from source](#building-from-source--developer-docs).

1. **Download & Extract:** Grab the latest release from the [Releases page](https://github.com/Pilot-Chaos/Spout-Put/releases/latest) and unzip the release kit into a **permanent folder** (like `C:\SpoutPut\`—not `Downloads`, since OBS links to the shader file inside).
2. **Install:** Run `spout-put-setup.exe`. On receiving OBS PCs, install [obs-shaderfilter](https://obsproject.com/forum/resources/obs-shaderfilter.1736/) and restart OBS.
3. **Go Live:**
   - Pick `Spout2 (avatar apps)` with **Alpha Packing** set to **`Side-by-side horizontal`** (or `Camera / Webcam` / `Window` with **Alpha Packing** set to **`Off`**). Keep the legacy **Alpha** checkbox **unchecked**.
   - Enter a unique `Stream / URL` and `Password`, then match your group's resolution, FPS, bitrate, and codec.
   - Click **Copy Link** to send your URL to partners, then click **GO LIVE**.
4. **Add Partners in OBS:**
   - **Transparent avatars:** Load [`receiver/obs/setup-spout-put.lua`](receiver/obs/setup-spout-put.lua) in OBS under **Tools → Scripts**, paste each partner's link, and click **Add sources**.
   - **Webcams & screenshares:** Add a normal OBS **Browser Source** manually with **Shutdown source when not visible** checked.

---

## Documentation & Planning Tools

| Guide / Tool | What It Covers | Location |
| --- | --- | --- |
| **Full User Documentation** | Complete streamer & VTuber manual | [Public GitBook](https://spout-put.gitbook.io/spout-put-docs/docs) |
| **Installation, UI & Presets** | Setup, collapsible UI sections, saved presets & quality chips | [Installation, UI & Presets](https://spout-put.gitbook.io/spout-put-docs/docs/getting-started/installation-and-ui) |
| **Why Spout Put?** | Detailed comparison vs. upstream `game-capture` & VTube Studio VNet Collab | [Why Spout Put?](https://spout-put.gitbook.io/spout-put-docs/docs/getting-started/why-spout-put) |
| **Transparent Avatar Guide** | Spout2 (`VTube Studio`, `Warudo`, `VSeeFace`, `VNyan`) + OBS Lua script | [Transparent Avatar](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/transparent-avatar) |
| **Webcam & Screenshare Guides** | Non-transparent setup and multi-instance co-working shares | [Webcam](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/webcam) · [Screenshare](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/program-screenshare) |
| **External Output Destinations** | Streaming to WHIP, SRT, RTMP/RTMPS, RTSP, UDP/MPEG-TS, and RIST | [External Outputs](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/external-outputs) |
| **OBS Shader & Receiver Kit** | Manual OBS setup, shader options & receiver files | [Shader Reference](https://spout-put.gitbook.io/spout-put-docs/docs/obs-receiver-and-shader/shader-and-manual-setup) · [shader](receiver/sbs-alpha-unpack.shader) · [Lua script](receiver/obs/setup-spout-put.lua) |
| **Codecs, Defaults & Tuning** | AV1 / H.264 / HEVC tradeoffs, 30 vs. 60 fps, Mask Shoulder & long-haul pacing | [Codecs & Tuning](https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/codecs-bitrate-and-tuning) |
| **GPU Matrix & Calculators** | Stream limits by GPU, VRAM budgets & interactive browser collab planners | [GPU Matrix](https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/hardware-capacity-and-calculators) · [Calculators](https://pilot-chaos.github.io/Spout-Put/) ([Bandwidth](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) · [Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html)) |
| **Headless & CLI Operations** | Unattended `--headless` streaming, CLI flags & multi-instance scripts | [Headless & CLI](https://spout-put.gitbook.io/spout-put-docs/docs/automation-and-cli/headless-and-cli) |
| **Troubleshooting** | Quick fixes and 30-second Pre-Collab Checklist | [Troubleshooting](https://spout-put.gitbook.io/spout-put-docs/docs/troubleshooting/troubleshooting-and-checklist) |

---

## Building from Source & Developer Docs

Requires **Windows 10/11 (64-bit)**, **Visual Studio 2022 (C++20)**, **CMake 3.24+**, **Qt 6** (`Widgets`, `Network`, and `Test` for unit tests), and **vcpkg**:

```powershell
# Stage the pinned LGPL FFmpeg bundle
powershell -NoProfile -ExecutionPolicy Bypass -File .\native-qt\tools\fetch-ffmpeg-lgpl.ps1

# Configure, build spout-put.exe, and run unit tests
cmake -S native-qt -B native-qt/build -G Ninja `
  -DCMAKE_BUILD_TYPE=Release `
  -DVERSUS_BUILD_TESTS=ON `
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build native-qt/build
ctest --test-dir native-qt/build --output-on-failure
```

- [Build & validation guide](docs/developer-guide.md) — CMake options, CTest suite, E2E harnesses, and preset/share-link internals
- [Local Control JSON API](docs/local-control-api.md) · [AI / MCP control bridge](docs/ai-control.md) — Authenticated `127.0.0.1` automation API and optional Node.js MCP server
- [Release playbook](docs/RELEASES.md) · [Local security guards](docs/development-security.md) · [Contributing](CONTRIBUTING.md)

---

## Logs & Bug Reports

- **Runtime logs:** `%LOCALAPPDATA%\SpoutPut\logs\spout-put-debug.log` (also via **Help → Open Log Folder**; keeps the 4 most recent rolled logs).
- **Crash reports:** `%LOCALAPPDATA%\SpoutPut\crashes` (`.json` summary + `.dmp` minidump).
- Please remove any passwords, stream keys, or private viewer URLs before sharing logs publicly.

---

## Support

Spout Put is free and open source with no paywalls. If it saves you time or green-screen headaches on stream, optional tips are welcome on [Ko-fi](https://ko-fi.com/pilot_chaos) — never expected, always appreciated.

---

## Attribution & License

Spout Put is forked from Steve Seguin's [steveseguin/game-capture](https://github.com/steveseguin/game-capture) and uses the [VDO.Ninja](https://vdo.ninja) WebRTC signaling ecosystem, [Spout2](https://github.com/leadedge/Spout2), and [libdatachannel](https://github.com/paullouisageneau/libdatachannel). Receiving transparent avatars in OBS uses Exeldro's [obs-shaderfilter](https://obsproject.com/forum/resources/obs-shaderfilter.1736/).

Licensed under the **GNU Affero General Public License v3.0** ([LICENSE](LICENSE)). Contributions are accepted under AGPL-3.0 (inbound = outbound); see [CONTRIBUTING.md](CONTRIBUTING.md).
