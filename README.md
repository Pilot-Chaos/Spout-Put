<p align="center">
  <img src="native-qt/resources/spout-put.png" alt="Spout Put" width="96" height="96">
</p>

<h1 align="center">Spout Put</h1>

<p align="center">
  <strong>Stream and receive transparent VTuber avatars, webcams, and screenshares on Windows into OBS Studio and Streamlabs Desktop without green screens or paid services.</strong>
</p>

<p align="center">
  <img src="https://img.shields.io/badge/sender-Windows%2010%20%2F%2011%20(64--bit)-0078D6?style=flat-square" alt="Windows 10/11 64-bit" height="20">
  <a href="https://obsproject.com/"><img src="https://img.shields.io/badge/OBS%20Studio-31%2B%20(33%2B%20HEVC)-302E31?style=flat-square" alt="OBS Studio 31+" height="20"></a>
  <a href="https://vdo.ninja/"><img src="https://img.shields.io/badge/powered%20by-VDO.Ninja-1B76FF?style=flat-square" alt="Powered by VDO.Ninja" height="20"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-AGPL--3.0-blue?style=flat-square" alt="AGPL-3.0 License" height="20"></a>
  <a href="https://ko-fi.com/pilot_chaos"><img src="https://img.shields.io/badge/Ko--fi-Support%20Spout%20Put-FF5E5B?style=flat-square&logo=ko-fi&logoColor=white" alt="Support Spout Put on Ko-fi" height="20"></a>
</p>

---

## What is Spout Put?

