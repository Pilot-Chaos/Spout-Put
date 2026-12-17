---
description: "Fallback / cross-platform Browser Source + sbs-alpha-unpack.shader setup, SBS wire format, shader controls, Debug views, and ghost-peer prevention."
---

# OBS Browser Source & Shader Setup (Fallback / macOS & Linux)

{% hint style="tip" %}
**Receiving on Windows?** Use the new [Built-in Spout Receiver & Auto Scene Setup](built-in-receiver.md) instead of Browser Sources. It cuts per-stream ingest cost roughly in half compared with Browser Sources, requires no `obs-shaderfilter` setup, and lets you duplicate sources across OBS scenes for free; the [December 7, 2026 Benchmark & 4-Hour Soak Report](https://github.com/Pilot-Chaos/Spout-Put/blob/main/docs/benchmarks/v0.3-2026-12-07/README.md) has the measured numbers. Keep this page for **macOS/Linux** hosts or anyone who prefers not to run the receiver app.
{% endhint %}

Spout Put can also deliver transparent avatars through an **ordinary OBS Browser Source**—no custom VDO.Ninja receiver plugin is required. Transparency works because the publisher packs color and alpha into one double-wide video frame, and [`sbs-alpha-unpack.shader`](https://github.com/Pilot-Chaos/Spout-Put/blob/main/receiver/sbs-alpha-unpack.shader) (via Exeldro's `obs-shaderfilter` plugin) restores the alpha channel inside OBS.

## How the Side-by-Side (SBS) Wire Format Works

One encoded frame carries both full-resolution color and a full-resolution grayscale opacity mask side by side (`2W × H` — for example, a `1920×1080` source packs into `3840×1080`, and a `1280×720` source packs into `2560×720`):

```text
encoded frame = 2W × H  (e.g., 3840×1080 for 1080p, 2560×720 for 720p)

+----------------------------------+----------------------------------+
|  LEFT half (W × H)               |  RIGHT half (W × H)              |
|  Colour, STRAIGHT alpha          |  Greyscale alpha mask            |
|  Normalized by publisher         |  R = G = B = alpha (chroma 128)  |
|  Transparent pixels = black      |  Black = 0%, White = 100%        |
+----------------------------------+----------------------------------+
```

* **Straight (unassociated) alpha contract:** Spout Put detects whether a Spout2 sender outputs premultiplied alpha and un-premultiplies automatically before packing, forcing fully transparent pixels to black so edges do not develop dark halos.
* **Why horizontal instead of vertical:** Both layouts carry identical pixel counts, but horizontal (`3840×1080`) keeps height well below 2160 decoder limits, stays inside H.264 NVENC's **4096 px** width ceiling for 1080p sources, and aligns the center seam cleanly on a 64-px CTU column boundary.

---

## Automated vs. Manual OBS Setup

Most streamers should use `setup-spout-put.lua`. Use the manual method only if you need a custom Browser Source resolution or want to inspect/rebuild a filter chain yourself.

{% tabs %}
{% tab title="Automated (setup-spout-put.lua)" %}

1. Make sure [obs-shaderfilter](https://obsproject.com/forum/resources/obs-shaderfilter.1736/) is installed and **OBS has been restarted**.
2. Download [`setup-spout-put.lua`](https://github.com/Pilot-Chaos/Spout-Put/blob/main/receiver/obs/setup-spout-put.lua) and [`sbs-alpha-unpack.shader`](https://github.com/Pilot-Chaos/Spout-Put/blob/main/receiver/sbs-alpha-unpack.shader), and keep them in the same permanent folder.
3. In OBS, open **`Tools → Scripts`**, click **`+`**, and load `setup-spout-put.lua`.
4. Paste the partner's `https://vdo.ninja/?view=...` URL, enter an **Input name**, and click **`Add sources`**.
5. OBS creates `<name>1080` (3840×1080, visible) and `<name>720` (2560×720, hidden) inside the **`Spout-Put`** scene, already configured with `SBS Alpha Unpack`, right-half cropping, and `Shutdown source when not visible`.

See [Transparent Avatar (Spout2 + SBS Alpha)](../setup-guides/transparent-avatar.md) for the full visual walkthrough.

{% endtab %}

{% tab title="Manual Browser Source + Shader" %}

Filter order matters: **`Browser Source → SBS Alpha Unpack → Crop right half`**.

1. **Create the Browser Source (`Sources → + → Browser`)** and paste your partner's `https://vdo.ninja/?view=...` URL.
2. **Size to the packed 32:9 aspect ratio** so the video fills the entire Browser Source texture with no margins or letterboxing:
   * For a 1080p sender: `3840 × 1080` (or `1920 × 540` if scaling down for a smaller source).
   * For a 720p sender: `2560 × 720`.
3. **Match FPS** (`Use custom frame rate`) to the sender (`30` or `60`) and check **`Shutdown source when not visible`**.
4. **Add the shader filter:** Right-click the Browser Source → **`Filters` → `+` (Effect Filters) → `User-defined shader`** (name it `SBS Alpha Unpack`).
5. Enable **Load shader text from file** and point it to [`sbs-alpha-unpack.shader`](https://github.com/Pilot-Chaos/Spout-Put/blob/main/receiver/sbs-alpha-unpack.shader) (or paste the shader contents into the text box).
6. **Leave `Use Effect File (.effect)` DISABLED (unchecked).** `sbs-alpha-unpack.shader` is a pixel shader only; `obs-shaderfilter` supplies the vertex shader and uniforms. Enabling `.effect` mode will fail to compile and render nothing.
7. **Crop off the right half:** A shader filter cannot resize a source, so crop the right 50% in OBS (hold **`Alt`** and drag the right edge to the center, use **Transform → Edit Transform → Crop Right**, or add a **Crop/Pad** filter *after* the shader).

{% endtab %}
{% endtabs %}

---

## Shader Controls Reference (`sbs-alpha-unpack.shader`)

In normal operation, the shader's default settings work out of the box.

| Control | Default | What It Does |
| --- | --- | --- |
| **Split point** | `0.500` | Horizontal UV split (`0.40–0.60`) between color (left) and mask (right). Only nudge if the video does not fill the Browser Source edge-to-edge. |
| **Expand limited-range alpha** | `Off` | Remaps BT.601 limited-range luma (`16–235` → `0–255`). Turn **ON** only if transparent areas look like a faint grey veil in **Alpha mask only** debug view. |
| **Un-premultiply colour** | `Off` | Escape hatch for pre-normalization streams only. Keep **OFF** for Spout Put—enabling it on straight alpha creates bright halos. |
| **Alpha gain** | `1.00` | Linearly scales mask opacity (`0.0–4.0`). |
| **Alpha lift (own coverage only)** | `0.00` | Smoothly boosts opacity where the mask already has coverage (`0.0–0.25` ramp) without inventing fog in transparent areas (`-1.0–1.0`). |
| **Blank right half** | `On` | Forces the unused right half to transparent `(0,0,0,0)` in normal mode before cropping. |
| **Debug view** | `Normal` | Switches between **Normal**, **Alpha mask only**, and **Colour half raw (as transmitted)** for fast diagnostics. |

### Using `Debug view` to Diagnose Issues

Before tweaking sliders blindly, switch **Debug view** inside the `SBS Alpha Unpack` filter properties:

| Debug View | Expected Result | What a Problem Means |
| --- | --- | --- |
| **`Alpha mask only`** | Crisp white silhouette on pure black background, no color. | **Grey background instead of black:** Limited-range mask is not expanded → turn **Expand limited-range alpha** ON.<br>**Offset/cropped silhouette:** Browser Source aspect ratio does not match the packed `32:9` video. |
| **`Colour half raw (as transmitted)`** | Unmodified avatar color on a flat black background, repeated on both halves. | **Seam/band at center split:** `Split point` needs nudging or source aspect is off.<br>**Darkened/faded edges in raw view:** Stream is premultiplied (legacy sender) → test **Un-premultiply colour**. |
| **`Normal`** | Clean transparent avatar with zero dark or bright halos. | **Dark/muddy edges:** Enable **Un-premultiply colour**.<br>**Bright glowing halos:** **Un-premultiply colour** is wrongly enabled—turn it OFF. |

---

## Mandatory: `Shutdown source when not visible` (Prevent Ghost Peers)

{% hint style="danger" %}
**Never uncheck `Shutdown source when not visible` on collab Browser Sources.** Leaving an inactive Browser Source alive keeps it connected to the sender as a **ghost peer**. The sender's Spout Put window will keep encoding and uploading a full stream to an invisible source—burning upload bandwidth, GPU cycles, and skewing the footer `Peers` count.
{% endhint %}

* `setup-spout-put.lua` enables **Shutdown source when not visible** automatically.
* If you add a webcam, screenshare, or manual avatar Browser Source by hand, always check **Shutdown source when not visible**.
* Remember that while testing or measuring a stream, the receiving Browser Source must actually be **visible in the active scene** (a shut-down source renders nothing).
