# Spout Put

A free, open-source Windows application for streaming **transparent Spout2 VTuber avatars**, **webcams**, and **program screenshares** peer-to-peer over **VDO.Ninja** directly into **OBS Studio**—without green screens, heavy CPU encoding, or bitrate paywalls.

Forked from [steveseguin/game-capture](https://github.com/steveseguin/game-capture) and powered by VDO.Ninja, licensed under [AGPL-3.0](LICENSE).

---

## Highlights

- **Side-by-Side (SBS) Alpha Packing:** Packs straight-alpha color and a full-resolution grayscale opacity mask horizontally (`2W × H`, e.g. `3840×1080` or `2560×720`) on the GPU so transparency travels through standard **AV1**, **H.264**, or **HEVC** streams and unpacks cleanly inside any ordinary **OBS Browser Source** via [`receiver/sbs-alpha-unpack.shader`](receiver/sbs-alpha-unpack.shader) and [`obs-shaderfilter`](https://obsproject.com/forum/resources/obs-shaderfilter.1736/). No VDO.Ninja native receiver plugin required.
- **Zero-Copy GPU Capture Pipelines:** Native D3D11/NV12 capture for **Spout2** (`VTube Studio`, `Warudo`, `VSeeFace`, `VNyan`), **Window**, and **Camera / Webcam** sources keeps typical usage under **2% CPU** and **200 MB RAM**.
- **Connection & Quality Presets:** Save up to 24 DPAPI-encrypted connection slots (`Stream / URL`, `Room`, `Password`, `Audio Source`, mic, and quality snapshot) with `Ctrl+1`–`Ctrl+9` quick recall, plus independent quality override chips (`Full-screen collab`, `Balanced`, `Avatar overlay`).
- **Stream Privacy & Tuning Controls:** `Copy Link` works before going live and auto-hides the URL once live (`File → Copy Share Link` / tray menu copies anytime), alongside **Mask Shoulder** live clamping for single-layer translucent particles, **Long-Haul Send Pacing** (`50–250 ms`), **H.264 SDP level escalation** above Level 4.2, and **Auto with TURN fallback** ICE mode.
- **One-Click OBS Scene Setup:** [`receiver/obs/setup-spout-put.lua`](receiver/obs/setup-spout-put.lua) automatically builds a dedicated `Spout-Put` OBS scene with properly cropped `<name>1080` / `<name>720` Browser Sources, the unpack shader, and `Shutdown source when not visible` enabled.

---

## Documentation & Planning Tools

| Resource | Purpose | Location |
| --- | --- | --- |
| **User Documentation (GitBook)** | Complete streamer & VTuber setup guides, shader reference, GPU matrix, and troubleshooting | [docs/gitbook/README.md](docs/gitbook/README.md) ([Table of Contents](docs/gitbook/SUMMARY.md)) |
| **Transparent Avatar Guide** | Spout2 + SBS Alpha Packing + `setup-spout-put.lua` walkthrough | [docs/gitbook/setup-guides/transparent-avatar.md](docs/gitbook/setup-guides/transparent-avatar.md) |
| **Webcam & Screenshare Guides** | Non-transparent `Alpha Packing: Off` setup and multi-instance co-working shares | [Webcam](docs/gitbook/setup-guides/webcam.md) · [Screenshare](docs/gitbook/setup-guides/program-screenshare.md) |
| **Interactive Collab Calculators** | Standalone Bandwidth Calculator & Advanced GPU/OBS Collab Planner | [docs/calculators/index.html](docs/calculators/index.html) |
| **OBS Receiver Kit** | `sbs-alpha-unpack.shader`, `setup-spout-put.lua`, and technical wire contract | [shader](receiver/sbs-alpha-unpack.shader) · [OBS script](receiver/obs/setup-spout-put.lua) |

---

## Quick Start

1. **Install:** Extract the release kit into a permanent folder (not `Downloads`), run `spout-put-setup.exe`, and install [obs-shaderfilter](https://obsproject.com/forum/resources/obs-shaderfilter.1736/) on receiving OBS machines (restart OBS afterward).
2. **Configure Sender:** Select `Spout2 (avatar apps)` (or `Camera / Webcam` / `Window` with **Alpha Packing** set to **`Off`**), enter a unique `Stream / URL` and `Password`, and pick your group's resolution, FPS, bitrate, and codec (**AV1**, **H.264**, or **HEVC** for OBS 33+). Keep the legacy **Alpha** checkbox **unchecked**.
3. **Share & Go Live:** Click **Copy Link** to send your viewer URL to collab partners, then click **GO LIVE**.
4. **Receive in OBS:** For transparent avatars, load [`receiver/obs/setup-spout-put.lua`](receiver/obs/setup-spout-put.lua) via **Tools → Scripts** and paste each partner's link. For webcams or screenshares, add a standard OBS **Browser Source** manually with **Shutdown source when not visible** checked.

> **Platform note:** The Spout Put sender application targets **Windows 10 / 11 (64-bit)**. Collab partners receiving your stream only need **OBS Studio 31+** (or **OBS 33+** for HEVC).

---

## Logs and Crash Reports

- **Runtime logs:** `%LOCALAPPDATA%\SpoutPut\logs\spout-put-debug.log` (also accessible via **Help → Open Log Folder**; keeps the 4 most recent rolled logs).
- **Crash reports:** `%LOCALAPPDATA%\SpoutPut\crashes` (`.json` summary and `.dmp` minidump).
- Remove any passwords, stream keys, or private viewer URLs before sharing logs publicly.

---

## Additional Output Destinations & Developer Docs

Beyond VDO.Ninja WebRTC, Spout Put supports **WHIP**, **SRT**, **RTMP/RTMPS**, **UDP / MPEG-TS (LAN)**, **RIST**, and **RTSP** outputs, plus local automation:

- [Windows technical & external output guide](docs/for-review/windows-guide.md) · [Streaming defaults](docs/for-review/streaming-defaults.md)
- [Local control JSON API](docs/for-review/local-control-api.md) · [AI / MCP control bridge](docs/for-review/ai-control.md)
- [Build & validation guide](docs/for-review/developer-guide.md) · [Release playbook](docs/for-review/RELEASES.md) · [Local security guards](docs/for-review/development-security.md)
- [Contributing](CONTRIBUTING.md) — contribution and licensing policy.

---

## Attribution & License

Spout Put is forked from Steve Seguin's [steveseguin/game-capture](https://github.com/steveseguin/game-capture) and uses the [VDO.Ninja](https://vdo.ninja) WebRTC signaling ecosystem. Licensed under the **GNU Affero General Public License v3.0** ([LICENSE](LICENSE)).
