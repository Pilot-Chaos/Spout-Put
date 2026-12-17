---
description: "Lightweight Windows app for streaming and receiving transparent Spout2 VTuber avatars, webcams, and app windows peer-to-peer into OBS Studio and Streamlabs Desktop."
---

# Spout Put Overview

**Spout Put** is a free, open-source Windows application forked from [steveseguin/game-capture](https://github.com/steveseguin/game-capture) and powered by **VDO.Ninja**. It lets VTubers and streamers **send** up to 8 concurrent transparent Spout2 avatar feeds, webcams, and program screenshares—and **receive** collab partners back into **OBS Studio** or **Streamlabs Desktop** as ready-to-use **Spout2** sources—without green screens, per-source Browser Source overhead, or subscription paywalls.

## Why Spout Put?

| Problem | Traditional Workarounds | How Spout Put Solves It |
| --- | --- | --- |
| **Transparency & edge quality** | Chroma keys / green screens bleed into hair wisps, glow effects, and blue/green outfits. | **Side-by-Side (SBS) Alpha Packing** encodes clean color and an exact grayscale opacity mask on your GPU and restores true alpha in the Built-in Spout Receiver or OBS shader with zero color spill. |
| **System resource usage** | Browser Sources (`obs-browser-page`) & CPU alpha packing eat ~1 GB+ RAM and drop frames under game/avatar load. | **GPU-direct send + hardware Spout Receiver** — the [December 7, 2026 Benchmark & 4-Hour Soak Report](https://github.com/Pilot-Chaos/Spout-Put/blob/main/docs/benchmarks/v0.3-2026-12-07/README.md) measures send and receive cost against Game Capture and OBS Browser Sources; [Why Spout Put?](getting-started/why-spout-put.md) explains the architecture. |
| **Multi-stream & scene setup** | Running multiple capture windows or wiring dozens of Browser Sources + shader filters by hand takes forever. | **Multistream Sender Tabs** (up to 8 isolated senders in one window), **Hardware Codec Probe** with auto fallback, and **One-Click OBS / Streamlabs Scene Setup** from the **Receive** & **Settings** tabs. |
| **Quality & bitrate control** | Discord Nitro gates 1080p60 behind subscriptions and throttles bitrate mid-stream. | **Locked Broadcast Settings** honor your chosen resolution, FPS, codec (`AV1` / `HEVC` / `H.264`), and bitrate with zero paywalls. |

## How Your Stream Travels

Spout Put uses VDO.Ninja so video travels **PC-to-PC** directly from your computer to each watching partner, automatically falling back to a relay if a strict firewall blocks direct connections. Partners on Windows can receive straight into **OBS Studio** or **Streamlabs Desktop** via the **Built-in Spout Receiver**, while macOS/Linux hosts receive via a normal **OBS Browser Source**.

```mermaid
flowchart LR
  A["Spout2 / Camera / Window"] --> B["Spout Put Sender Tab (GPU Pack & Encode)"]
  B -->|"Direct PC-to-PC Stream (AV1 / HEVC / H.264)"| C["Partner Spout Put Receiver (Windows)"]
  B -->|"Fallback / macOS & Linux"| E["OBS Browser Source + Shader"]
  C -->|"Hardware Decode + Spout2 Shared Texture"| D["OBS / Streamlabs (Zero Browser Overhead)"]
```

{% hint style="warning" %}
**Upload bandwidth multiplies per watching partner.** Because each partner pulls a direct P2P stream from your PC, sending at **6,000 kbps** to **3 partners** uses **18 Mbps** of upload on top of your Twitch or YouTube broadcast. Check your numbers before going live with the [Simple Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html), [Advanced Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html), and [GPU Capacity Matrix & Calculators](encoding-and-planning/hardware-capacity-and-calculators.md).
{% endhint %}

## Choose Your Guide

| Goal | Guide | Who Needs It |
| --- | --- | --- |
| **Install & learn the UI** | [Installation, UI & Presets](getting-started/installation-and-ui.md) | Everyone setting up Spout Put for the first time |
| **Compare architecture & VTS Collab** | [Spout Put vs. Game Capture & VTS Collab](getting-started/why-spout-put.md) | Streamers comparing performance vs. Game Capture & VRAM savings vs. VTube Studio Collab |
| **Explore creative collab ideas** | [Creative Ideas & Collab Showcase](getting-started/creative-ideas.md) | Filter matching, friend pop-ins with presets, mixed VTuber/face-cam & LAN offload |
| **Stream a transparent VTuber avatar** | [Transparent Avatar (Spout2 + SBS Alpha)](setup-guides/transparent-avatar.md) | VTubers using VTube Studio, Warudo, VSeeFace, or VNyan |
| **Stream a regular camera** | [Webcam Setup (Non-Transparent)](setup-guides/webcam.md) | IRL / facecam collab partners and standard camera feeds |
| **Share a drawing app or game** | [Program & Window Screenshare](setup-guides/program-screenshare.md) | Co-working art collabs, game shares, and multi-instance setups |
| **Host a 2–3 person talk show** | [Small Produced Collabs (Talk Shows & Podcasts)](setup-guides/small-produced-collabs.md) | Host assembles scenes & cuts for 1–2 co-hosts and sends the clean show back |
| **Run a large group event** | [Large Event & Hub-and-Spoke Collabs](setup-guides/large-event-collabs.md) | Panels, game shows & multi-guest broadcasts assembled by one Central Broadcaster |
| **Stream to external endpoints** | [External Outputs (WHIP, SRT, RTMP, RTSP, UDP, RIST)](setup-guides/external-outputs.md) | Publish H.264 feeds to WHIP servers, SRT/RTMP/RTSP relays, or LAN UDP/RIST receivers |
| **Receive streams via Built-in Spout Receiver** | [Built-in Spout Receiver & Auto Scene Setup](obs-receiver/built-in-receiver.md) | Windows hosts using OBS Studio or Streamlabs Desktop (recommended) |
| **Receive via OBS Browser Source (fallback)** | [OBS Browser Source & Shader Setup](obs-receiver/shader-and-manual-setup.md) | macOS / Linux receivers or hosts tuning `sbs-alpha-unpack.shader` |
| **Pick codecs, FPS & tuning** | [Codecs, Bitrate, FPS & Tuning](encoding-and-planning/codecs-bitrate-and-tuning.md) | Streamers balancing quality, Mask Shoulder, and long-haul pacing |
| **Plan GPU & internet limits** | [GPU Capacity Matrix & Calculators](encoding-and-planning/hardware-capacity-and-calculators.md) · [Bandwidth](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) · [Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html) | Hosts checking RTX/GTX/Radeon multi-stream limits and group bitrates |
| **Automate headless / CLI runs** | [Headless & CLI Operations](automation-and-cli/headless-and-cli.md) | Unattended `--headless` streaming, WHIP/SRT/RTMP outputs & Local Control API |
| **Fix issues before going live** | [Troubleshooting & Pre-Collab Checklist](troubleshooting/troubleshooting-and-checklist.md) | Quick fixes and 30-second pre-stream verification |

## Platform & License

* **Sender & Built-in Receiver app:** Requires **Windows 10 / 11 (64-bit)** because Spout2 sharing is built for Windows. Release installers and portables are signed; see our [Privacy Policy](https://github.com/Pilot-Chaos/Spout-Put/blob/main/PRIVACY.md).
* **Browser Source fallback (macOS / Linux / OBS):** Collab partners using the Browser Source + shader path only need **OBS Studio 31+** (or **OBS 33+** if receiving HEVC/H.265).
* **Open Source & Attribution:** Forked from Steve Seguin's `steveseguin/game-capture` & VDO.Ninja and licensed under **AGPL-3.0**.
