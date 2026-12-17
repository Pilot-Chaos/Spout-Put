---
description: "Step-by-step guide to streaming a transparent VTuber avatar over Spout2 with Side-by-Side (SBS) Alpha Packing and receiving partners in OBS Studio."
---

# Transparent Avatar (Spout2 + SBS Alpha)

Use this workflow to send your live VTuber model directly from your tracking app into partners' OBS Browser Sources with clean, green-screen-free transparency—and to receive your collab partners cleanly using `setup-spout-put.lua`.

## Prepare Your Avatar Software (Spout2)

Enable **Spout / Spout2 output** inside your avatar app and leave it running before configuring Spout Put.

{% tabs %}
{% tab title="VTube Studio" %}

1. Open VTube Studio Settings → **Camera / Output** settings.
2. Turn **Spout2 Config → Activate Spout2** **ON** (choose **Transparent Background** / hide background).
3. Look for `VTubeStudioSpout` in Spout Put's sender list.
   {% endtab %}

{% tab title="Warudo" %}

1. Enable **Spout Output** on your Warudo camera or output node (transparent background enabled).
2. Look for `Warudo Camera 1` (or your named Spout sender) in Spout Put.
3. Warudo's transparent background works automatically with Spout Put—no extra tweaks needed.
   {% endtab %}

{% tab title="VSeeFace / VNyan" %}

1. Enable **Spout2 output** in General Settings / Output Settings with transparent background active.
2. Select the active Spout2 sender in Spout Put.
3. Click **Refresh** in Spout Put if you enabled Spout2 after launching Spout Put.
   {% endtab %}
   {% endtabs %}

{% hint style="info" %}
**Spout2 is video-only.** Spout Put defaults Spout2 mode to no audio so you do not create voice echo alongside Discord. If you want to include a mic or audio mix, pick it explicitly under **Microphone / Input** or the **Audio** section.
{% endhint %}

---

## Part 1: Configure Spout Put (Sender Side)

{% stepper %}
{% step %}

### Select `Spout2 (avatar apps)` and your avatar sender

1. Set **Type** (under **Source**) at the top to **`Spout2 (avatar apps)`**.
2. Click your active avatar feed under **Select Spout2 Sender** (for example `VTubeStudioSpout` or `Warudo Camera 1`). If it does not appear, click **Refresh**.
3. Confirm **Selected Source Preview** shows your avatar app name and resolution (for example `1920x1080`).

{% endstep %}

{% step %}

### Set Stream / URL, Password, and Room settings

![Spout Put sender configuration — top half](../.gitbook/assets/02-spout-put-sender-top.png)

1. **Stream / URL:** Enter a unique stream ID for yourself (for example `PilotNocturneCollab`). **Every streamer in the collab must use a different stream name** or feeds will collide.
2. **Password:** Set a collab password so random viewers cannot join your stream link.
3. **Room settings:** Leave **Room** blank (or unchecked) unless your group intentionally uses VDO.Ninja director/room features.
4. **Save a preset:** Click **`Save preset...`** under **Presets** to store your stream ID, password, and encoding profile in one of your reusable slots.

{% endstep %}

{% step %}

### Pick Resolution, FPS, Bitrate, and Codec under `Encoding`

Expand **Encoding** and either click a quality chip (`Full-screen collab`, `Balanced`, or `Avatar overlay`) or set each field manually:

