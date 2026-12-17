---
description: "Install Spout Put, choose the OBS Studio / Streamlabs Desktop or Browser Source receiver path, learn the collapsible UI sections, and save reusable Connection and Quality presets."
---

# Installation, UI & Presets

This page covers installing Spout Put, setting up the OBS Studio or Streamlabs Desktop receiver (or the Browser Source fallback for macOS/Linux), navigating the collapsible interface, and using Connection Presets and Quality Override chips so you never leak a link or overwrite a partner's room settings.

## Part 1: Download & Install

{% stepper %}
{% step %}

### Extract the release kit into a permanent folder

Right-click the downloaded [latest Spout Put release kit](https://github.com/Pilot-Chaos/Spout-Put/releases/latest) `.zip` and extract it to a permanent location you will not clean up later (for example `Documents\SpoutPut\` or `C:\SpoutPut\`).

![Extracting the Spout Put release kit into a permanent folder](../.gitbook/assets/01-extract-and-install.png)

{% hint style="warning" %}
**Do not extract into your `Downloads` folder.** If you use the Browser Source fallback, OBS stores the exact folder path to `setup-spout-put.lua` and `sbs-alpha-unpack.shader`. If you delete or move that folder later, transparency stops working in OBS.
{% endhint %}

{% endstep %}

{% step %}

### Install Spout Put (`spout-put-setup.exe`)

Run `spout-put-setup.exe` to install the Spout Put desktop application.

* The Windows installer bundles built-in LGPL FFmpeg and the **Built-in Spout Receiver** (`spout-put-receiver.exe`), registers an inbound Windows Firewall rule for the installed executable, and ships as a signed release binary.
* If you run a **portable** copy instead of the installer, Windows may prompt you to allow network access on first launch.

{% endstep %}

{% step %}

### Set up OBS / Streamlabs receiving

* **Windows hosts (recommended):** Use Spout Put's **Receive** tab + **Built-in Spout Receiver** (`Spout2 Capture` in OBS Studio or Streamlabs Desktop). In OBS, install the [Spout2 Plugin for OBS](https://obsproject.com/forum/resources/spout2-plugin-for-obs.1150/) if you don't have it yet; Streamlabs Desktop includes Spout2 Capture by default. You do **not** need `obs-shaderfilter`.
* **Browser Source fallback (macOS/Linux, or if you prefer Browser Sources):** Install Exeldro's free [obs-shaderfilter plugin](https://obsproject.com/forum/resources/obs-shaderfilter.1736/) and **restart OBS** before loading `setup-spout-put.lua`. Keep [`setup-spout-put.lua`](https://github.com/Pilot-Chaos/Spout-Put/blob/main/receiver/obs/setup-spout-put.lua) and [`sbs-alpha-unpack.shader`](https://github.com/Pilot-Chaos/Spout-Put/blob/main/receiver/sbs-alpha-unpack.shader) side by side in the same permanent folder without renaming either file; the Lua script reads `sbs-alpha-unpack.shader` from its own directory automatically.
* You do **not** need either OBS plugin if you are only **sending** a feed.

{% endstep %}
{% endstepper %}

## Part 2: Navigating the Spout Put UI

Spout Put has three top-level workspace areas in one window—**Send tabs** (with `+ New sender` for up to **8 isolated senders**), the **Receive** tab, and the **Settings** tab.

![Spout Put window showing multiple Send tabs with live status chips alongside the Receive and Settings tabs](../.gitbook/assets/19-multistream-sender-tabs.png)

### Top-Level Tabs

* **Send tabs (`+ New sender`):** Send your avatar, webcam, and a game/art window at the same time from **one window** (up to **8** independent sender tabs, each running independently so a heavy game or shader never stalls your avatar), with live status chips right on each tab.
* **Receive tab:** Pull partners' VDO.Ninja streams straight into Spout Put, hardware-decode them on your GPU, and send them into OBS Studio or Streamlabs Desktop via **Spout2 Capture**—avoiding per-source OBS Browser Source overhead. See [Built-in Spout Receiver & Auto Scene Setup](../obs-receiver/built-in-receiver.md).
* **Settings tab:** Run the one-click **Hardware Codec Compatibility** probe (`H.264`, `HEVC`, `AV1` encode/decode) and configure **Automatic Scene Setup** for OBS Studio (WebSocket) or Streamlabs Desktop (Third Party Connections).
* **Top Status Strip:** Always visible above the tabs, showing each `Send` slot's live chip alongside an aggregate **`Receive:`** chip (`LIVE` / `WARN` / `FAILED`). Clicking a `Send` chip jumps to that sender; clicking `Receive:` switches to the **Receive** tab and scrolls straight to the first failed or warned card.

### Always-Visible Controls (Inside Each Send Tab)

Inside each **Send** tab, Spout Put splits controls between an **always-visible live area** and **five collapsible sections** (`Room settings`, `Audio`, `Encoding`, `Advanced`, `Live Tweaks`) whose open/closed states persist across launches.

* **Source & Device Picker:** Set **Type** to `Window`, `Camera / Webcam`, or `Spout2 (avatar apps)`, pick your microphone/input (`Mute` stays usable while live), and preview the selected feed in **Selected Source Preview**.
* **Presets Bar:** One-click saved preset slots above `Stream / URL`.
* **Stream / URL & Password:** Your unique stream ID (or pasted VDO.Ninja URL) and stream password.
* **GO LIVE & Link Controls:** `GO LIVE`, `Copy Link`, `Open Link`, live audio meters, and the **Connection Health** footer (`Drops/encode/video/audio send: <Drops> (<rate>/s, <N> of them stalled) / <encode> / <video send> / <audio send>`).

### Connection Health Footer Glossary

| Counter | Meaning |
| --- | --- |
| **`Drops` (`rate/s`)** | Total dropped video frames and recent drop rate. |
| **`N of them stalled`** | Subset of dropped frames discarded because their scheduled output slot expired while waiting (e.g., during a lock or reconfiguration) rather than encoding late. |
| **`encode`** | Video encode failures plus encode timeouts. |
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
| **Audio** | Closed | `Audio Source` (`Selected window/app audio`, `Default output mix`, `Communications output (VOIP)`, `Selected microphone/input`, `No audio`), gains, limiter, and nested **Audio encoding** (audio quality & bitrate settings—defaults work great). |
| **Encoding** | Open | Quality override chips, `Resolution`, `FPS`, `Bitrate`, `Encoder`, `Video Codec`, `Alpha`, `Alpha Packing`, `Packed Bitrate`, `Alpha Background`, and FFmpeg overrides. |
| **Advanced** | Closed | External output protocols (`WHIP`, `SRT`, `RTMP`, `UDP`, `RIST`, `RTSP`) and Remote Control API settings. |
| **Live Tweaks** | Open | Controls that stay active while live: `Mask Shoulder`, `Pace outgoing` + `Send buffer length`, `Current Bitrate`, and `Set Bitrate` + `Apply` (change bitrate live without stopping your stream on hardware encoders). |

![Spout Put Live Tweaks section unlocked while streaming with automatic link hiding](../.gitbook/assets/08-spout-put-live-tweaks.png)

## Part 3: Presets & Quality Chips

Spout Put uses two layered preset bars so you can switch collab groups with one click while still adjusting quality on the fly without overwriting saved group credentials.

### Saved Presets (`Presets`)

* **What they store:** `Stream / URL`, `Room`, `Password`, `Label`, `Audio Source`, microphone choice, **plus** a snapshot of `Resolution`, `FPS`, `Bitrate`, and `Encoder`.
* **Slots & shortcuts:** Starts with **6 slots** and reveals `Add slots` when full (grows in batches of 6 up to **24 slots**). Press **`Ctrl+1` through `Ctrl+9`** to load slots 1–9 instantly.
* **Managing slots:** Click `Save preset...` to save into the next empty slot (or confirm overwriting an existing one). Right-click any slot to **Rename**, **Overwrite**, **Clear**, or remove trailing empty slots.
* **Dirty indicator (`*`):** Look at the status line above `GO LIVE` (`Going live as <preset> · <quality>`). An asterisk (`*`) on the preset name means you changed a setting since loading it.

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
* **Logs, Support Bundle & Crash Reports:** Open logs anytime via **`Help → Open Log Folder`**, or click **`Help → Export Support Bundle...`** to package sanitized diagnostics and recent logs (passwords and viewer tokens automatically redacted) for troubleshooting:
  * Runtime logs: `%LOCALAPPDATA%\SpoutPut\logs\spout-put-debug.log` (keeps the 4 most recent rolled logs, plus per-card receiver logs).
  * Crash reports: `%LOCALAPPDATA%\SpoutPut\crashes` (`.json` summary + `.dmp` minidump).
  * Privacy details: See [PRIVACY.md](https://github.com/Pilot-Chaos/Spout-Put/blob/main/PRIVACY.md) for what stays local vs. what touches the network.
* **Closing & system tray:** Closing the window quits Spout Put unless **View → Minimize To Tray On Close** is enabled; then the window hides to the system tray and your streams keep running. If the system tray is unavailable, that option is disabled, and a close-to-tray request keeps the window open with a notice instead of stopping live streams; use **File → Quit** to exit.
* **Automatic update checks:** The status footer shows the installed version and quietly checks GitHub Releases about once every 24 hours (ignoring drafts and prereleases), showing **`You’re up to date`**, **`New version available: vX.Y.Z`** with a **Releases** link, or **`Update check unavailable`**. Checks send no settings, credentials, or media, and updates are never downloaded or installed automatically.

{% hint style="warning" %}
**Strip secrets before sharing logs.** Always remove any private passwords, stream keys, or full viewer URLs before pasting logs into a public bug report or Discord server.
{% endhint %}
