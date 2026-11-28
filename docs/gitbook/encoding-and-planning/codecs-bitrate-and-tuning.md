---
description: "Choosing between AV1, H.264, and HEVC, understanding 30 vs 60 fps bitrate math, Mask Shoulder clamp, Long-Haul Pacing, and audio settings."
---

# Codecs, Bitrate, FPS & Tuning

Spout Put hands you full control over your encoder, codec, frame rate, and network smoothing. Picking the right combination keeps your avatar edges razor sharp while protecting your upload bandwidth and your partners' GPUs.

## Video Codecs

Keep **Encoder** on **`Auto (Hardware, then Software)`** so Spout Put picks your GPU's hardware encoder (`NVENC`, `AMD AMF`, or `Intel Quick Sync`).

| Codec | UI Label | Best Use Case & Hardware Notes |
| --- | --- | --- |
| **AV1** *(Default)* | `AV1 (experimental, auto fallback)` | **Best quality per Mbps** and cleanest alpha masks. Requires hardware AV1 encode (**RTX 40/50** or **RX 7000/9000**) to send smoothly; partners need **OBS 32+** and AV1 hardware decode (**RTX 30/40/50**, **RX 6600–9000**, or **Arc**). Falls back to H.264 if unsupported. |
| **H.264** | `H.264 (compatibility)` | **Universal compatibility** for older GPUs (GTX 10/16, RTX 20) or OBS 31–32 receivers. Needs more bitrate than AV1 for soft alpha edges.<br>**4096 px NVENC limit:** H.264 NVENC caps width at **4096 px**. Because SBS doubles width, any base wider than `2048 px` (e.g., `2560×1440` → `5120 px`) cannot use H.264 NVENC. Spout Put automatically escalates H.264 SDP levels above Level 4.2 for valid packed frames up to `3840×1080`. |
| **HEVC (H.265)** | `HEVC (experimental; needs an H.265 viewer)` | High efficiency and wide GPU encode support (GTX 10+ / RX 5000+), **but requires OBS 33+ on every receiving PC**. Older OBS Browser Sources cannot decode H.265 and fall back to H.264 or show black. |
| **VP9** *(Legacy)* | `VP9 (legacy, keep off)` | **Do not use.** Legacy upstream option with no hardware encode and no OBS Browser Source SBS benefit. Always keep the legacy **Alpha** checkbox unchecked. |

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

---

## Mask Shoulder Clamp (Single Particle Layer)

Under **Encoding**, Spout Put includes an opt-in checkbox labeled **`Mask Shoulder: Repair packed mask shoulder dimming (single particle layer)`** (off by default, toggles **live** even while streaming).

* **What it solves:** Video compression and 4:2:0/limited-range mask rounding can slightly attenuate semi-transparent particle or glow layers rendered over an opaque avatar, causing a subtle "dimmed shoulder" halo around opaque regions.
* **How it works:** It remaps packed alpha mask values from **`[0, 188]` → `[0, 255]`**.
* **Important trade-off (read before enabling):**
  * It restores full opacity for **one** translucent particle layer drawn over an opaque avatar; **stacked** translucent layers still erode.
  * Because the remap is global, **every legitimate translucent pixel with alpha `≥ 188` is forced 100% opaque**, and lower translucent alpha values (such as sheer fabric, veils, or glasses) become noticeably brighter/more solid.
  * Keep it **OFF** unless you see particle-shoulder dimming on a specific avatar setup and test it live while watching your preview.

---

## Long-Haul Send Pacing (`Advanced`)

Under **Advanced**, Spout Put provides **`Pace outgoing video (smooths bursts on long-haul links)`** with a **`Pacing queue bound`** slider (`50–250 ms`).

* **Leave OFF by default** for local or low-jitter regional collabs where lowest latency is best.
* **Turn ON** if a partner across the country or overseas sees periodic micro-stuttering even though CPU/GPU load and average bandwidth look fine.
* **How to tune:** Start at **`50 ms`** and step up toward **`150–250 ms`** only if bursts persist. Pacing trades a small, controlled buffer delay for steadier frame delivery.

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
* **Audio encoding (nested under `Audio`):** Defaults to **Opus, 48 kHz, stereo, 192 kbps** with **RED packet-loss protection enabled** (for VDO.Ninja). Leave RED enabled unless debugging an unusual receiver; use **Experimental PCM** only for Chrome viewers when uncompressed audio is specifically required (Firefox does not support the PCM viewer link).
