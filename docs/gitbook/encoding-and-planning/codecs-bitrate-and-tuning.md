---
description: "Choosing between AV1, H.264, and HEVC, understanding 30 vs 60 fps bitrate math, Mask Shoulder clamp, Long-Haul Pacing, and audio settings."
---

# Codecs, Bitrate, FPS & Tuning

Spout Put hands you full control over your encoder, codec, frame rate, and network smoothing. Picking the right combination keeps your avatar edges razor sharp while protecting your upload bandwidth and your partners' GPUs.

## Video Codecs & Hardware Compatibility Probe

Before guessing which codec works best for your group, open the **Settings** tab in Spout Put and click **Run Compatibility Check**. Spout Put tests your graphics card and reports real **HW Encode** and **HW Decode** support for **H.264**, **HEVC (H.265)**, and **AV1**.

Keep **Encoder** on **`Auto (Hardware, then Software)`** so Spout Put picks your GPU's hardware encoder (`NVENC`, `AMD AMF`, or `Intel Quick Sync`). If a viewer rejects your preferred codec, Spout Put's **automatic codec fallback** (`AV1 → HEVC → H.264`; legacy VP9/VP8 are never in the ladder) picks a compatible codec automatically.

| Codec | UI Label | Best Use Case & Hardware Notes |
| --- | --- | --- |
| **AV1** *(Default)* | `AV1 (experimental, auto fallback)` | **Best quality per Mbps** and cleanest alpha masks. Requires hardware AV1 encode (**RTX 40/50** or **RX 7000/9000**) to send smoothly; partners need **Built-in Spout Receiver** (with AV1 hardware decode on **RTX 30/40/50**, **RX 6600–9000**, or **Arc**) or **OBS 32+**. Automatically falls back along `AV1 → HEVC → H.264` if unsupported. |
| **H.264** | `H.264 (compatibility)` | **Universal compatibility** for older GPUs (GTX 10/16, RTX 20) or OBS 31–32 Browser Source receivers. Needs more bitrate than AV1 for soft alpha edges.<br>**4096 px NVENC limit:** H.264 NVENC caps width at **4096 px**. Because SBS doubles width, any base wider than `2048 px` (e.g., `2560×1440` → `5120 px`) cannot use H.264 NVENC. Spout Put automatically escalates H.264 SDP levels above Level 4.2 for valid packed frames up to `3840×1080`. |
| **HEVC (H.265)** | `HEVC (experimental; needs an H.265 viewer)` | High efficiency and wide GPU encode support (GTX 10+ / RX 5000+). Supported natively in Spout Put's **Built-in Spout Receiver** on Windows; Browser Source receivers must be on **OBS 33+** (older OBS builds fall back to H.264 or show black). |
| **VP9** *(Legacy)* | `VP9 (legacy, keep off)` | **Do not use.** Legacy upstream option with no hardware encode and excluded from the automatic codec fallback ladder. Always keep the legacy **Alpha** checkbox unchecked. |

---

## 30 fps vs. 60 fps & Bitrate Budgeting

### Why 30 fps Beats 60 fps on Tight Bitrates

At any fixed bitrate, **60 fps splits the same bit budget across twice as many frames**. In Side-by-Side (SBS) mode, the grayscale alpha mask occupies half of every frame and competes directly with color for those bits.

* **Hard-edged silhouettes** compress cheaply, while **soft particles, glows, and semi-transparent hair/skirts** consume far more bitrate.
* **Choose `30 fps`** when upload speed is constrained, when running 3+ partners, or when sharing art/UI windows—every frame gets 2× the bits, dramatically reducing alpha-edge blockiness and smear.
* **Choose `60 fps`** only when smooth rapid motion matters and you have generous upload headroom (e.g., `10,000–12,000+ kbps` per partner for 1080p SBS, or `6,000 kbps` for standard non-packed webcams/games).

### Upload Multiplication & `Packed Bitrate (1.5x)`

* **P2P multiplier:** Every watching partner receives a separate direct stream. `6,000 kbps × 3 partners = 18 Mbps` of upload **on top of** your Twitch/YouTube stream bitrate.
* **`Packed Bitrate (Auto-scale bitrate for packed mode 1.5x)`:** When enabled in **Encoding**, Spout Put automatically scales your chosen bitrate preset by `1.5×` while SBS packing is active to help compensate for the doubled `2W × H` pixel area. Disable it if you prefer exact manual control via **Bitrate Preset** or **Custom Bitrate**.

