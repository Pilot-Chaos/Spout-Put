---
description: "Install Spout Put and obs-shaderfilter, learn the collapsible UI sections, and save reusable Connection and Quality presets."
---

# Installation, UI & Presets

This page covers installing Spout Put and the required OBS shader plugin, navigating the collapsible interface, and using Connection Presets and Quality Override chips so you never leak a link or overwrite a partner's room settings.

## Part 1: Download & Install

{% stepper %}
{% step %}

### Extract the release kit into a permanent folder

Right-click the downloaded [latest Spout Put release kit](https://github.com/Pilot-Chaos/Spout-Put/releases/latest) `.zip` and extract it to a permanent location you will not clean up later (for example `Documents\SpoutPut\` or `C:\SpoutPut\`).

![Extracting the Spout Put release kit into a permanent folder](../.gitbook/assets/01-extract-and-install.png)

{% hint style="warning" %}
**Do not extract into your `Downloads` folder.** When you load `setup-spout-put.lua` in OBS, OBS stores the exact folder path to `sbs-alpha-unpack.shader`. If you delete or move that folder later, transparency stops working in OBS.
{% endhint %}

{% endstep %}

{% step %}

### Keep `setup-spout-put.lua` and `sbs-alpha-unpack.shader` together

Leave [`setup-spout-put.lua`](https://github.com/Pilot-Chaos/Spout-Put/blob/main/receiver/obs/setup-spout-put.lua) and [`sbs-alpha-unpack.shader`](https://github.com/Pilot-Chaos/Spout-Put/blob/main/receiver/sbs-alpha-unpack.shader) side by side in the same folder without renaming either file. The Lua script reads `sbs-alpha-unpack.shader` from its own directory automatically.

{% endstep %}

{% step %}

### Install Spout Put (`spout-put-setup.exe`)

Run `spout-put-setup.exe` to install the Spout Put desktop application.

* The Windows installer bundles LGPL FFmpeg (`ffmpeg\bin\ffmpeg.exe`) and registers an inbound Windows Firewall rule for the installed executable.
* If you run a **portable** copy instead of the installer, Windows may prompt you to allow network access on first launch.

{% endstep %}

{% step %}

### Install `obs-shaderfilter` and restart OBS (Receivers)

If you are receiving transparent VTuber avatars in OBS Studio, install Exeldro's free [obs-shaderfilter plugin](https://obsproject.com/forum/resources/obs-shaderfilter.1736/) and **restart OBS** before loading `setup-spout-put.lua`.

* You do **not** need `obs-shaderfilter` if you are only sending a feed or receiving non-transparent webcams/screenshares.

{% endstep %}
{% endstepper %}

## Part 2: Navigating the Spout Put UI

Spout Put splits controls between an **always-visible live area** and **five collapsible sections** (`Room settings`, `Audio`, `Encoding`, `Advanced`, `Live Tweaks`) whose open/closed states persist across launches.

### Always-Visible Controls

* **Video Source & Device Picker:** Switch between `Window`, `Camera / Webcam`, and `Spout2 (avatar apps)`, pick your microphone/input (`Mute` stays usable while live), and preview the selected feed in **Selected Source Preview**.
* **Connection Preset Bar (`Spout Put Live`):** One-click slots above `Stream / URL`.
* **Stream / URL & Password:** Your unique stream ID (or pasted VDO.Ninja URL) and stream password.
* **GO LIVE & Link Controls:** `GO LIVE`, `Copy Link`, `Open Link`, live audio meters, and the **Connection Health** footer (`Drops/encode/video/audio send: <Drops> (<rate>/s, <N> of them stalled) / <encode> / <video send> / <audio send>`).

### Connection Health Footer Glossary

| Counter | Meaning |
| --- | --- |
| **`Drops` (`rate/s`)** | Total dropped video frames and recent drop rate (`videoFramesDropped`, `droppedFrameRate`). |
| **`N of them stalled`** | Subset of dropped frames discarded because their scheduled output slot expired while waiting (e.g., during a lock or reconfiguration) rather than encoding late. |
| **`encode`** | Video encode failures plus encode timeouts (`videoEncodeFailures + videoEncodeTimeouts`). |
| **`video send`** | Outgoing WebRTC/network video send failures. |
| **`audio send`** | Outgoing WebRTC/network audio send failures. |
| **`Pacer`** *(when `Pace outgoing` is active)* | Queued pacer bytes, unpaced overflow packets, and any pacer send failures. |

{% hint style="info" %}
**Controls lock while streaming.** Capture, resolution, codec, and startup bitrate controls intentionally lock once you click `GO LIVE` to prevent UI/encoder drift. Stop the stream first to change those settings. Everything inside **`Live Tweaks`** (`Mask Shoulder`, `Pace outgoing` / `Send buffer length`, and live `Set Bitrate`), plus Microphone `Mute` and live status, stays responsive while live.
{% endhint %}

### Collapsible Sections

| Section | Default State | What Lives Inside |
| --- | --- | --- |
| **Room settings** | Open | `Room`, `Label`, `Max Viewers`, `Room Quality` (`640x360` low-res room option for H.264), and `ICE Mode` (`Auto with TURN fallback` recommended). |
| **Audio** | Closed | `Audio Source` (`Selected window/app audio`, `Default output mix`, `Communications output (VOIP)`, `Selected microphone/input`, `No audio`), gains, limiter, and nested **Audio encoding** (Opus 48 kHz stereo / RED / experimental PCM). |
| **Encoding** | Open | Quality override chips, `Resolution`, `FPS`, `Bitrate Preset`, `Custom Bitrate`, `Encoder`, `Video Codec`, `Alpha`, `Alpha Packing`, `Packed Bitrate`, `Alpha Background`, and FFmpeg overrides. |
| **Advanced** | Closed | External output protocols (`WHIP`, `SRT`, `RTMP`, `UDP`, `RIST`, `RTSP`) and Remote Control API settings. |
| **Live Tweaks** | Open | Controls that stay active while live: `Mask Shoulder`, `Pace outgoing` + `Send buffer length`, `Current Bitrate`, and `Set Bitrate` + `Apply` (for live bitrate updates on the in-process Media Foundation encoder). |

![Spout Put Live Tweaks section unlocked while streaming with automatic link hiding](../.gitbook/assets/08-spout-put-live-tweaks.png)

## Part 3: Connection Presets & Quality Chips

Spout Put uses two layered preset bars so you can switch collab groups with one click while still adjusting quality on the fly without corrupting saved group credentials.

### Connection Presets (`Spout Put Live`)

* **What they store:** `Stream / URL`, `Room`, encrypted `Password` (protected with Windows DPAPI so secrets never sit in plaintext config files), `Label`, `Audio Source`, microphone choice, **plus** a snapshot of `Resolution`, `FPS`, `Bitrate Preset`, `Custom Bitrate`, and `Encoder`.
* **Slots & shortcuts:** Starts with **6 slots** and reveals `Add slots` when full (grows in batches of 6 up to **24 slots**). Press **`Ctrl+1` through `Ctrl+9`** to load slots 1–9 instantly.
* **Managing slots:** Click `Save preset...` to save into the next empty slot (or confirm overwriting an existing one). Right-click any slot to **Rename**, **Overwrite**, **Clear**, or remove trailing empty slots.
* **Dirty indicator (`*`):** Look at the status line above `GO LIVE` (`Going live as <connection> · <quality>`). An asterisk (`*`) on the connection name means you edited an identity field since loading that preset.

### Quality Override Chips (Inside `Encoding`)

At the top of **Encoding**, Spout Put provides three default quality chips (plus custom slots up to **9**):

| Preset Chip | Resolution | FPS | Target Bitrate | Best For |
| --- | --- | --- | --- | --- |
| **Full-screen collab** | `1920x1080` | `60` | `12000 kbps` | Full-screen gameplay or large transparent SBS avatars |
| **Balanced** | `1920x1080` | `30` | `6000 kbps` | Crisp 1080p edges at half the GPU/bitrate cost |
| **Avatar overlay** | `1280x720` | `30` | `2500 kbps` | Corner/PIP avatars and tight upload budgets |

* Clicking a quality chip applies a **sticky quality override** without overwriting or dirtying your active Connection Preset.
* Click **`Use preset quality`** to drop the override and return to the Connection Preset's saved quality snapshot.

## Part 4: Share Links, Privacy & Logs

* **Copy Link before going live:** You do not need to start streaming to send your partners their OBS URL. Click **`Copy Link`** as soon as your `Stream / URL` and `Password` are filled in.
* **Automatic stream privacy:** Once you click **`GO LIVE`**, the URL display automatically hides so you cannot leak your stream ID or password on stream. If you need the link again while live, use **`File → Copy Share Link`** in the top menu bar or right-click the **system tray icon → `Copy Share Link`**.
* **Logs & crash reports:** Open logs anytime via **`Help → Open Log Folder`**:
  * Runtime logs: `%LOCALAPPDATA%\SpoutPut\logs\spout-put-debug.log` (keeps the 4 most recent rolled logs).
  * Crash reports: `%LOCALAPPDATA%\SpoutPut\crashes` (`.json` summary + `.dmp` minidump).
* **Automatic update checks:** The status footer shows the installed version and quietly checks GitHub Releases about once every 24 hours (ignoring drafts and prereleases), showing **`You’re up to date`**, **`New version available: vX.Y.Z`** with a **Releases** link, or **`Update check unavailable`**. Checks send no settings, credentials, or media, and updates are never downloaded or installed automatically.

{% hint style="warning" %}
**Strip secrets before sharing logs.** Always remove any private passwords, stream keys, or full viewer URLs before pasting logs into a public bug report or Discord server.
{% endhint %}