- **Resolution & FPS:** Choose `1920x1080` or `1280x720`. At a fixed bitrate, **30 fps always produces cleaner edges and alpha masks than 60 fps**; choose 60 fps only when you want smoother motion and have plenty of upload headroom.
- **Bitrate:** Remember that **upload multiplies per watching partner** (3 partners watching at `6000 kbps` = `18 Mbps` upload on top of your main Twitch/YouTube stream). Check your group's headroom with the [Simple Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) or [Advanced Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html), and see [Codecs, Bitrate, FPS & Tuning](../encoding-and-planning/codecs-bitrate-and-tuning.md).
- **Encoder:** Keep on **`Auto (Hardware, then Software)`**.
- **Video Codec:**
  - **`AV1 (experimental, auto fallback)`** — best quality per Mbps when your GPU supports AV1 encode (RTX 40/50, RX 7000/9000) and receivers can decode AV1 (OBS 32+ on RTX 30+/RX 6600+).
  - **`H.264 (compatibility)`** — safest universal fallback for older GPUs or OBS 31–32. _(Note: stick to 1080p or 720p with H.264 on NVIDIA—1440p packed is too wide for NVIDIA's H.264 encoder.)_
  - **`HEVC (experimental; needs an H.265 viewer)`** — high efficiency, requires **OBS 33+** on receiving PCs.

{% endstep %}

{% step %}

### Verify Alpha Packing is `Side-by-side horizontal` and `Alpha` is UNCHECKED

{% hint style="danger" %}
**Keep the `Alpha` checkbox UNCHECKED.** The `Alpha (Enable alpha-preserving encode)` checkbox is for the legacy transparency mode and does **not** work in OBS Browser Sources. Keep **Alpha Packing** set to **`Side-by-side horizontal (2x width, unpack at receiver)`** instead.
{% endhint %}

Optional tuning in **Encoding** and **Live Tweaks**:

![Spout Put sender configuration — bottom half, pacing, and Copy Link](../.gitbook/assets/03-spout-put-sender-bottom.png)

- **Packed Bitrate (in `Encoding`):** Optional `1.5x` auto-scale for the double-wide SBS frame.
- **Mask Shoulder (in `Live Tweaks`):** Leave unchecked by default. Enable `Repair packed mask shoulder dimming` only if single-layer translucent particle effects over an opaque avatar look eroded or cause a transparent hole in a model (adjustable live while streaming; see [Mask Shoulder tuning](../encoding-and-planning/codecs-bitrate-and-tuning.md#mask-shoulder-clamp-single-particle-layer)).
- **Pace outgoing (in `Live Tweaks`):** Leave off by default. If an overseas/long-haul partner sees micro-stuttering, enable **`Pace outgoing`** and adjust **`Send buffer length`** starting at `50 ms` (up to `250 ms`).

{% endstep %}

{% step %}

### Copy your viewer link and click `GO LIVE`

1. Click **`Copy Link`** and send the `https://vdo.ninja/?view=...` URL to your collab partners.
2. Click **`GO LIVE`**.
3. Once live, the URL hides automatically for stream privacy. If you need to copy it again mid-stream, use **`File → Copy Share Link`** (or the system tray icon).

{% endstep %}
{% endstepper %}

---

## Part 2: Receive Partners in OBS Studio or Streamlabs Desktop

* **Built-in Spout Receiver + One-Click Scene Setup:** Open the **Receive** tab, paste each partner's link, click **Activate**, and click **Setup all in OBS / Streamlabs** (or add `Spout2 Capture` manually with **Composite mode → `Default`**) so you never add per-source OBS Browser Source overhead or attach shader filters by hand. See [Built-in Spout Receiver & Auto Scene Setup](../obs-receiver/built-in-receiver.md).
* **Fallback (macOS, Linux, or Browser Source only):** Follow the steps below to run [`setup-spout-put.lua`](https://github.com/Pilot-Chaos/Spout-Put/blob/main/receiver/obs/setup-spout-put.lua) inside OBS to create Browser Sources with [`sbs-alpha-unpack.shader`](https://github.com/Pilot-Chaos/Spout-Put/blob/main/receiver/sbs-alpha-unpack.shader) and right-half cropping.

{% stepper %}
{% step %}

### Load `setup-spout-put.lua` in OBS

In OBS Studio, open **`Tools → Scripts`**, click **`+`** in the bottom-left, and select `setup-spout-put.lua` from the permanent folder where `sbs-alpha-unpack.shader` also lives.

![Loading setup-spout-put.lua via Tools → Scripts in OBS](../.gitbook/assets/04-obs-load-lua-script.png)

{% endstep %}

{% step %}

### Confirm `obs-shaderfilter` is active

Check the right-hand description panel inside the Scripts window:

![OBS Scripts panel showing missing/disabled obs-shaderfilter warning vs input fields](../.gitbook/assets/05-obs-script-shader-warning.png)

- If you see a **red `obs-shaderfilter` warning** and **Add sources** is disabled, install or enable Exeldro's `obs-shaderfilter` plugin from the displayed URL and **restart OBS**.
- Once there is no warning, continue.

{% endstep %}

{% step %}

### Paste each partner's link and click `Add sources`

1. Paste your partner's `https://vdo.ninja/?view=...` link into **VDO.Ninja viewer URL**.
2. Type a short **Input name** (for example their channel name).
3. Click **`Add sources`**, then repeat with the next partner's URL and name.

{% hint style="info" %}
**Re-running `Add sources` with the same name will not overwrite an existing source.** This protects your filters and crops. If a partner changes their password or URL, either double-click their existing `<name>1080` Browser Source and paste the new URL, or delete `<name>1080` and `<name>720` first before clicking `Add sources` again.
{% endhint %}

{% endstep %}

{% step %}

### Pick the canvas size source and add partners to your live scene

The script creates a dedicated **`Spout-Put`** scene containing two sources per partner—`<name>1080` (visible) and `<name>720` (hidden):

![Spout-Put scene with 1080 and 720 sources in OBS](../.gitbook/assets/06-obs-spout-put-scene.png)

- **1080 vs 720 matches _your_ OBS canvas size**, not your partner's stream resolution. Keep `<name>1080` if your OBS canvas is 1080p (delete `<name>720` if you like), or unhide `<name>720` and hide/delete `<name>1080` if your OBS canvas is 720p.
- **Match Browser Source FPS (optional resource saver):** The script defaults Browser Sources to 60 fps. Double-click a partner's source and set its FPS to `30` if they send at 30 fps.

Add your partners to your main streaming scene either way:

![Adding individual Browser Sources or the whole Spout-Put scene in OBS](../.gitbook/assets/07-obs-composited-avatars.png)

- **Individual sources:** In your live scene, choose **`+ → Browser → Add Existing → <name>1080`** (or Copy → Paste Reference from `Spout-Put` so the shader and crop stay attached).
- **Whole collab group at once:** Add **`+ → Scene → Spout-Put`** as a nested Scene Source.

{% endstep %}

{% step %}

### Remove or hide any `SELFTEST` source before going live

{% hint style="danger" %}
**Deactivate or delete `SELFTEST` before streaming.** If you tested your own link inside OBS, hide (eye icon OFF) or delete the `SELFTEST` source before the collab starts. Leaving it active wastes your GPU and upload bandwidth streaming your own avatar back to yourself.
{% endhint %}

{% endstep %}
{% endstepper %}

---

<details>
<summary>Quick 30-Second Pre-Collab Checklist (Transparent Avatar)</summary>

1. **Sender (Spout Put):** Spout2 sender selected · unique `Stream / URL` + `Password` · Group Codec/FPS/Bitrate set · `Alpha` checkbox **OFF** · `Alpha Packing` on **Side-by-side horizontal**.
2. **Share & Go Live:** `Copy Link` sent to partners · `GO LIVE` pressed (link auto-hides while live; copy anytime from `File → Copy Share Link`).
3. **OBS Receiver:** `obs-shaderfilter` loaded · every partner `<name>1080` (or `720`) source looks clean and transparent in `Spout-Put`.
4. **Peer Hygiene:** `SELFTEST` hidden or deleted · `Peers` count in Spout Put's footer matches the actual number of watching partners.

</details>