**Spout Put** is a free, open-source Windows app forked from [steveseguin/game-capture](https://github.com/steveseguin/game-capture) and powered by **VDO.Ninja**. Built specifically for Windows VTuber and streaming workflows, it lets you **send** up to **8 isolated feeds** (transparent **VTube Studio**, **Warudo**, **VSeeFace**, **VNyan** avatars, **webcams**, and **art or game windows**) and **receive** collab partners straight into **OBS Studio** or **Streamlabs Desktop** as **Spout2** sources—without green screens, per-source Browser Source overhead, or subscription gates.

It pairs GPU-assisted capture and encoding with direct PC-to-PC streaming (via VDO.Ninja), a **Built-in Spout Receiver** on Windows, and an OBS Browser Source shader fallback for macOS and Linux receivers. Stream quality is bounded only by your upload bandwidth and graphics card capacity.

- **Sender & Built-in Receiver:** Windows 10 or 11 (64-bit)
- **OBS / Streamlabs Integration:** Built-in Spout Receiver + One-Click Scene Setup for **OBS Studio** (via the [Spout2 Plugin for OBS](https://obsproject.com/forum/resources/spout2-plugin-for-obs.1150/)) and **Streamlabs Desktop** (Spout2 Capture included by default); OBS Browser Source (`31+`, `33+` for HEVC) + `obs-shaderfilter` remains supported as cross-platform fallback
- **Output:** AV1, HEVC, or H.264 with automatic codec check & fallback (plus WHIP, SRT, RTMP, RTSP, UDP, RIST)
- **Cost:** Free and open source (AGPL-3.0)

---

## What's New in v0.3 

* **Major Performance & Efficiency Gains:** In 30-minute live-load benchmarks (OBS + Warudo + VTube Studio + Twitch), 5 simultaneous streams through the built-in Spout Receiver used 22% less CPU and 412 MB less RAM than OBS alone needed for 4 browser sources (~2× lower per-stream cost), while senders held 60 fps at 3840×1080 SBS (≤0.02% drops) with 6.5×–7.8× less CPU than upstream Game Capture 0.2.68. Verified stable in a 2-hour soak (0.94% median system CPU across 3 senders, 3 multi-codec receivers, and UI, with flat memory and zero handle/thread leaks).
* **Built-in Spout Receiver (`Receive` tab):** Receive up to 8 partner VDO.Ninja streams by default (expandable to 16) directly inside Spout Put with hardware video decoding, transparent GPU unpacking (ready for `Spout2 Capture`), smooth jitter buffering with per-partner overrides, individual partner volume/mute controls, automatic reconnect if a partner drops, and support for both `0.3` and `0.2.x` avatar links.
* **One-Click OBS Studio & Streamlabs Desktop Scene Setup (`Settings` tab):** Connect to **OBS Studio** or **Streamlabs Desktop** to add pinned `Spout2 Capture` sources in one click without touching your active scene or existing layout. Connections are loopback-only by default; the **Allow non-loopback (LAN) connections to OBS/Streamlabs** opt-in is only for OBS or Streamlabs on another PC (LAN mode sends the Streamlabs token without TLS). If you prefer not to let Spout Put control OBS, use the bundled static Lua script ([`receiver/obs/setup-receiver-spout.lua`](receiver/obs/setup-receiver-spout.lua)) instead.
* **Multistream Sender Tabs (`+ New sender`):** Send up to **8 separate feeds** from one window (for example, your VTuber avatar on one tab and an art app or game window on another), each with its own live status badge.
* **Hardware Codec Compatibility Check & Auto Fallback:** Click **Settings → Run Compatibility Check** to verify which codecs (`H.264`, `HEVC`, `AV1`) your graphics card can send and receive, with automatic codec fallback when a viewer rejects your first choice.
* **Signed Releases, Support Bundles & Privacy Policy:** Signed Windows release builds, `Help → Export Support Bundle...` with redacted diagnostics/logs, and a clear [Privacy Policy](PRIVACY.md).

---

## Preview 

https://github.com/user-attachments/assets/ddf04c5e-14fd-4adb-90f5-930a5236b853

*3D model owned by [PixiMeat](https://www.twitch.tv/pixi_meat). Thanks for all your help during development and testing!* ~ *Clip from previous version, to be replaced* ~

<table>
  <tr>
    <td align="center" width="50%">
      <img src="docs/gitbook/.gitbook/assets/02-spout-put-sender-top.png" alt="Spout Put Multistream Sender UI" />
      <br /><sub><strong>Multistream Sender UI:</strong> Spout2 source picker, presets, encoding controls, and live status chips</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/gitbook/.gitbook/assets/21-readme-receiver-and-obs-spout2.png" alt="Built-in Spout Receiver and OBS Spout2 Scene" />
      <br /><sub><strong>Built-in Spout Receiver &amp; OBS Spout2:</strong> Hardware-decoded partner feeds wired directly into OBS Studio</sub>
    </td>
  </tr>
</table>

---

## Requirements

| Role | Requirement |
| --- | --- |
| **Sending & Receiving (Windows)** | **Windows 10 or 11 (64-bit)**. Any modern NVIDIA, AMD, or Intel graphics card recommended (`Settings → Run Compatibility Check` tests your GPU's H.264/HEVC/AV1 encode & decode support). |
| **Receiving in OBS / Streamlabs (Windows)** | **Built-in Spout Receiver** (bundled): uses `Spout2 Capture` in **OBS Studio** (requires the [Spout2 Plugin for OBS](https://obsproject.com/forum/resources/spout2-plugin-for-obs.1150/)) or **Streamlabs Desktop** (Spout2 Capture included by default) — **no `obs-shaderfilter` or Browser Sources required**. |
| **Receiving via Browser Source (macOS, Linux, or fallback)** | **OBS Studio 31+** for **H.264** and **AV1** *(hardware AV1 decode requires OBS 32+)*; **OBS Studio 33+** for **HEVC (H.265)**.<br>[obs-shaderfilter](https://obsproject.com/forum/resources/obs-shaderfilter.1736/) is **required only for transparent avatars** in Browser Sources. |
| **Upload Bandwidth & GPU Capacity** | Direct P2P streams multiply upload per watching partner (e.g., `6,000 kbps × 3 partners = 18 Mbps` on top of your Twitch/YouTube stream). Plan ahead with the [Interactive Collab Calculators](https://pilot-chaos.github.io/Spout-Put/) and [GPU Capacity Matrix](https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/hardware-capacity-and-calculators). |

---

## Download & Quick Start

**Release `v0.3.0`:** [All Release Assets](https://github.com/Pilot-Chaos/Spout-Put/releases/latest) · [Complete Release Kit `.zip`](https://github.com/Pilot-Chaos/Spout-Put/releases/download/v0.3.0/00-spout-put-0.3.0-release-kit.zip) *(recommended)* · [Windows Installer (`spout-put-0.3.0-setup.exe`)](https://github.com/Pilot-Chaos/Spout-Put/releases/download/v0.3.0/spout-put-0.3.0-setup.exe) · [Portable (`spout-put-0.3.0-portable.exe`)](https://github.com/Pilot-Chaos/Spout-Put/releases/download/v0.3.0/spout-put-0.3.0-portable.exe)

> [!NOTE]
> **Download Verification & Privacy:** Always download directly from the official [GitHub Releases](https://github.com/Pilot-Chaos/Spout-Put/releases/latest) page (you can also verify the SHA-256 checksum listed on the release, or [build from source](#building-from-source-compatibility--contributing)). Newly signed releases may still trigger an initial Windows SmartScreen prompt until reputation builds. See the [Privacy Policy](PRIVACY.md) for details on network requests and local data.
> * **Use a permanent folder:** If using the release kit `.zip` or Browser Source Lua scripts, extract into a permanent directory such as `C:\SpoutPut\` (never `Downloads`, because OBS stores the folder path to script/shader files).

1. **Install:** Run `spout-put-0.3.0-setup.exe` (or `spout-put-0.3.0-portable.exe`).
   - **Receiving in OBS Studio on Windows:** Install the [Spout2 Plugin for OBS](https://obsproject.com/forum/resources/spout2-plugin-for-obs.1150/) and restart OBS. *(Streamlabs Desktop includes Spout2 Capture by default.)*
   - **Receiving via Browser Source (macOS, Linux, or fallback):** Install [obs-shaderfilter](https://obsproject.com/forum/resources/obs-shaderfilter.1736/) and restart OBS.
2. **Choose Source & Packing:**
   - **Transparent avatars:** Set **Type** (under **Source**) to **`Spout2 (avatar apps)`** and keep **Alpha Packing** set to **`Side-by-side horizontal`**.
   - **Webcams or screenshares:** Set **Type** to **`Camera / Webcam`** or **`Window`** and set **Alpha Packing** to **`Off`**.
   - Leave the legacy **Alpha** checkbox **unchecked**.
3. **Go Live:** Enter a unique `Stream / URL` and `Password`, match your group's resolution, FPS, bitrate, and codec, click **Copy Link** to share with partners, then click **GO LIVE** *(the link hides automatically while live for stream privacy)*.
4. **Receive in OBS / Streamlabs:**
   - **Windows (Built-in Spout Receiver — recommended):** Open the **Receive** tab, paste each partner's link, click **Activate**, and click **Setup all in OBS / Streamlabs** (configured in **Settings**). Prefer not to let Spout Put control OBS? Use the bundled static Lua script [`receiver/obs/setup-receiver-spout.lua`](receiver/obs/setup-receiver-spout.lua) in OBS via **Tools → Scripts**, or add `Spout2 Capture` manually with **Composite mode → `Default`**. See [docs/receiver-setup.md](docs/receiver-setup.md).
   - **macOS / Linux / Browser Source fallback:** Load [`receiver/obs/setup-spout-put.lua`](receiver/obs/setup-spout-put.lua) in OBS under **Tools → Scripts** (kept next to [`sbs-alpha-unpack.shader`](receiver/sbs-alpha-unpack.shader)) for transparent avatars, or add a normal OBS **Browser Source** (`1920×1080` or `1280×720`, matched FPS, **Shutdown source when not visible** checked) for webcams/screenshares.

---

## How It Works & Benchmarks

* **GPU Transparency Without Green Screens:** Packs your avatar's color and transparency mask side by side directly on your graphics card—keeping soft glows and hair wisps clean with zero green-screen halos.
* **Multistream Sender Tabs & Automatic Codec Fallback:** Run up to **8 separate Send tabs** (`+ New sender`) in one window, check which codecs your graphics card supports in **Settings**, and automatically fall back through `AV1 → HEVC → H.264` when needed.
* **Built-in Spout Receiver + Easy Scene Setup:** Hardware-decodes partner streams in Spout Put, restores transparency on your GPU, isolates per-partner audio, and brings each feed straight into **OBS Studio** or **Streamlabs Desktop** as a `Spout2 Capture` source.

The numbers are published once, with methodology and raw CSVs, in the [December 7, 2026 Benchmark & 4-Hour Soak Report](docs/benchmarks/v0.3-2026-12-07/README.md): 30-minute send and receive runs under a live streaming load, plus the 4-hour multistream soak. [All Benchmarks](docs/benchmarks/README.md) lists earlier baselines, and [Why Spout Put? & VTS VNet Comparison](https://spout-put.gitbook.io/spout-put-docs/docs/getting-started/why-spout-put) explains the architecture differences.

---

## Documentation

### Getting Started
- [Full User Documentation (GitBook)](https://spout-put.gitbook.io/spout-put-docs/docs) — Complete streamer & VTuber manual
- [Installation, UI & Presets](https://spout-put.gitbook.io/spout-put-docs/docs/getting-started/installation-and-ui) — Setup, 5 collapsible UI sections, saved presets & quality chips
- [Spout Put vs. Game Capture & VTS Collab](https://spout-put.gitbook.io/spout-put-docs/docs/getting-started/why-spout-put) — Architecture comparison, benchmarks & VNet VRAM savings
- [Creative Ideas & Collab Showcase](https://spout-put.gitbook.io/spout-put-docs/docs/getting-started/creative-ideas) — Produced shows, multistream sender tabs, mixed VTuber/face-cam & pop-in presets

### Streaming Guides
- [Transparent Avatar (Spout2 + SBS Alpha)](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/transparent-avatar) — VTube Studio, Warudo, VSeeFace, VNyan + `setup-spout-put.lua`
- [Webcam Setup](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/webcam) & [Program Screenshare](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/program-screenshare) — Non-transparent 16:9 setup and multi-instance co-working
- [Small Produced Collabs](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/small-produced-collabs) & [Large Event Hub-and-Spoke](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/large-event-collabs) — Host-produced talk shows, panels & multi-POV races
- [External Outputs](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/external-outputs) — WHIP, SRT, RTMP/RTMPS, RTSP, UDP/MPEG-TS, and RIST
- [Built-in Spout Receiver Setup](docs/receiver-setup.md) — Automatic & manual OBS Studio / Streamlabs Desktop `Spout2 Capture` setup
- [OBS Shader & Manual Setup](https://spout-put.gitbook.io/spout-put-docs/docs/receiving-streams-obs-and-streamlabs/shader-and-manual-setup) — How the transparency shader works, [`sbs-alpha-unpack.shader`](receiver/sbs-alpha-unpack.shader) & [`setup-spout-put.lua`](receiver/obs/setup-spout-put.lua)
- [Codecs, Bitrate & Tuning](https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/codecs-bitrate-and-tuning) — AV1 / H.264 / HEVC, 30 vs. 60 fps, `Mask Shoulder` & `Live Tweaks`
- [GPU Matrix & Calculators](https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/hardware-capacity-and-calculators) — GTX 1080–RTX 5090 limits + [Calculators Hub](https://pilot-chaos.github.io/Spout-Put/) ([Bandwidth](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) · [Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html))
- [Headless & CLI Operations](https://spout-put.gitbook.io/spout-put-docs/docs/automation-and-cli/headless-and-cli) — Unattended `--headless` / `--receive` flags and multi-instance scripts

### Troubleshooting & Benchmarks
- [Troubleshooting & Pre-Collab Checklist](https://spout-put.gitbook.io/spout-put-docs/docs/troubleshooting/troubleshooting-and-checklist) — Symptom-based fixes and 30-second verification
- [December 2026 Benchmark & 4-Hour Soak Report](docs/benchmarks/v0.3-2026-12-07/README.md) — 30-min Send + Spout Receiver benchmarks, 4-hour soak & raw CSVs ([All Benchmarks](docs/benchmarks/README.md))

### Development
- [Build & Validation Guide](docs/developer-guide.md) — CMake options, 67 CTest targets & E2E workflows
- [Local Control JSON API](docs/local-control-api.md) · [AI / MCP Control Bridge](docs/ai-control.md) — Authenticated `127.0.0.1` HTTP API & Node.js MCP server
- [Release Playbook](docs/RELEASES.md) · [Local Security Guards](docs/development-security.md) · [Privacy Policy](PRIVACY.md) · [Contributing](CONTRIBUTING.md)

---

## Building from Source, Compatibility & Contributing

### Minimum Build & Hardware Requirements

- **OS:** Windows 10 or 11 (64-bit) for building and sending; Windows/macOS/Linux for OBS Browser Source receiving
- **Toolchain:** Visual Studio 2022 or newer (`C++20`; the QA helper `native-qt/tools/vs18-env.cmd` targets the installed Visual Studio 18 toolchain), **CMake 3.24+**, **Qt 6** (`Widgets`, `Network`, and `Test` for unit tests), **vcpkg**, and Ninja (or Visual Studio generator)
- **GPU:** Direct3D 11 GPU (`NVENC`, `AMD AMF`, or `Intel QSV` recommended; RTX 40/50 or RX 7000/9000 for AV1 hardware encode; software fallback included)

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

### Project & Release Metadata

* **Supported & tested versions:** Windows 10/11 64-bit *(v0.3.0 validated on Windows 11 Pro N Build `26200` and Build `26300`)*; OBS Studio `31+` for H.264/AV1 and `33+` for HEVC *(tested on OBS `33.0.1`)*, and Streamlabs Desktop (`1.22.5`).
* **Release cadence:** Tagged releases are published as-ready after packaged Windows E2E and soak validation (see [docs/RELEASES.md](docs/RELEASES.md)).
* **Logs & bug reports:**
  * Runtime logs: `%LOCALAPPDATA%\SpoutPut\logs\spout-put-debug.log` (**Help → Open Log Folder**; keeps 4 rolled logs).
  * Crash reports: `%LOCALAPPDATA%\SpoutPut\crashes` (`.json` summary + `.dmp` minidump).
  * Strip any passwords, stream keys, or private `vdo.ninja/?view=...` URLs before sharing logs. See [CONTRIBUTING.md](CONTRIBUTING.md) for contribution guidelines.
* **Security reporting:** Please do **not** disclose security vulnerabilities in public logs, pull requests, or Discord channels. Report security issues privately to the repository maintainers (or via GitHub private vulnerability reporting when enabled), and review local secret-scanning rules in [docs/development-security.md](docs/development-security.md).

---

## Support

Spout Put is free and open source with no paywalls. If it saves you time or green-screen headaches on stream, optional tips are welcome on [Ko-fi](https://ko-fi.com/pilot_chaos) — never expected, always appreciated.

---

## Attribution & License

Spout Put is forked from Steve Seguin's [steveseguin/game-capture](https://github.com/steveseguin/game-capture) and uses the [VDO.Ninja](https://vdo.ninja) WebRTC signaling ecosystem, [Spout2](https://github.com/leadedge/Spout2), and [libdatachannel](https://github.com/paullouisageneau/libdatachannel). Receiving in OBS uses Off World Live's [Spout2 Plugin for OBS](https://obsproject.com/forum/resources/spout2-plugin-for-obs.1150/) (or Exeldro's [obs-shaderfilter](https://obsproject.com/forum/resources/obs-shaderfilter.1736/) for the Browser Source fallback).

Licensed under the **GNU Affero General Public License v3.0** ([LICENSE](LICENSE)). Contributions are accepted under AGPL-3.0 (inbound = outbound); see [CONTRIBUTING.md](CONTRIBUTING.md).
