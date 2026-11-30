---
description: >-
  Transparent Spout2 VTuber avatars, webcams, and screenshares over peer-to-peer
  VDO.Ninja—straight into OBS Studio with zero green screens.
icon: house
layout:
  width: wide
  title:
    visible: true
  description:
    visible: true
  tableOfContents:
    visible: true
  outline:
    visible: true
  pagination:
    visible: true
  metadata:
    visible: true
  tags:
    visible: true
  actions:
    visible: true
  anchors:
    visible: true
---

# Spout Put

**Spout Put** is a free, open-source Windows app forked from [steveseguin/game-capture](https://github.com/steveseguin/game-capture) and powered by **VDO.Ninja**. Send live transparent VTuber avatars, standard webcams, and drawing or game windows directly into collab partners' **OBS Browser Sources**—with zero green screens, low CPU/RAM overhead from a GPU-assisted pipeline, and full control over resolution, FPS, and bitrate.

<a href="https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/transparent-avatar" class="button primary" data-icon="sparkles">Transparent Avatar Setup</a> <a href="https://spout-put.gitbook.io/spout-put-docs/docs/" class="button secondary" data-icon="book-open">Browse Documentation</a> <a href="https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/hardware-capacity-and-calculators" class="button secondary" data-icon="calculator">GPU Capacity &#x26; Calculators</a>

<a href="https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/webcam" class="button secondary" data-icon="camera">Webcam Setup</a> <a href="https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/program-screenshare" class="button secondary" data-icon="sparkles">Window Share Setup</a> <a href="https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/codecs-bitrate-and-tuning" class="button secondary" data-icon="sliders">Codec &#x26; bitrate advice?</a> <a href="https://spout-put.gitbook.io/spout-put-docs/docs/troubleshooting/troubleshooting-and-checklist" class="button secondary" data-icon="life-ring">Troubleshooting</a>

<table data-view="cards"><thead><tr><th></th><th></th><th></th><th data-hidden data-card-target data-type="content-ref"></th></tr></thead><tbody><tr><td><h4><i class="fa-wand-magic-sparkles" style="color:$primary;">:wand-magic-sparkles:</i></h4></td><td><strong>Transparent Avatar (Spout2 + SBS)</strong></td><td>Send VTube Studio, Warudo, VSeeFace, or VNyan with clean alpha and auto-configure OBS via setup-spout-put.lua.</td><td><a href="https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/transparent-avatar">https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/transparent-avatar</a></td></tr><tr><td><h4><i class="fa-video" style="color:$primary;">:video:</i></h4></td><td><strong>Webcam Setup</strong></td><td>Send a standard 16:9 camera or capture card with Alpha Packing Off and add it manually in OBS Studio.</td><td><a href="https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/webcam">https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/webcam</a></td></tr><tr><td><h4><i class="fa-desktop" style="color:$primary;">:desktop:</i></h4></td><td><strong>Program Screenshare</strong></td><td>Share drawing canvases or game windows with low 3D GPU load—even alongside your avatar in a 2nd instance.</td><td><a href="https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/program-screenshare">https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/program-screenshare</a></td></tr><tr><td><h4><i class="fa-sliders" style="color:$primary;">:sliders:</i></h4></td><td><strong>OBS Shader &#x26; Manual Setup</strong></td><td>Understand the 2W × H wire format, sbs-alpha-unpack.shader controls, Debug views, and ghost-peer prevention.</td><td><a href="https://spout-put.gitbook.io/spout-put-docs/docs/obs-receiver-and-shader/shader-and-manual-setup">https://spout-put.gitbook.io/spout-put-docs/docs/obs-receiver-and-shader/shader-and-manual-setup</a></td></tr><tr><td><h4><i class="fa-gauge-high" style="color:$primary;">:gauge-high:</i></h4></td><td><strong>Codecs, Bitrate &#x26; Tuning</strong></td><td>Compare AV1, H.264, and HEVC (OBS 33+), 30 vs 60 fps tradeoffs, Mask Shoulder, and Long-Haul Pacing.</td><td><a href="https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/codecs-bitrate-and-tuning">https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/codecs-bitrate-and-tuning</a></td></tr><tr><td><h4><i class="fa-microchip" style="color:$primary;">:microchip:</i></h4></td><td><strong>GPU Capacity &#x26; Calculators</strong></td><td>Check GTX 1080–RTX 5090 NVDEC stream limits, 8 GB VRAM ceilings, and the interactive collab calculators.</td><td><a href="https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/hardware-capacity-and-calculators">https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/hardware-capacity-and-calculators</a></td></tr></tbody></table>

{% columns %}
{% column width="50%" %}
## Why Spout Put?

* **Clean Transparency Without Green Screens:** Side-by-side GPU alpha packing transmits straight color and a full-resolution grayscale opacity mask over standard video—preserving hair wisps, soft glows, and blue/green outfits with zero chroma spill.
* **Low Resource Footprint:** Zero-copy GPU capture and encoding kept Spout Put at **0.34% median CPU** and **~211 MB median working set RAM** in 30-minute `1080p60` SBS testing on a 16-core / RTX 5070 Ti host (actual usage varies by hardware and codec).
* **Full Broadcast Control, Zero Paywalls:** Lock in exact resolution, FPS, codec, and bitrate with no Nitro limits or sudden quality drops—plus encrypted **Connection Presets** and live-privacy URL hiding.

{% hint style="warning" icon="life-ring" %}
**Quick Fixes**

Common pre-collab snags and how to clear them fast:

<details>

<summary>Partner avatar shows side-by-side color + black &#x26; white mask</summary>

Install Exeldro's **obs-shaderfilter** plugin, restart OBS, and keep `setup-spout-put.lua` and `sbs-alpha-unpack.shader` in the same permanent folder (never `Downloads`). Delete the broken source and click **Add sources** again.

</details>

<details>

<summary>Webcam or screenshare is cut in half (or shows a white box on the right)</summary>

* **Cut in half:** Do not use `setup-spout-put.lua` for cameras or windows—add a normal OBS Browser Source manually instead.
* **White box on the right:** The sender must set **Alpha Packing** to **`Off`** and leave **Alpha** unchecked.

</details>

<details>

<summary>Partner is live, but OBS shows a black/blank box</summary>

If the sender chose **HEVC (H.265)**, receivers must be on **OBS 33+**. Update OBS or have the sender switch to **AV1** or **H.264**. For Spout2 black previews on multi-GPU PCs, assign Spout Put and your avatar app to the same GPU in Windows Graphics settings.

</details>

<details>

<summary>Spout Put shows extra connected Peers (wasting upload/GPU)</summary>

Hide or delete any leftover **`SELFTEST`** source before streaming, and verify **`Shutdown source when not visible`** is checked on every partner Browser Source.

</details>

<a href="https://spout-put.gitbook.io/spout-put-docs/docs/troubleshooting/troubleshooting-and-checklist" class="button secondary" data-icon="wrench">Full Troubleshooting &#x26; Checklist</a>
{% endhint %}
{% endcolumn %}

{% column width="50%" %}
## Get Live in 4 Steps

{% stepper %}
{% step %}
### Extract & install in a permanent folder

Download the [latest release kit](https://github.com/Pilot-Chaos/Spout-Put/releases/latest), unzip it into a permanent directory such as `C:\SpoutPut\` (never `Downloads`), keep `setup-spout-put.lua` and `sbs-alpha-unpack.shader` together, run `spout-put-setup.exe`, and install **obs-shaderfilter** on receiving OBS PCs.
{% endstep %}

{% step %}
### Pick your source & save a Connection Preset

Select **`Spout2 (avatar apps)`**, **`Camera / Webcam`**, or **`Window`**, enter a unique **`Stream / URL`** and **`Password`**, and save a slot under **Spout Put Live** (`Ctrl+1`–`Ctrl+9`).
{% endstep %}

{% step %}
### Match group settings, Copy Link & Go Live

Set your group's **Resolution**, **FPS** (`30` beats `60` for mask sharpness at fixed bitrate), **Bitrate**, and **Codec** (`AV1`, `H.264`, or `HEVC`). Keep legacy **Alpha** unchecked and set **Alpha Packing** to **Side-by-side horizontal** for avatars (or **Off** for cameras/windows), then click **`Copy Link`** and **`GO LIVE`**.
{% endstep %}

{% step %}
### Receive cleanly inside OBS Studio

For transparent avatars, load `setup-spout-put.lua` in **`Tools → Scripts`** and paste each partner's link into the dedicated **`Spout-Put`** scene. For webcams or screenshares, add a manual OBS **Browser Source** with **`Shutdown source when not visible`** checked.
{% endstep %}
{% endstepper %}
{% endcolumn %}
{% endcolumns %}

## How Peer-to-Peer Delivery Works

```mermaid
flowchart LR
  A["Spout2 / Camera / Window"] --> B["Spout Put (Zero-Copy GPU Pack & Encode)"]
  B -->|"Direct P2P WebRTC (TURN Fallback)"| C["Partner OBS Browser Source"]
  C -->|"sbs-alpha-unpack.shader (Avatars)"| D["Transparent Layer in OBS Scene"]
```

{% hint style="info" %}
**Zero Server Fees — Upload Multiplies per Partner:** VDO.Ninja only coordinates the initial WebRTC handshake (falling back to TURN automatically on strict NATs), so video flows directly PC-to-PC. Sending at **6,000 kbps** to **3 partners** uses **18 Mbps** of upload on top of your Twitch/YouTube stream—use the [Interactive Collab Calculators](https://pilot-chaos.github.io/Spout-Put/) ([Simple Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) and [Advanced Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html)) in your browser to check your group before going live.
{% endhint %}

## Platform, Lineage & Open Source

* **Sender app:** **Windows 10 / 11 (64-bit)** (native Spout2 & D3D11 zero-copy capture).
* **Receivers:** Any PC running **OBS Studio 31+** (or **OBS 33+** to decode HEVC/H.265).
* **License & Attribution:** Forked from Steve Seguin's [steveseguin/game-capture](https://github.com/steveseguin/game-capture) & [VDO.Ninja](https://vdo.ninja), released free and open source under **AGPL-3.0**.

<details>

<summary>Technical summary: SBS Alpha Pipeline &#x26; WebRTC ICE/TURN behavior</summary>

* **Horizontal `2W × H` frame packing:** A `1920×1080` avatar packs into `3840×1080` (left half straight-alpha color normalized by Spout Put, right half `R = G = B` grayscale alpha mask), aligned to 64-px CTU columns and fitting inside H.264 NVENC's 4096-wide limit.
* **Zero-copy Window & Camera NV12:** Window and Camera sources run directly through GPU NV12 conversion without CPU round-trips, while H.264 SDP level escalation handles packed frames above Level 4.2.
* **ICE Mode (`Auto with TURN fallback`):** Attempts direct P2P UDP first and falls back to TURN relays automatically when firewalls or symmetric NATs block direct peer links.

</details>
