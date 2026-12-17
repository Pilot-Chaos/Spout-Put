<p align="center">
  <img src="native-qt/resources/spout-put.png" alt="Spout Put" width="96" height="96">
</p>

<h1 align="center">Spout Put</h1>

<p align="center">
  <strong>Stream transparent VTuber avatars, webcams, and screenshares from Windows into OBS without green screens or paid services.</strong>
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

**Spout Put** is a free, open-source Windows app forked from [steveseguin/game-capture](https://github.com/steveseguin/game-capture) and powered by **VDO.Ninja**. It sends transparent VTuber avatars (**VTube Studio**, **Warudo**, **VSeeFace**, **VNyan**), standard **webcams**, and **art or game windows** directly into a regular **OBS Browser Source**—without green screens, chroma-key spill, or subscription gates.

It pairs GPU-assisted capture and encoding with direct PC-to-PC streaming (via VDO.Ninja) and a lightweight OBS filter to reduce sender CPU/RAM load while keeping hair wisps, glows, and blue/green outfits clean. Stream quality is bounded only by your upload bandwidth and hardware encode/decode capacity.

- **Sender:** Windows 10 or 11 (64-bit)
- **Receiver:** OBS Studio 31+ on Windows, macOS, or Linux (`33+` for HEVC; `obs-shaderfilter` required only for transparent avatars)
- **Output:** AV1, H.264, or HEVC (plus advanced server/LAN outputs)
- **Cost:** Free and open source (AGPL-3.0)

---

## Preview

https://github.com/user-attachments/assets/ddf04c5e-14fd-4adb-90f5-930a5236b853

*3D model owned by [PixiMeat](https://www.twitch.tv/pixi_meat). Thanks for all your help during development and testing!*

<table>
  <tr>
    <td align="center" width="50%">
      <img src="docs/gitbook/.gitbook/assets/02-spout-put-sender-top.png" alt="Spout Put Sender UI" />
      <br /><sub><strong>Sender UI:</strong> Spout2 source picker, presets, and encoding controls</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/gitbook/.gitbook/assets/06-obs-spout-put-scene.png" alt="OBS Spout-Put Scene Setup" />
      <br /><sub><strong>OBS Receiving Setup:</strong> Automated <code>Spout-Put</code> scene via <code>setup-spout-put.lua</code></sub>
    </td>
  </tr>
</table>

---

## Requirements

| Role | Requirement |
| --- | --- |
| **Sending (Windows only)** | **Windows 10 or 11 (64-bit)**. Any modern NVIDIA, AMD, or Intel graphics card recommended (falls back to CPU encoding if needed). |
| **Receiving (Windows, macOS, or Linux)** | **Receiving only.** **OBS Studio 31+** supports standard **H.264** and **AV1** workflows *(hardware AV1 decode requires OBS 32+ and a supported GPU)*; **OBS Studio 33+** is required to receive **HEVC (H.265)**.<br>[obs-shaderfilter](https://obsproject.com/forum/resources/obs-shaderfilter.1736/) is **required only for transparent avatars** (not needed for webcams or window screenshares). |
| **Upload Bandwidth & GPU Capacity** | Direct P2P streams multiply upload per watching partner (e.g., `6,000 kbps × 3 partners = 18 Mbps` on top of your Twitch/YouTube stream). Plan ahead with the [Interactive Collab Calculators](https://pilot-chaos.github.io/Spout-Put/) and [GPU Capacity Matrix](https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/hardware-capacity-and-calculators). |

---

## Download & Quick Start

**Latest Release (`v0.2.82`):** [All Release Assets](https://github.com/Pilot-Chaos/Spout-Put/releases/latest) · [Complete Release Kit `.zip`](https://github.com/Pilot-Chaos/Spout-Put/releases/download/v0.2.82/00-spout-put-0.2.82-release-kit.zip) *(recommended)* · [Windows Installer (`spout-put-0.2.82-setup.exe`)](https://github.com/Pilot-Chaos/Spout-Put/releases/download/v0.2.82/spout-put-0.2.82-setup.exe) · [Portable (`spout-put-0.2.82-portable.exe`)](https://github.com/Pilot-Chaos/Spout-Put/releases/download/v0.2.82/spout-put-0.2.82-portable.exe)

> [!NOTE]
> **Download Verification & Privacy:** Earlier unsigned builds (`v0.2.82` and earlier) or newly signed releases may trigger Windows SmartScreen warnings until reputation builds. See the [Privacy Policy](PRIVACY.md) for details on network requests and local data.
> 1. **Verify the source:** Confirm you downloaded directly from the official [GitHub Releases](https://github.com/Pilot-Chaos/Spout-Put/releases/latest) page (you can also verify the SHA-256 checksum listed on the release, or [build from source](#building-from-source-compatibility--contributing)).
> 2. **Clear the downloaded file mark:** Right-click the verified `.zip` or `.exe` → **Properties** → check **Unblock** (if shown) → **Apply**.
> 3. **Use a permanent folder:** Extract the kit into a permanent directory such as `C:\SpoutPut\` (never `Downloads`, because OBS stores the path to `sbs-alpha-unpack.shader`).

1. **Install:** Run `spout-put-0.2.82-setup.exe` (or `spout-put-0.2.82-portable.exe`). On OBS PCs receiving transparent avatars, install [obs-shaderfilter](https://obsproject.com/forum/resources/obs-shaderfilter.1736/) and restart OBS.
2. **Choose Source & Packing:**
   - **Transparent avatars:** Set **Type** (under **Source**) to **`Spout2 (avatar apps)`** and keep **Alpha Packing** set to **`Side-by-side horizontal`**.
   - **Webcams or screenshares:** Set **Type** to **`Camera / Webcam`** or **`Window`** and set **Alpha Packing** to **`Off`**.
   - Leave the legacy **Alpha** checkbox **unchecked**.
3. **Go Live:** Enter a unique `Stream / URL` and `Password`, match your group's resolution, FPS, bitrate, and codec, click **Copy Link** to share with partners, then click **GO LIVE** *(the link hides automatically while live for stream privacy)*.
4. **Receive in OBS:**
   - **Transparent avatars:** Load [`receiver/obs/setup-spout-put.lua`](receiver/obs/setup-spout-put.lua) in OBS under **Tools → Scripts** (kept next to [`sbs-alpha-unpack.shader`](receiver/sbs-alpha-unpack.shader)), paste each partner's link, and click **Add sources**.
   - **Webcams & screenshares:** Add a normal OBS **Browser Source** manually (`1920×1080` or `1280×720`, matched FPS, with **Shutdown source when not visible** checked).

---

## How It Works & 30-Minute Benchmark

* **GPU Transparency Without Green Screens:** Packs your avatar's color and transparency mask side by side directly on your graphics card—no copying frames back and forth through system RAM and no green-screen halos.
* **Automatic Backup Encoders:** Encodes on your graphics card (`AV1`, `HEVC`, or `H.264`) and automatically falls back through backup hardware or software encoders if needed so your stream stays live.
* **Fast Collab Workflow:** [`sbs-alpha-unpack.shader`](receiver/sbs-alpha-unpack.shader) handles transparency inside a normal OBS Browser Source, while saved **Presets**, **Quality Chips**, and **Live Tweaks** (`Mask Shoulder`, `Pace outgoing`, live bitrate, automatic link hiding) keep setup quick and stream-safe.

### Concurrent 30-Minute Resource Benchmark (`0.2.80` vs. Upstream `0.2.68`)

Measured across `1,785 s` (`358` samples at 5 s intervals) with both apps streaming the same live **Warudo** Spout2 `1920×1080` avatar simultaneously into **OBS Studio `33.0.1`** at `60 fps`, `9,000 kbps` target, **NVIDIA H.264 Encoder MFT**.

| Category | Spout Put `0.2.80` (SBS H.264) | Game Capture `0.2.68` (Browser Alpha H.264) |
| --- | --- | --- |
| **Test setup** | Windows 11 Pro N (Build `26200`) · AMD Ryzen 9 5900XT (16C/32T) · NVIDIA RTX 5070 Ti (16 GB, driver `617.42`) · 64 GB RAM · OBS `33.0.1` | Same host, source, and OBS scene concurrently |
| **Resolution / FPS** | `1920×1080` → `3840×1080` packed @ `60 fps` (`9,000 kbps` target) | `1920×1080` → `3840×1080` browser-alpha @ `60 fps` (`9,000 kbps` target) |
| **CPU usage (32 threads)** | **0.34% median** (`0.53%` max) · **3.2 core-min** total (`193.9 s`) | 2.51% median (`3.30%` max) · 24.6 core-min total (`1,474.0 s`) |
| **Memory usage** | **210.9 MB** active RAM (`324.1 MB` private) | 315.9 MB active RAM (`451.9 MB` private) |
| **Playback & memory churn (`08:48` endpoint)** | **60.0 fps** live · **7** dropped frames · `231,332` lifetime page faults | 37.2 fps live · **33,060** dropped frames (`22.4/s`) · `557,091,446` lifetime page faults |
| **Comparison basis** | Concurrent run sharing GPU/NVENC; **86.8% less CPU time**, routes Warudo RGBA directly on GPU, steady `60.0 fps` | Latest upstream (`0.2.68`, packed alpha H.264 only); copies Warudo RGBA frames through system RAM each frame |

*Full benchmark report, hardware specs & methodology:* [30-Minute Resource & Stability Benchmark Report](docs/benchmarks/30min-spout-put-vs-game-capture-2026-11-30.md) · [Why Spout Put? & VTS VNet Comparison](https://spout-put.gitbook.io/spout-put-docs/docs/getting-started/why-spout-put).

---

## Troubleshooting

| Symptom | Most Likely Cause & Quick Fix |
| --- | --- |
| **Transparent output appears black, opaque, or side-by-side** | Confirm `obs-shaderfilter` is installed and OBS was restarted; keep `setup-spout-put.lua` and `sbs-alpha-unpack.shader` in the same permanent folder; verify **Alpha Packing** is `Side-by-side horizontal` and legacy **Alpha** is unchecked. For webcams/windows, set **Alpha Packing** to `Off` and use a manual Browser Source. |
| **OBS shader setup renders invisible/empty source** | Open the **`SBS Alpha Unpack`** filter properties and make sure **`Use Effect File (.effect)`** is **unchecked**, and **Load shader text from file** points to `sbs-alpha-unpack.shader`. |
| **Encoder unavailable** | Set **Encoder** to `Auto (Hardware, then Software)` and update GPU drivers. If using **H.264** on NVIDIA with a transparent avatar, stick to **1080p** or **720p** (`1440p` packed is too wide for NVIDIA's H.264 encoder). |
| **Dropped frames or micro-stuttering** | Check total upload (`bitrate × watching partners` + Twitch/YouTube) in the [Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html), drop from `60 fps` to `30 fps`, or enable **Live Tweaks → Pace outgoing** (`50–250 ms`). |
| **Browser Source shows no video** | If the sender uses **HEVC**, receivers must be on **OBS 33+** (or switch sender to `AV1` / `H.264`). On multi-GPU laptops, assign Spout Put and the avatar app to the same GPU in Windows Graphics settings. |
| **Firewall / network / ghost peers** | Keep **Room settings → ICE Mode** on `Auto with TURN fallback` (the default—automatically routes around strict firewalls), allow portable builds through Windows Defender Firewall, hide/delete any `SELFTEST` source, and check **Shutdown source when not visible** on every Browser Source. |

Full symptom reference & 30-second checklist: **[Troubleshooting & Pre-Collab Checklist](https://spout-put.gitbook.io/spout-put-docs/docs/troubleshooting/troubleshooting-and-checklist)**

---

## Documentation

### Getting Started
- [Full User Documentation (GitBook)](https://spout-put.gitbook.io/spout-put-docs/docs) — Complete streamer & VTuber manual
- [Installation, UI & Presets](https://spout-put.gitbook.io/spout-put-docs/docs/getting-started/installation-and-ui) — Setup, 5 collapsible UI sections, saved presets & quality chips
- [Spout Put vs. Game Capture & VTS Collab](https://spout-put.gitbook.io/spout-put-docs/docs/getting-started/why-spout-put) — Architecture comparison, benchmarks & VNet VRAM savings
- [Creative Ideas & Collab Showcase](https://spout-put.gitbook.io/spout-put-docs/docs/getting-started/creative-ideas) — Produced shows, multi-instance sharing, mixed VTuber/face-cam & pop-in presets

### Streaming Guides
- [Transparent Avatar (Spout2 + SBS Alpha)](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/transparent-avatar) — VTube Studio, Warudo, VSeeFace, VNyan + `setup-spout-put.lua`
- [Webcam Setup](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/webcam) & [Program Screenshare](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/program-screenshare) — Non-transparent 16:9 setup and multi-instance co-working
- [Small Produced Collabs](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/small-produced-collabs) & [Large Event Hub-and-Spoke](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/large-event-collabs) — Host-produced talk shows, panels & multi-POV races
- [External Outputs](https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/external-outputs) — WHIP, SRT, RTMP/RTMPS, RTSP, UDP/MPEG-TS, and RIST
- [OBS Shader & Manual Setup](https://spout-put.gitbook.io/spout-put-docs/docs/obs-receiver-and-shader/shader-and-manual-setup) — How the transparency shader works, [`sbs-alpha-unpack.shader`](receiver/sbs-alpha-unpack.shader) & [`setup-spout-put.lua`](receiver/obs/setup-spout-put.lua)
- [Codecs, Bitrate & Tuning](https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-planning/codecs-bitrate-and-tuning) — AV1 / H.264 / HEVC, 30 vs. 60 fps, `Mask Shoulder` & `Live Tweaks`
- [GPU Matrix & Calculators](https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/hardware-capacity-and-calculators) — GTX 1080–RTX 5090 limits + [Calculators Hub](https://pilot-chaos.github.io/Spout-Put/) ([Bandwidth](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) · [Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html))
- [Headless & CLI Operations](https://spout-put.gitbook.io/spout-put-docs/docs/automation-and-cli/headless-and-cli) — Unattended `--headless` flags and multi-instance scripts

### Troubleshooting & Benchmarks
- [Troubleshooting & Pre-Collab Checklist](https://spout-put.gitbook.io/spout-put-docs/docs/troubleshooting/troubleshooting-and-checklist) — Symptom-based fixes and 30-second verification
- [30-Minute Resource & Stability Benchmark](docs/benchmarks/30min-spout-put-vs-game-capture-2026-11-30.md) — Hardware specs, methodology, and 30-minute results

### Development
- [Build & Validation Guide](docs/developer-guide.md) — CMake options, 36 CTest targets & E2E workflows
- [Local Control JSON API](docs/local-control-api.md) · [AI / MCP Control Bridge](docs/ai-control.md) — Authenticated `127.0.0.1` HTTP API & Node.js MCP server
- [Release Playbook](docs/RELEASES.md) · [Local Security Guards](docs/development-security.md) · [Contributing](CONTRIBUTING.md)

---

## Building from Source, Compatibility & Contributing

### Minimum Build & Hardware Requirements

- **OS:** Windows 10 or 11 (64-bit) for building and sending; Windows/macOS/Linux for OBS Browser Source receiving
- **Toolchain:** Visual Studio 2022 (`C++20`), **CMake 3.24+**, **Qt 6** (`Widgets`, `Network`, and `Test` for unit tests), **vcpkg**, and Ninja (or Visual Studio generator)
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

* **Supported & tested versions:** Windows 10/11 64-bit *(v0.2.80 validated on Windows 11 Pro N Build `26200`)*; OBS Studio `31+` for H.264/AV1 and `33+` for HEVC *(tested on OBS `33.0.1`)*.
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

Spout Put is forked from Steve Seguin's [steveseguin/game-capture](https://github.com/steveseguin/game-capture) and uses the [VDO.Ninja](https://vdo.ninja) WebRTC signaling ecosystem, [Spout2](https://github.com/leadedge/Spout2), and [libdatachannel](https://github.com/paullouisageneau/libdatachannel). Receiving transparent avatars in OBS uses Exeldro's [obs-shaderfilter](https://obsproject.com/forum/resources/obs-shaderfilter.1736/).

Licensed under the **GNU Affero General Public License v3.0** ([LICENSE](LICENSE)). Contributions are accepted under AGPL-3.0 (inbound = outbound); see [CONTRIBUTING.md](CONTRIBUTING.md).
