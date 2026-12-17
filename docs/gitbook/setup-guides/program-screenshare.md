---
description: "Share drawing apps, creative programs, or game windows with low 3D GPU load (<3% typical)—including adding a second Send tab alongside your VTuber avatar in the same Spout Put window."
---

# Program & Window Screenshare

Use this workflow to share Clip Studio Paint, Photoshop, Blender, a browser, or a game window. Spout Put's **GPU-accelerated window capture** keeps CPU/RAM overhead low and typical 3D GPU engine load under **3%** on tested hardware—light enough to click **`+ New sender`** in the same Spout Put window and stream a program window right alongside your transparent avatar for co-working art collabs.

{% hint style="danger" %}
**Two rules for program screenshares:**
1. **Sender:** Change **Alpha Packing** to **`Off`** and leave **Alpha** unchecked (otherwise receivers see your window on the left and a solid white box on the right).
2. **Receiver:** On Windows, paste the link into Spout Put's **Receive** tab (with **Sender packs SBS (2W x H)** **off**) and add via **Automatic Scene Setup** or **Spout2 Capture**. If using OBS **Browser Sources** (macOS/Linux/fallback), add a normal Browser Source manually—do **not** run `setup-spout-put.lua` or attach `sbs-alpha-unpack.shader`.
{% endhint %}

---

## Part 1: Configure Spout Put (Sender Side)

![Spout Put Window capture configuration with isolated app audio and Alpha Packing Off](../.gitbook/assets/11-window-screenshare-sender.png)

{% stepper %}
{% step %}

### Keep `Type` on `Window` and select your app

1. Leave **Type** (under **Source**) at the top set to **`Window`**.
2. Click your target program under **Select Game/Window** (click **Refresh** if you opened the app afterward).
3. **Do not minimize the target window:** Windows stops painting frames for minimized windows. Leaving the app open behind another window or on a second monitor works fine.

{% endstep %}

{% step %}

### Set a unique `Stream / URL` (especially for multi-share)

1. Enter a unique **Stream / URL** and **Password**.
2. **Co-working art collab tip:** If you are already sending your VTuber avatar, click **`+ New sender`** to add another Send tab in the same window, use a distinct stream ID for each (for example `NameAvatar` and `NameArtCanvas`), and save each as its own Connection Preset slot. Launch a second Spout Put window only if you specifically want separate windows.

{% endstep %}

{% step %}

### Verify `Audio Source` (No Discord Echo)

* **Apps or games with sound:** In `Window` mode, Spout Put defaults **Audio Source** (inside the **Audio** section) to **`Selected window/app audio`**, isolating only that program's sound so partners do not hear Discord echo.
* **Silent art / co-working shares:** Expand **Audio** and switch **Audio Source** to **`No audio`** if you do not need app sound at all.

{% endstep %}

{% step %}

### Tune Resolution, FPS, Bitrate, and turn `Alpha Packing` to `Off`

| Use Case | Recommended Settings | Why |
| --- | --- | --- |
| **Drawing apps, UI & text** | `1920x1080` · **`30 fps`** · `Low (3000 kbps)` or `Standard (4000 kbps)` | Every frame gets 2× the bits of 60 fps, keeping thin brushstrokes and menus razor sharp. |
| **Fast-motion games** | `1920x1080` · **`60 fps`** · `Medium (6000 kbps)` (or `1280x720` @ `3000–4000 kbps`) | Smooth motion without excessive upload cost per partner. |

*(Running a second Spout Put instance for a screenshare adds to your per-partner upload—check total upload headroom in the [Simple Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) or [Advanced Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html).)*

1. Keep **Encoder** on **`Auto (Hardware, then Software)`**.
2. Match your group's **Video Codec** (`AV1` gives the sharpest UI text at low bitrates; `HEVC` requires OBS 33+; `H.264` works everywhere).
3. Leave **Alpha** unchecked and set **Alpha Packing** to **`Off`**.

{% endstep %}

{% step %}

### Optional pacing, `Copy Link`, and `GO LIVE`

1. Leave **Live Tweaks → Pace outgoing** off unless distant partners notice choppy cursor motion (`50 ms` **Send buffer length** starting point).
2. Click **`Copy Link`**, share it with your partners, and click **`GO LIVE`**.
3. Use **`File → Copy Share Link`** if you need the URL again while live.

{% endstep %}
{% endstepper %}

---

## Part 2: Receive a Screenshare in OBS

* **Windows (recommended):** Paste the link into Spout Put's **Receive** tab (with **Sender packs SBS (2W x H)** **off**) and use **Automatic Scene Setup** or **Spout2 Capture**. See [Built-in Spout Receiver & Auto Scene Setup](../obs-receiver/built-in-receiver.md).
* **macOS / Linux / Browser Source fallback:** Follow the manual Browser Source steps below.

![Adding a manual OBS Browser Source at 1920x1080 with matched FPS and Shutdown source when not visible checked](../.gitbook/assets/10-obs-manual-browser-source.png)

{% stepper %}
{% step %}

### Create a normal Browser Source

In OBS **Sources**, click **`+` → `Browser`**, name it (for example `PartnerArtCanvas`), and click **OK**.

{% endstep %}

{% step %}

### Set URL, `1920×1080` size, matched FPS, and shutdown rule

1. Paste your partner's `https://vdo.ninja/?view=...` URL.
2. Set **Width** to `1920` and **Height** to `1080` (or `1280 × 720` for 720p shares) instead of OBS's default `800 × 600`.
3. Match **Use custom frame rate** to the sender (`30` for art/UI shares so OBS doesn't waste GPU rendering duplicate frames, or `60` for games).
4. Check **`Shutdown source when not visible`** and click **OK**.

{% endstep %}

{% step %}

### Crop out toolbars if desired

Hold **`Alt`** and drag the edges of the Browser Source in your OBS preview to crop out your partner's toolbars and show only their drawing canvas. Do **not** attach `sbs-alpha-unpack.shader`.

{% endstep %}
{% endstepper %}

---

<details>
<summary>Quick 30-Second Pre-Collab Checklist (Program Screenshare)</summary>

1. **Sender Source:** `Type` on `Window` · target app selected and **not minimized** · unique `Stream / URL` if running a 2nd instance · `Audio Source` on `Selected window/app audio` (or `No audio`).
2. **Sender Encoding:** `3000–4000 kbps` at `1080p30` for art/UI (or `6000 kbps` max at `1080p60`) · `Alpha` **OFF** · `Alpha Packing` set to **`Off`**.
3. **Share & Go Live:** `Copy Link` sent · `GO LIVE` pressed.
4. **OBS Receiver:** Added manually via `Sources → + → Browser` (never the Lua script) · `1920×1080` (or `1280×720`) · FPS matched · `Shutdown source when not visible` checked.

</details>
