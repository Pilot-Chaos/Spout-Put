---
description: >-
  Send and receive transparent Spout2 VTuber avatars, webcams, and screenshares
  over peer-to-peer VDO.Ninja—straight into OBS Studio or Streamlabs Desktop
  with zero green screens or per-source Browser Source overhead.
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

**Spout Put** is a free, open-source Windows app forked from [steveseguin/game-capture](https://github.com/steveseguin/game-capture) and powered by **VDO.Ninja**. **Send** up to 8 live transparent VTuber avatars, standard webcams, and drawing or game windows—and **receive** collab partners straight into **OBS Studio** or **Streamlabs Desktop** as ready-to-use **Spout2** sources (with Browser Sources still supported on macOS/Linux)—with zero green screens, low CPU/RAM overhead, and full control over resolution, FPS, and bitrate.

<a href="https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/transparent-avatar" class="button primary" data-icon="sparkles">Transparent Avatar Setup</a> <a href="https://spout-put.gitbook.io/spout-put-docs/docs/receiving-streams-obs-and-streamlabs/built-in-receiver" class="button primary" data-icon="display">Built-in Spout Receiver</a> <a href="https://spout-put.gitbook.io/spout-put-docs/docs/" class="button secondary" data-icon="book-open">Browse Documentation</a> <a href="https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/hardware-capacity-and-calculators" class="button secondary" data-icon="calculator">GPU Capacity &#x26; Calculators</a>

<a href="https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/webcam" class="button secondary" data-icon="camera">Webcam Setup</a> <a href="https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/program-screenshare" class="button secondary" data-icon="sparkles">Window Share Setup</a> <a href="https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/codecs-bitrate-and-tuning" class="button secondary" data-icon="sliders">Codec &#x26; bitrate advice?</a> <a href="https://spout-put.gitbook.io/spout-put-docs/docs/troubleshooting/troubleshooting-and-checklist" class="button secondary" data-icon="life-ring">Troubleshooting</a>

<table data-view="cards"><thead><tr><th></th><th></th><th></th><th data-hidden data-card-target data-type="content-ref"></th></tr></thead><tbody><tr><td><h4><i class="fa-wand-magic-sparkles" style="color:$primary;">:wand-magic-sparkles:</i></h4></td><td><strong>Transparent Avatar (Spout2 + SBS)</strong></td><td>Send VTube Studio, Warudo, VSeeFace, or VNyan with clean alpha into partners' Built-in Spout Receiver or OBS.</td><td><a href="https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/transparent-avatar">https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/transparent-avatar</a></td></tr><tr><td><h4><i class="fa-display" style="color:$primary;">:display:</i></h4></td><td><strong>Built-in Spout Receiver &#x26; Auto Scene Setup</strong></td><td>Hardware-decode partner feeds directly inside Spout Put and add Spout2 sources in OBS or Streamlabs in one click (no Browser Source overhead).</td><td><a href="https://spout-put.gitbook.io/spout-put-docs/docs/receiving-streams-obs-and-streamlabs/built-in-receiver">https://spout-put.gitbook.io/spout-put-docs/docs/receiving-streams-obs-and-streamlabs/built-in-receiver</a></td></tr><tr><td><h4><i class="fa-video" style="color:$primary;">:video:</i></h4></td><td><strong>Webcam Setup</strong></td><td>Send a standard 16:9 camera or capture card with Alpha Packing Off to partners' Receive tab or manual OBS source.</td><td><a href="https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/webcam">https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/webcam</a></td></tr><tr><td><h4><i class="fa-desktop" style="color:$primary;">:desktop:</i></h4></td><td><strong>Program Screenshare</strong></td><td>Share drawing canvases or game windows with low 3D GPU load—even alongside your avatar in a + New sender tab.</td><td><a href="https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/program-screenshare">https://spout-put.gitbook.io/spout-put-docs/docs/setup-guides/program-screenshare</a></td></tr><tr><td><h4><i class="fa-sliders" style="color:$primary;">:sliders:</i></h4></td><td><strong>OBS Browser Source &#x26; Shader Fallback</strong></td><td>macOS/Linux or fallback Browser Source setup using setup-spout-put.lua and sbs-alpha-unpack.shader.</td><td><a href="https://spout-put.gitbook.io/spout-put-docs/docs/receiving-streams-obs-and-streamlabs/shader-and-manual-setup">https://spout-put.gitbook.io/spout-put-docs/docs/receiving-streams-obs-and-streamlabs/shader-and-manual-setup</a></td></tr><tr><td><h4><i class="fa-gauge-high" style="color:$primary;">:gauge-high:</i></h4></td><td><strong>Codecs, Bitrate &#x26; Compatibility Check</strong></td><td>Probe GPU encode/decode for AV1, HEVC, and H.264, compare 30 vs 60 fps, and tune Mask Shoulder &#x26; playout buffers.</td><td><a href="https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/codecs-bitrate-and-tuning">https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/codecs-bitrate-and-tuning</a></td></tr><tr><td><h4><i class="fa-microchip" style="color:$primary;">:microchip:</i></h4></td><td><strong>GPU Capacity &#x26; Calculators</strong></td><td>Check how many partners your graphics card can handle, Spout Receiver vs Browser Source VRAM math, and collab calculators.</td><td><a href="https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/hardware-capacity-and-calculators">https://spout-put.gitbook.io/spout-put-docs/docs/encoding-and-capacity-planning/hardware-capacity-and-calculators</a></td></tr></tbody></table>

{% columns %}
{% column width="50%" %}
## Why Spout Put?

* **Clean Transparency Without Green Screens:** Sends your avatar's color and opacity mask side by side in a standard video feed—keeping hair wisps, soft glows, and blue/green outfits crisp with zero green-screen spill.
* **Measured CPU & RAM Savings (Send + Receive):** The [December 7, 2026 Benchmark & 4-Hour Soak Report](https://github.com/Pilot-Chaos/Spout-Put/blob/main/docs/benchmarks/v0.3-2026-12-07/README.md) compares Spout Put sending against Game Capture and the Built-in Spout Receiver against OBS Browser Sources, and covers a 4-hour multistream soak. Method, tables, and raw CSVs are in that report.
* **Multistream Tabs & One-Click Scene Setup:** Open up to **8 isolated Send tabs** (`+ New sender`) in one window, test your GPU in **Settings → Run Compatibility Check**, and auto-wire **OBS Studio** or **Streamlabs Desktop** scenes from the **Receive** tab.
* **Full Broadcast Control, Zero Paywalls:** Lock in exact resolution, FPS, codec (`AV1` / `HEVC` / `H.264`), and bitrate with no Nitro limits—plus saved **Presets** and automatic live-privacy URL hiding.

{% hint style="warning" icon="life-ring" %}
**Quick Fixes**

Common pre-collab snags and how to clear them fast:

<details>

<summary>Spout2 Capture in OBS / Streamlabs shows a black screen or wrong avatar</summary>

1. Confirm the card is **`Live`** on Spout Put's **Receive** tab.
2. In `Spout2 Capture` properties, pick the partner's exact sender name (`SpoutPut: <label>`)—never leave it on **"Use first available sender"**.
3. On multi-GPU laptops/PCs, assign Spout Put, `spout-put-receiver.exe`, and OBS/Streamlabs to the **same GPU** in Windows Graphics settings.

</details>

<details>

<summary>Partner avatar has no transparency, edge halos, or shows side-by-side</summary>

* **Built-in Spout Receiver:** Set `Spout2 Capture` **Composite mode** to **`Default`** (not `Opaque` or premultiplied). If the partner is still on an older `0.2.82`/`0.2.68` sender, expand their Receive card and check **`Sender packs SBS (2W x H)`** before activating.
* **Browser Source fallback:** Install **obs-shaderfilter**, restart OBS, keep `setup-spout-put.lua` and `sbs-alpha-unpack.shader` in the same permanent folder, delete the broken source, and click **Add sources** again.

</details>

<details>

<summary>Webcam or screenshare is cut in half (or shows a white box on the right)</summary>

* **Sender:** Set **Alpha Packing** to **`Off`** and leave **Alpha** unchecked.
* **Receiver:** Leave **`Sender packs SBS (2W x H)`** unchecked on Receive cards, or add a normal manual OBS **Browser Source** (never `setup-spout-put.lua`) when using Browser Sources.

</details>

<details>

<summary>Auto Scene Setup or codec check fails in OBS / Streamlabs</summary>

* **OBS Studio:** Turn on **Tools → WebSocket Server Settings → Enable WebSocket Server** and click **Test OBS Connection** in Spout Put's **Settings** tab (or use the zero-network `setup-receiver-spout.lua` script).
* **Streamlabs Desktop:** Enable **Settings → Mobile → Third Party Connections → Allow third party connections**, paste the API token into Spout Put's **Settings** tab, and click **Test Streamlabs Connection**.
* **Codec mismatch:** Run **Settings → Run Compatibility Check** to verify your GPU's hardware decode support (`AV1`, `HEVC`, `H.264`).

</details>

<a href="https://spout-put.gitbook.io/spout-put-docs/docs/troubleshooting/troubleshooting-and-checklist" class="button secondary" data-icon="wrench">Full Troubleshooting &#x26; Checklist</a>
{% endhint %}
{% endcolumn %}

{% column width="50%" %}
## Get Live in 4 Steps

{% stepper %}
{% step %}
### Install Spout Put & check GPU compatibility

Download the [latest release](https://github.com/Pilot-Chaos/Spout-Put/releases/latest) (`spout-put-setup.exe` is a signed Windows installer that bundles FFmpeg and the Built-in Spout Receiver). On Windows, install the [Spout2 Plugin for OBS](https://obsproject.com/forum/resources/spout2-plugin-for-obs.1150/) for OBS Studio (Streamlabs Desktop includes Spout2 Capture by default)—you only need `obs-shaderfilter` and `setup-spout-put.lua` if receiving via Browser Sources on macOS/Linux.
{% endstep %}

{% step %}
### Pick your source(s) & save a preset

On a **Send** tab, choose **`Spout2 (avatar apps)`**, **`Camera / Webcam`**, or **`Window`**, enter a unique **`Stream / URL`** and **`Password`**, and save a slot under **Presets** (`Ctrl+1`–`Ctrl+9`). Need to share an art app or game alongside your avatar? Click **`+ New sender`** for another isolated Send tab.
{% endstep %}

{% step %}
### Match group settings, Copy Link & Go Live

Run **Settings → Run Compatibility Check** if unsure which hardware codecs your GPU supports, then pick your **Resolution**, **FPS** (`30` beats `60` for mask sharpness at tight bitrates), **Bitrate**, and **Codec** (`AV1`, `HEVC`, or `H.264`). Keep legacy **Alpha** unchecked and set **Alpha Packing** to **Side-by-side horizontal** for avatars (or **Off** for cameras/windows), then click **`Copy Link`** and **`GO LIVE`**.
{% endstep %}

{% step %}
### Receive directly into OBS or Streamlabs

On Windows, open Spout Put's **Receive** tab, paste each partner's link into a card, click **Activate**, and click **Setup all in OBS / Streamlabs** (configured in **Settings**) or add `Spout2 Capture` manually with **Composite mode → `Default`**. *(macOS/Linux hosts: use `setup-spout-put.lua` or manual OBS Browser Sources instead.)*
{% endstep %}
{% endstepper %}
{% endcolumn %}
{% endcolumns %}

## How Peer-to-Peer Delivery Works

```mermaid
flowchart LR
  A["Spout2 / Camera / Window"] --> B["Spout Put Send Tab (GPU Pack & Encode)"]
  B -->|"Direct PC-to-PC Stream (AV1 / HEVC / H.264)"| C["Partner Spout Put Receiver (Windows)"]
  B -->|"Fallback / macOS & Linux"| E["OBS Browser Source + Shader"]
  C -->|"HW Decode + Spout2 Shared Texture"| D["OBS / Streamlabs (Zero Browser Overhead)"]
```

{% hint style="info" %}
**Zero Server Fees — Upload Multiplies per Partner:** VDO.Ninja only connects your PCs together (automatically using a relay if a strict firewall gets in the way), so video travels straight from your PC to each partner. Sending at **6,000 kbps** to **3 partners** uses **18 Mbps** of upload on top of your Twitch/YouTube stream—use the [Interactive Collab Calculators](https://pilot-chaos.github.io/Spout-Put/) ([Simple Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) and [Advanced Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html)) in your browser to check your group before going live.
{% endhint %}

## Platform, Lineage & Open Source

* **Sender & Built-in Receiver app:** **Windows 10 / 11 (64-bit)** (signed Windows builds; see [PRIVACY.md](https://github.com/Pilot-Chaos/Spout-Put/blob/main/PRIVACY.md)).
* **Browser Source fallback (macOS / Linux / OBS):** Any PC running **OBS Studio 31+** (or **OBS 33+** to decode HEVC/H.265 in Browser Source).
* **License & Attribution:** Forked from Steve Seguin's [steveseguin/game-capture](https://github.com/steveseguin/game-capture) & [VDO.Ninja](https://vdo.ninja), released free and open source under **AGPL-3.0**.

<details>

<summary>Technical summary: SBS Alpha Pipeline, Built-in Receiver &#x26; WebRTC ICE/TURN behavior</summary>

* **Horizontal `2W × H` frame packing:** A `1920×1080` avatar packs into `3840×1080` (left half straight-alpha color normalized by Spout Put, right half `R = G = B` grayscale alpha mask), aligned to 64-px CTU columns and fitting inside H.264 NVENC's 4096-wide limit.
* **Out-of-process Built-in Receiver (`spout-put-receiver.exe`):** Hardware-decodes AV1, HEVC, and H.264 (including 10-bit P010) via `FFmpeg D3D11VA` / Media Foundation with a PTS-paced playout buffer (`30 ms` default `Global buffer`), unpacks SBS alpha on the GPU (`0.25` default alpha lift), and publishes per-card Spout2 textures + isolated per-card Windows audio.
* **Hardware Codec Probe & Fallback Ladder:** Out-of-process `--codec-probe` checks real GPU encode/decode capabilities; senders automatically fall back along `AV1 → HEVC → H.264` when a viewer rejects the codec.
* **Zero-copy Window & Camera NV12:** Window and Camera sources run directly through GPU NV12 conversion without CPU round-trips, while H.264 SDP level escalation handles packed frames above Level 4.2.
* **ICE Mode (`Auto with TURN fallback`):** Attempts direct P2P UDP first and falls back to TURN relays automatically when firewalls or symmetric NATs block direct peer links.

</details>
