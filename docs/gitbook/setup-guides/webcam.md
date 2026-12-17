---
description: "Configure Spout Put to send a standard 16:9 webcam or capture card feed and add it manually as an OBS Browser Source."
---

# Webcam Setup (Non-Transparent)

Use this guide when sending or receiving a regular **16:9 webcam or capture-card feed** with no transparency. Spout Put processes your camera directly on your graphics card, keeping CPU and GPU overhead minimal.

{% hint style="danger" %}
**Two rules for non-transparent webcams:**

1. **Sender:** You **must** change **Alpha Packing** to **`Off`** (Spout Put defaults to side-by-side mode for VTubers; leaving it on sends your webcam on the left with a solid white box on the right).
2. **Receiver:** If receiving via **Built-in Spout Receiver** (Windows), keep **Sender packs SBS (2W x H)** **unchecked** and add the Spout source normally. If using OBS **Browser Sources** (macOS/Linux/fallback), do **not** run `setup-spout-put.lua` for a webcam link—add a normal OBS Browser Source manually instead.
   {% endhint %}

---

## Part 1: Configure Spout Put (Sender Side)

![Spout Put sender settings for a non-transparent webcam with Alpha Packing Off](../.gitbook/assets/09-webcam-sender-settings.png)

{% stepper %}
{% step %}

### Switch `Type` to `Camera / Webcam`

1. Open Spout Put and change **Type** (under **Source**) at the top to **`Camera / Webcam`**.
2. Set **Camera Resolution** (`1920x1080` or `1280x720`) and **Frame Rate** (`30 fps` or `60 fps`) to match your collab group's target.
3. Set **Microphone / Input** to **`No microphone`** if your group already talks in Discord or another voice app so partners do not hear double audio.

{% endstep %}

{% step %}

### Select your camera device

Click your webcam or capture card under **Select Camera / Webcam** and check **Selected Source Preview** to verify the requested resolution and frame rate.

- Windows usually allows only one app at a time to open a physical webcam. If your camera is missing or fails to open, close it in OBS/Discord/browsers and click **Refresh**.
- **Note:** If you encounter webcam sharing issues between OBS and Spout Put, you can add your webcam as a browser source to your own OBS to bypass the problem.

{% endstep %}

{% step %}

### Enter Stream / URL, Password, and optional preset

1. Type a unique **Stream / URL** name (every streamer in the collab needs a unique ID) and set a **Password**.
2. Leave **Room settings** and **Audio** unchecked unless your group specifically asks for them.
3. Click **`Save preset...`** under **Presets** if you want to reuse these settings later.

{% endstep %}

{% step %}

### Set webcam bitrate, codec, and turn `Alpha Packing` to `Off`

Because a standard webcam sends half the pixels of a side-by-side VTuber frame, it needs much less bitrate:

| Target             | Recommended Bitrate                         | Notes                                              |
| ------------------ | ------------------------------------------- | -------------------------------------------------- |
| **1080p @ 30 fps** | `Standard (4000 kbps)` or `Low (3000 kbps)` | Best balance for facecams and corner boxes         |
| **720p @ 30 fps**  | `Economy (2500 kbps)`                       | Lightest upload footprint                          |
| **1080p @ 60 fps** | `Medium (6000 kbps)`                        | Do not use 12,000+ kbps VTuber presets for webcams |

{% hint style="info" %}
**Watch the top preset chips:** Clicking `Full-screen collab` or `Balanced` loads VTuber defaults (including 12,000 kbps on Full-screen collab). If you click one, lower **Bitrate** afterward to `3000–6000 kbps`. Because upload still multiplies per watching partner, verify your group's headroom in the [Simple Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) or [Advanced Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html).
{% endhint %}

1. Keep **Encoder** on **`Auto (Hardware, then Software)`**.
2. Match your group's **Video Codec** (`AV1`, `H.264`, or `HEVC` for OBS 33+ receivers).
3. Leave **Alpha** (`Enable alpha-preserving encode`) **UNCHECKED**.
4. Set **Alpha Packing** to **`Off`**.

{% endstep %}

{% step %}

### Optional long-haul pacing, `Copy Link`, and `GO LIVE`

1. Leave **Live Tweaks → Pace outgoing** off unless a distant partner reports micro-stuttering (adjust **Send buffer length** starting at `50 ms`, up to `250 ms`).
2. Click **`Copy Link`** and send the viewer URL to your partners, then click **`GO LIVE`**.
3. While live, the link hides automatically for stream privacy; copy it again anytime via **`File → Copy Share Link`**.

{% endstep %}
{% endstepper %}

---

## Part 2: Receive a Webcam Partner in OBS

* **Windows (recommended):** Paste the link into Spout Put's **Receive** tab (with **Sender packs SBS (2W x H)** **off**) and add it to OBS/Streamlabs via **Automatic Scene Setup** or **Spout2 Capture**. See [Built-in Spout Receiver & Auto Scene Setup](../obs-receiver/built-in-receiver.md).
* **macOS / Linux / Browser Source fallback:** Follow the manual Browser Source steps below.

![Adding a manual OBS Browser Source at 1920x1080 with matched FPS and Shutdown source when not visible checked](../.gitbook/assets/10-obs-manual-browser-source.png)

{% stepper %}
{% step %}

### Add a standard Browser Source

In OBS **Sources**, click **`+` → `Browser`**, give it your partner's name (for example `PartnerCam`), and click **OK**.

{% endstep %}

{% step %}

### Paste the URL and fix the 800×600 default size

1. Paste your partner's `https://vdo.ninja/?view=...` link into **URL**.
2. Change **Width** and **Height** from OBS's `800 × 600` default to **`1920 × 1080`** (or **`1280 × 720`** if they send 720p).

{% endstep %}

{% step %}

### Match FPS and enable `Shutdown source when not visible`

1. Check **Use custom frame rate** and set **FPS** to match your partner's sender FPS (`30` or `60`). Leaving it at `30` when they send `30` saves GPU/CPU work.
2. Check **`Shutdown source when not visible`** and click **OK**. This closes the WebRTC connection whenever the source is hidden or on another scene, preventing wasted upload and ghost peers.
3. Resize or mask the webcam freely in your OBS scene—do **not** attach `sbs-alpha-unpack.shader`.

{% endstep %}
{% endstepper %}

---

<details>
<summary>Quick 30-Second Pre-Collab Checklist (Webcam)</summary>

1. **Sender Source:** `Type` on `Camera / Webcam` · camera selected · resolution/FPS matched · `No microphone` selected if using Discord.
2. **Sender Encoding:** `3000–4000 kbps` (or `6000 kbps` max for 1080p60) · `Alpha` **OFF** · `Alpha Packing` set to **`Off`**.
3. **Share & Go Live:** `Copy Link` sent to partners · `GO LIVE` pressed.
4. **OBS Receiver:** Added manually via `Sources → + → Browser` (never the Lua script) · `1920×1080` (or `1280×720`) · FPS matched · `Shutdown source when not visible` checked.

</details>