{% hint style="tip" %}
**Plan your group's bitrates in the browser:** Run a quick 1-minute upload check with the [Simple Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html), or enter everyone's GPU, VRAM, OBS version, and internet speeds in the [Advanced Collab & Hardware Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html) (also see the [GPU Capacity Matrix](hardware-capacity-and-calculators.md)).
{% endhint %}

---

## Mask Shoulder Clamp (Single Particle Layer)

Under **Live Tweaks**, Spout Put includes an opt-in checkbox labeled **`Mask Shoulder: Repair packed mask shoulder dimming (single particle layer)`** (off by default, toggles **live** even while streaming).

* **What it solves:** Video compression and 4:2:0/limited-range mask rounding can slightly attenuate semi-transparent particle or glow layers rendered over an opaque avatar, causing a subtle "dimmed shoulder" halo around opaque regions.
* **How it works:** It remaps packed alpha mask values from **`[0, 188]` → `[0, 255]`**.
* **Important trade-off (read before enabling):**
  * It restores full opacity for **one** translucent particle layer drawn over an opaque avatar; **stacked** translucent layers still erode.
  * Because the remap is global, **every legitimate translucent pixel with alpha `≥ 188` is forced 100% opaque**, and lower translucent alpha values (such as sheer fabric, veils, or glasses) become noticeably brighter/more solid.
  * Keep it **OFF** unless you see particle-shoulder dimming on a specific avatar setup and test it live while watching your preview.

---

## Long-Haul Send Pacing & Live Bitrate (`Live Tweaks`)

Under **Live Tweaks** (which stays unlocked while streaming), Spout Put provides **`Pace outgoing`** (**`Smooth bursts on long-haul links`**) with a **`Send buffer length`** control (recommended `50–250 ms`), plus live bitrate controls:

![Live Tweaks controls in Spout Put: Mask Shoulder, Pace outgoing, Send buffer length, and live bitrate adjustment](../.gitbook/assets/08-spout-put-live-tweaks.png)

* **Leave `Pace outgoing` OFF by default** for local or low-jitter regional collabs where lowest latency is best.
* **Turn ON** if a partner across the country or overseas sees periodic micro-stuttering even though CPU/GPU load and average bandwidth look fine.
* **How to tune `Send buffer length`:** Start at **`50 ms`** and step up toward **`150–250 ms`** only if bursts persist. Pacing trades a small, controlled buffer delay for steadier frame delivery.
* **Live Bitrate (`Current Bitrate` / `Set Bitrate` + `Apply`):** Adjusts video bitrate between `500–50,000 kbps` mid-stream without restarting. Takes effect immediately on the in-process Media Foundation hardware encoder (external FFmpeg child encoders do not support live bitrate changes).
* **Receive-Side Playback Buffer & Alpha Lift:** On the **Receive** tab, Spout Put uses a **smooth playback buffer** (`Global buffer`, default `30 ms`, `0–250 ms`) with per-card `Buffer override` so jittery connections render cleanly without slowing down low-latency partners, displays a live amber recommendation (`Buffer override` up to `250 ms`) on overseas/high-RTT links (`≥ 100 ms`), and defaults **Alpha lift** to `0.25` to protect soft Warudo hair/glow edges from compression clipping.

---

## Audio Settings (`Audio`)

Spout Put defaults **Audio Source** to prevent accidental Discord echo:

| Video Source | Default `Audio Source` | Default `Microphone / Input` |
| --- | --- | --- |
| **Spout2 (avatar apps)** | `No audio` | `No microphone` |
| **Camera / Webcam** | `No audio` | `No microphone` |
| **Window** | `Selected window/app audio` | `No microphone` |

* **Avoid double audio:** If your group talks on Discord, leave `Microphone / Input` on **`No microphone`** and keep Spout2/Camera audio disabled.
* **Live Mute:** If you do select a microphone, the **`Mute`** button beside the microphone dropdown works live while streaming without muting captured window/app audio.
* **Audio encoding (nested under `Audio`):** Defaults to **Opus, 48 kHz, stereo, 128 kbps** with **RED packet-loss protection enabled** (for VDO.Ninja).
  * **Opus bitrate & RED:** Adjustable from **`6–510 kbps`** across both channels (or `32–320 kbps` AAC for external outputs, default `128 kbps`). RED sends the preceding audio packet alongside the current one when negotiated by the receiver, roughly doubling audio bandwidth to recover isolated packet loss; receivers that decline RED receive plain Opus.
  * **Experimental PCM:** Uncompressed 16-bit audio (`48 kHz` mono / `768 kbps` or `32 kHz` stereo / `1,024 kbps`) for Chrome VDO.Ninja viewers when specifically required; Firefox falls back to Opus and does not use the PCM viewer link.
  * **Windows process audio sample rate:** Process capture prefers the default output device sample rate and automatically falls back to **`48 kHz`** for rates (such as `22.05 kHz`) that require fractional frames in a 10 ms capture buffer.

