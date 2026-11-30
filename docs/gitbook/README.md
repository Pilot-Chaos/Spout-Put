---
description: "Lightweight Windows app for streaming transparent Spout2 VTuber avatars, webcams, and app windows peer-to-peer into OBS Studio."
---

# Spout Put Overview

**Spout Put** is a free, open-source Windows application forked from [steveseguin/game-capture](https://github.com/steveseguin/game-capture) and powered by **VDO.Ninja**. It is built for VTubers and streamers who want crisp, transparent Spout2 avatar feeds, webcams, and program screenshares inside collab partners' OBS Studio scenes—without green screens, heavy CPU encoding, or subscription paywalls.

## Why Spout Put?

| Problem | Traditional Workarounds | How Spout Put Solves It |
| --- | --- | --- |
| **Transparency & edge quality** | Chroma keys / green screens bleed into hair wisps, glow effects, and blue/green outfits. | **Side-by-Side (SBS) Alpha Packing** encodes clean color and an exact grayscale opacity mask on your GPU and restores true alpha in OBS with zero color spill. |
| **System resource usage** | Extra browser capture tabs or CPU alpha codecs eat frames during games and tracking. | **Native Zero-Copy GPU Pipeline** typically keeps Spout Put under **1% CPU** and **~211 MB working set** (`~324 MB` private memory) in [30-minute 1080p60 SBS testing](getting-started/why-spout-put.md) on a 16-core / RTX 5070 Ti host. |
| **Quality & bitrate control** | Discord Nitro gates 1080p60 behind subscriptions and throttles bitrate mid-stream. | **Locked Broadcast Settings** honor your chosen resolution, FPS, codec (AV1 / H.264 / HEVC), and bitrate with zero paywalls. |

## How Your Stream Travels

Spout Put uses VDO.Ninja's WebRTC signaling so video travels **peer-to-peer (PC-to-PC)** directly from your computer to each watching partner's OBS Browser Source, with automatic TURN relay fallback when strict firewalls block direct UDP.

```mermaid
flowchart LR
  A["Spout2 / Camera / Window"] --> B["Spout Put (Zero-Copy GPU Pack & Encode)"]
  B -->|"Direct P2P WebRTC (AV1 / HEVC / H.264)"| C["Partner OBS Browser Source"]
  C -->|"SBS Alpha Unpack Shader (Avatars)"| D["Transparent Layer in OBS Scene"]
```

{% hint style="warning" %}
**Upload bandwidth multiplies per watching partner.** Because each partner pulls a direct P2P stream from your PC, sending at **6,000 kbps** to **3 partners** uses **18 Mbps** of upload on top of your Twitch or YouTube broadcast. Check your numbers before going live with the [Simple Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html), [Advanced Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html), and [GPU Capacity Matrix & Calculators](encoding-and-planning/hardware-capacity-and-calculators.md).
{% endhint %}

## Choose Your Guide

| Goal | Guide | Who Needs It |
| --- | --- | --- |
| **Install & learn the UI** | [Installation, UI & Presets](getting-started/installation-and-ui.md) | Everyone setting up Spout Put for the first time |
| **Compare architecture & VTS Collab** | [Spout Put vs. Game Capture & VTS Collab](getting-started/why-spout-put.md) | Streamers comparing zero-copy GPU optimization & VTS VNet VRAM savings |
| **Explore creative collab ideas** | [Creative Ideas & Collab Showcase](getting-started/creative-ideas.md) | Filter matching, friend pop-ins with presets, mixed VTuber/face-cam & LAN offload |
| **Stream a transparent VTuber avatar** | [Transparent Avatar (Spout2 + SBS Alpha)](setup-guides/transparent-avatar.md) | VTubers using VTube Studio, Warudo, VSeeFace, or VNyan |
| **Stream a regular camera** | [Webcam Setup (Non-Transparent)](setup-guides/webcam.md) | IRL / facecam collab partners and standard camera feeds |
| **Share a drawing app or game** | [Program & Window Screenshare](setup-guides/program-screenshare.md) | Co-working art collabs, game shares, and multi-instance setups |
| **Host a 2–3 person talk show** | [Small Produced Collabs (Talk Shows & Podcasts)](setup-guides/small-produced-collabs.md) | Host assembles scenes & cuts for 1–2 co-hosts and sends the clean show back |
| **Run a large group event** | [Large Event & Hub-and-Spoke Collabs](setup-guides/large-event-collabs.md) | Panels, game shows & multi-guest broadcasts assembled by one Central Broadcaster |
| **Stream to external endpoints** | [External Outputs (WHIP, SRT, RTMP, RTSP, UDP, RIST)](setup-guides/external-outputs.md) | Publish H.264 feeds to WHIP servers, SRT/RTMP/RTSP relays, or LAN UDP/RIST receivers |
| **Understand the OBS shader** | [OBS Shader & Manual Setup Reference](obs-receiver/shader-and-manual-setup.md) | Anyone tuning `sbs-alpha-unpack.shader` or setting up OBS manually |
| **Pick codecs, FPS & tuning** | [Codecs, Bitrate, FPS & Tuning](encoding-and-planning/codecs-bitrate-and-tuning.md) | Streamers balancing quality, Mask Shoulder, and long-haul pacing |
| **Plan GPU & internet limits** | [GPU Capacity Matrix & Calculators](encoding-and-planning/hardware-capacity-and-calculators.md) · [Bandwidth](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) · [Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html) | Hosts checking RTX/GTX/Radeon multi-stream limits and group bitrates |
| **Automate headless / CLI runs** | [Headless & CLI Operations](automation-and-cli/headless-and-cli.md) | Unattended `--headless` streaming, WHIP/SRT/RTMP outputs & Local Control API |
| **Fix issues before going live** | [Troubleshooting & Pre-Collab Checklist](troubleshooting/troubleshooting-and-checklist.md) | Quick fixes and 30-second pre-stream verification |

## Platform & License

* **Sender app:** Requires **Windows 10 / 11 (64-bit)** because Spout2 GPU texture sharing and zero-copy D3D11 capture are native to Windows.
* **Receivers (OBS):** Collab partners watching your link only need **OBS Studio 31+** (or **OBS 33+** if receiving HEVC/H.265).
* **Open Source & Attribution:** Forked from Steve Seguin's `steveseguin/game-capture` & VDO.Ninja and licensed under **AGPL-3.0**.