---

## First-Run Defaults, Encoder Policies & Packetization

### First-Run Defaults & Custom Resolutions

Fresh installs start with **Spout Put** defaults tuned for Side-by-Side (SBS) packed avatars (existing saved preferences always take precedence):

| Setting | First-Run Default | Notes |
| --- | --- | --- |
| **Resolution & FPS** | `1920 × 1080`, `60 fps` | Camera mode retains a separate `1080p30` preference. Custom sizes accept even widths `160–3840` and even heights `90–2160` (SBS doubles encoded width to `2W`; keep `W ≤ 2048` for H.264 NVENC). |
| **Video Bitrate** | `12,000 kbps` | Video target/ceiling before transport overhead (plus `1.5×` **Packed Bitrate** auto-scale when enabled). |
| **Encoder & Codec** | `Auto` + `AV1` (`Side-by-side horizontal` packing) | `0` B-frames, `~1 s` keyframes (`gop = fps`), no lookahead. |
| **Audio** | `48 kHz` stereo, `128 kbps` | Opus + RED for VDO.Ninja; AAC for SRT/RTMP/RTSP/UDP/RIST. Microphone stays `No microphone` until selected. |

### Encoder Backend Policies

**`Auto`** is vendor-neutral: it tries in-process hardware encoders first, then FFmpeg hardware children for the detected vendors (`NVENC` → `Quick Sync` → `AMF` on H.264), then falls back to software. Explicit **NVENC**, **AMD AMF**, **Intel QSV**, or **Software** selections are strict and report failure visibly rather than silently changing categories. Explicit **AMD AMF** runs through the FFmpeg AMF child encoder, so it also works on a host that registers no native AMD Media Foundation encoder; it fails visibly if FFmpeg AMF cannot start.

| Backend | Default Policy |
| --- | --- |
| **Windows Media Foundation H.264** | Baseline profile, CBR, low-latency mode, explicit zero B-frames; software mode uses low complexity and 1–4 workers (at most half the logical CPUs). |
| **FFmpeg NVIDIA NVENC** | `p4` preset, `ll` low-latency tune, `zerolatency 1`, CBR, single pass (`multipass disabled`), lookahead `0`, AQ off, `0` B-frames; H.264 adds `-delay 0`, forced IDRs, and AUDs. |
| **FFmpeg AMD AMF** | `lowlatency` usage, `balanced` quality, CBR with HRD (`-enforce_hrd 1`), `async_depth 1`; H.264 sets `constrained_baseline`, `0` B-frames, forced IDRs, AUDs, and header spacing. |
| **FFmpeg Intel Quick Sync** | `veryfast` preset, `async_depth 1`, `0` B-frames; H.264 disables lookahead (`-look_ahead 0`) and uses dynamic D3D11 hardware surface upload. |
| **Bundled LGPL Software** | `libopenh264` (H.264 fallback), `libkvazaar` (HEVC fallback), `libaom-av1` (`realtime`, `cpu-used 8`, `row-mt 1`, 0 lag, 1–4 workers), and legacy `libvpx-vp9` (`realtime`, `cpu-used 8`, 0 lag, all-keyframes in dual-track alpha). |
| **User-Supplied `libx264` / `libx265`** | Requires a custom user FFmpeg build (`--ffmpeg-path`); runs `veryfast` + `zerolatency`, `0` B-frames, `0` lookahead, and bounded worker threads (`pools` / `frame-threads=1` on `libx265`). |

### Packetization & Recovery

* **WebRTC / WHIP:** `1,200`-byte maximum RTP codec fragment (leaving headroom for RTP extensions, RTX, SRTP, UDP, and IP overhead). WHIP keeps `1,500 ms` sender repair history and a `500 ms` playback smoothing hint, with NACK/RTX/PLI negotiated per peer. Avoid B-frames so elementary packets match input timestamps in order.
* **SRT / UDP / RIST:** `1,316`-byte MPEG-TS packet payload. SRT and RIST default to a `200 ms` recovery buffer (`20–8,000 ms`).
* **RTSP:** `1,200`-byte muxer packet size; uses TCP by default unless `RTSP (UDP)` is selected.
