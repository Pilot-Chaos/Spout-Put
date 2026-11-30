---
description: "How Spout Put improves on upstream game-capture with zero-copy GPU shaders, optimized CPU/encoder pipelines, no OBS chroma-key filters, and major GPU/VRAM savings over VTube Studio VNet Collab."
---

# Spout Put vs. Game Capture & VTS Collab

**Spout Put** is forked from Steve Seguin's open-source [steveseguin/game-capture](https://github.com/steveseguin/game-capture). While upstream `game-capture` is a general-purpose, cross-platform VDO.Ninja capture tool, **Spout Put** focuses specifically on **Windows GPU-resident video pipelines**, **hardware-encoded Side-by-Side (SBS) alpha**, and **zero-hassle OBS Browser Source receiving** for VTuber and streamer collabs.

If you are deciding between upstream `game-capture`, **Spout Put**, or **VTube Studio's VNet Multiplayer Collab DLC**, this page breaks down the architectural differences and resource tradeoffs.

---

## 1. Spout Put vs. `Game-Capture`

| Area                                 | `Game-Capture` (`0.2.68`)                                                                                                                           | Spout Put                                                                                                                                    |
| ------------------------------------ | --------------------------------------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------- |
| **Avatar transparency**              | Supports Chroma background color-keying, legacy dual-track alpha (for the native OBS receiver plugin), or H.264 browser-alpha packing.              | **GPU-resident Side-by-Side (SBS) Alpha Packing** (`2W × H` color + opacity mask), unpacked inside any ordinary **OBS Browser Source**.      |
| **Hardware codec support for alpha** | Browser-alpha packing is H.264-only; true dual-track alpha uses CPU software encoding, and chroma mode requires green/magenta key filtering in OBS. | Works over **hardware AV1, H.264, and HEVC** (OBS 33+) with no receiver plugin needed.                                                       |
| **Spout2, Window & Camera GPU path** | Copies frames through system RAM on several paths (higher CPU/RAM load and page-fault churn).                                                       | **Keeps frames on your graphics card** end-to-end across Spout2 (`RGBA` + `BGRA`), Window, and Camera capture.                               |
| **AV1 & HEVC encoding path**         | Runs a separate background FFmpeg process (`ffmpeg.exe`) fed over system RAM.                                                                       | **Built-in** hardware AV1, HEVC, and H.264 encoding directly on your GPU.                                                                    |
| **OBS receiving workflow**           | Manual Browser Source setup + manual chroma/color-key tuning per partner.                                                                           | Automated **`setup-spout-put.lua`** builds a dedicated `Spout-Put` scene with pre-configured sources and settings.                           |
| **Streamer QoL & tuning**            | Single long form with manual fields.                                                                                                                | Collapsible sections, **Presets**, **Quality Chips**, **Live Tweaks** (`Mask Shoulder`, `Pace outgoing`, live bitrate), and auto URL hiding. |

{% hint style="info" %}
**Legacy `Alpha` / VP9 note:** Upstream's legacy dual-track VP9 checkbox remains disabled in Spout Put's recommended workflows—it has no hardware encode and no Browser Source compositing support. Always leave **Alpha** unchecked and use **Alpha Packing: Side-by-side horizontal** for avatars.
{% endhint %}

---

## 2. Keeping Capture & Encoding on Your Graphics Card

Copying high-frame-rate video back and forth between your graphics card and system RAM eats CPU time and causes lag spikes—especially at `1080p60`. Spout Put keeps capture, transparency packing, and hardware encoding on your graphics card end-to-end so your game, tracking app, and OBS stay smooth.

### 30-Minute Side-by-Side Resource Benchmark (`Spout Put 0.2.80` vs. `Game Capture 0.2.68`)

Measured concurrently across `1,785 s` (`358` samples at `5 s` intervals) with both GUI apps streaming the same live **Warudo** Spout2 `1920×1080` avatar simultaneously into **OBS Studio `33.0.1`** (`1920×1080` → `3840×1080` H.264, `60 fps`, `9,000 kbps` target, **NVIDIA H.264 Encoder MFT**). Upstream Game Capture `0.2.68` (current upstream release) only supports packed alpha with H.264, so H.264 is the only apples-to-apples packed comparison—Spout Put's direct in-process AV1 and HEVC packed paths have no upstream packed equivalent.

- **Test Host:** Windows 11 Pro N (`10.0.26200`, Build `26200`) · **AMD Ryzen 9 5900XT** (`16C / 32T`) · **NVIDIA GeForce RTX 5070 Ti** (`16 GB VRAM`, driver `617.42`) · **64 GB RAM** · **OBS Studio `33.0.1`**

| Metric | Spout Put `0.2.80` (SBS H.264) | Game Capture `0.2.68` (Browser Alpha H.264) |
| --- | ---: | ---: |
| **CPU % (32 threads) — Median / Max** | **0.34% / 0.53%** | 2.51% / 3.30% |
| **Cumulative CPU time (30 min)** | **3.2 core-min** (`193.9 s`) | 24.6 core-min (`1,474.0 s`) |
| **Active / Private RAM (Median)** | **210.9 MB / 324.1 MB** | 315.9 MB / 451.9 MB |
| **Live FPS (`08:48` post-run)** | **60.0 fps** | 37.2 fps |
| **Dropped frames (`08:48` post-run)** | **7** (`0.0/s`) | 33,060 (`22.4/s`) |
| **Task Manager page faults (lifetime)** | **231,332** | 557,091,446 |

_Caveats: Both apps shared the same GPU and NVENC hardware simultaneously; `GPU engine sum` (`16.67%` vs. `15.94%` median) adds 3D, VideoEncode, Copy, and other GPU engines (not the Task Manager 3D-only percentage) and reflects concurrent runs rather than isolated solo tests. Page faults are lifetime Task Manager counters: upstream `0.2.68` does not route RGBA Spout2 textures directly on the GPU, so Warudo's RGBA feed falls back to per-frame system-RAM staging (consistent with the `557M` page-fault storm and downstream drops), whereas Spout Put routes RGBA directly on the GPU. Neither app used a separate legacy VP9 alpha track; both sent one packed H.264 stream at `~18.73 KB/frame` (`9,000 kbps @ 60 fps` CBR), so Game Capture's lower wire bitrate (`5,513 kbps` at `37.2 fps`) scales proportionally with frames dropped before transmission rather than lower per-frame quality. See the full [30-Minute Benchmark Report & Methodology](https://github.com/Pilot-Chaos/Spout-Put/blob/main/docs/benchmarks/30min-spout-put-vs-game-capture-2026-11-30.md)._

<details>
<summary>Technical deep-dive: GPU pipeline internals &amp; pipeline micro-benchmarks</summary>

- **Direct GPU Compute Packing (`GpuAlphaPacker`):** Instead of reading a captured texture back to CPU RAM, Spout Put keeps the frame on the D3D11 device, normalizes straight alpha, and packs color + mask (for Spout2 SBS) or converts `BGRA/BGRX/RGBA → NV12` and `NV12 → NV12` (for opaque Window and Camera capture) inside resident GPU compute shaders.
- **Native RGBA Spout2 Support (`DXGI_FORMAT_R8G8B8A8_UNORM`):** VTube Studio and Warudo publish Spout2 textures in RGBA format. Routing RGBA natively through typed GPU views removed an `8.3 MB` per-frame CPU readback and upload loop—dropping live page faults from **~440,000/s to ~2,100/s** at `1080p60` (`3840×1080`).
- **In-Process Hardware Encoding (Media Foundation):** AV1, HEVC, and H.264 encode directly inside Spout Put via Windows Media Foundation MFTs using a zero-copy D3D11 texture hand-off, eliminating external FFmpeg child process piping and extra frame copies whenever a hardware MFT is available.
- **Window & Camera Zero-Copy Pools:** Window capture (WGC) and Camera capture (`IMFDXGIDeviceManager`) use 4-slot pooled resident GPU textures and single reusable staging buffers so ordinary screenshares and webcams run with **zero per-frame heap allocations**.

#### Pipeline Harness Gains (Focused Micro-Benchmark: RTX 5070 Ti + Ryzen 9 5900XT, `1080p60` → `3840×1080`)

Measured on a focused pipeline/harness run (distinct from the full 30-minute GUI run above) on a loaded streaming machine running **OBS NVENC (`1080p60` @ `6000 kbps`)**, **Warudo (`1080p60` Spout2)**, and **1–2 1080p60 Twitch decodes** simultaneously. The **After** column reflects Spout Put's **direct in-process Media Foundation hardware path** (zero-copy packed surface, no FFmpeg child process):

| Metric                                    | Before Zero-Copy / Child Pipe              | After Zero-Copy / In-Process MFT     | Change                     |
| ----------------------------------------- | ------------------------------------------ | ------------------------------------ | -------------------------- |
| **Host memory copies / frame (H.264)**    | `31,104,000 bytes` (`~1.9 GB/s` at 60 fps) | **`0 bytes`**                        | **−100%**                  |
| **Pack stage p50 (`upload + read-back`)** | `2.82 ms` (`1.85 ms` `Map()` GPU stall)    | **`0.06 ms`** (`0 ms` `Map()` stall) | **−98%**                   |
| **Pack + encode submit p50 (H.264)**      | `9.54 ms`                                  | **`4.60 ms`**                        | **−52%**                   |
| **Process CPU / frame (H.264)**           | `7.55 ms`                                  | **`1.51 ms`**                        | **−80%**                   |
| **Process CPU / frame (AV1)**             | `7.06 ms` _(+ `5.5–7.2 ms` FFmpeg child)_  | **`1.07 ms`** _(no child process)_   | **−85% (+ child removed)** |
| **Process CPU / frame (HEVC)**            | `6.85 ms` _(+ `4.1–7.8 ms` FFmpeg child)_  | **`1.64 ms`** _(no child process)_   | **−76% (+ child removed)** |
| **Peak RAM working set (H.264)**          | `167.2 MB`                                 | **`148.0 MB`** _(steady `138 MB`)_   | **−11%**                   |

_Scope note: Focused pipeline/harness measurement on one loaded Windows 11 RTX 5070 Ti host (`OBS` kept `0` skipped frames and ~`10.4%` NVENC share across runs); full-GUI memory alongside Warudo and OBS is higher (see the 30-minute benchmark above). Absolute timings vary by GPU and driver._

</details>

---

## 3. Why Receiving OBS Needs Zero Chroma-Key Filters

Green-screen and magenta-screen workflows force every receiving partner to fight color spill and per-model tuning inside OBS:

- **No color bleed into outfits or hair:** Because Spout Put packs an exact grayscale opacity mask in the right half (`R = G = B = alpha`), blue, green, teal, or neon hair wisps, eyes, and accessories never turn translucent or pick up green halos.
- **Soft glows and semi-transparent layers survive:** Chroma-keying treats semi-transparent particles, veils, and glasses as tinted background pixels and either clips them hard or tints them green. `sbs-alpha-unpack.shader` restores smooth, clean edges in one GPU pass.
- **No per-partner filter tuning:** Every avatar uses the exact same `sbs-alpha-unpack.shader`—partners do not need to tweak `Similarity`, `Smoothness`, or `Key Color Spill Reduction` sliders every time someone changes outfits or lighting. **NEVER** fight with chromakey again.
- **Hardware-decoded OBS Browser Source:** OBS decodes each incoming partner feed on your graphics card's dedicated video decoder (**NVDEC**) instead of your CPU, and `obs-shaderfilter` unpacks transparency in one lightweight pass.

---

## 4. Saving GPU & VRAM vs. VTube Studio Collab DLC (Heavy Models)

**VTube Studio's VNet Multiplayer Collab** (paid Steam DLC) syncs encrypted Live2D models, items, and tracking data over Steam P2P so **every participant's local VTube Studio renders every collab partner's avatar in real time**. For heavy models, that multiplies GPU and VRAM load on every PC in the lobby.

```mermaid
flowchart TD
  subgraph VNet["VTube Studio VNet Collab (Per Partner PC)"]
    V1["Your Live2D Model (4K Atlases + Physics)"] --> VGPU["Local VTS 3D Renderer + VRAM"]
    V2["Partner A Downloaded Model + Items"] --> VGPU
    V3["Partner B Downloaded Model + Items"] --> VGPU
    V4["Partner C Downloaded Model + Items"] --> VGPU
  end

  subgraph SpoutPut["Spout Put (Per Partner PC)"]
    S1["Only YOUR Model in VTS / Warudo"] --> SGPU["Your 3D Renderer"]
    S2["Partner A, B, C Video Feeds"] --> SDEC["OBS Hardware Video Decode (NVDEC)"]
  end
```

### Resource & Workflow Comparison

| Factor                        | VTube Studio VNet Collab DLC                                                                                                                                                    | Spout Put (SBS Alpha over WebRTC)                                                                                                                                              |
| ----------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| **3D GPU & physics load**     | Your PC simulates and draws **all 2–6 models + Live2D items** every frame while also running your game and OBS.                                                                 | Your PC renders **only your own avatar**. Partners arrive as pre-rendered 2D video decoded on your GPU's dedicated video decoder (**NVDEC**)—almost zero 3D shader load.       |
| **VRAM with heavy models**    | Every partner's model textures live in your VRAM simultaneously. Several models with multiple `4K` atlases can quickly exhaust `8–12 GB` VRAM and cause frame drops or crashes. | Partner models use **zero Live2D texture VRAM** on your GPU—only ~`200–300 MB` per OBS Browser Source (`~8–10` 1080p SBS streams fit in 8 GB VRAM).                            |
| **Game contention**           | Rendering multiple Live2D models competes directly with 3D games on the same GPU 3D engine (often requiring VTS Admin + NVIDIA **GPU Priority**).                               | Dedicated video encode (`NVENC`) and decode (`NVDEC`) engines sit separate from 3D shading cores, leaving your GPU 3D engine free for your game and your own model.            |
| **Cross-app & mixed collabs** | **VTube Studio only** (all participants must run VTS through Steam and own/join via Steam friends).                                                                             | Works seamlessly across **VTube Studio, Warudo (3D), VSeeFace, VNyan**, plus non-VTuber **webcams** and **art/game screenshares**.                                             |
| **Model asset exposure**      | Partners must download and decrypt your model/item files into local memory during the session (VTS docs warn only to use VNet with people you trust).                           | **Never shares model files or textures.** Partners only receive your encoded video pixels—ideal for public lobbies or brand-new collab partners.                               |
| **Interactive item pinning**  | **Advantage VNet:** Partners can overlap, hug, and pin Live2D props onto each other directly inside VTS.                                                                        | Flat video layers inside OBS (you layer and position partners in OBS scenes, without cross-model prop physics).                                                                |
| **Upload bandwidth**          | Tiny tracking/motion packets after initial model sync.                                                                                                                          | Video upload scales per watching partner (`bitrate × partners`); check the [Simple Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html), [Advanced Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html), and [GPU Capacity Matrix & Calculators](../encoding-and-planning/hardware-capacity-and-calculators.md). |

{% hint style="tip" %}
**Which one should you choose?**

- Use **Spout Put** when anyone has heavy multi-4K Live2D or 3D Warudo models, when playing GPU-heavy games while streaming, when mixing VTube Studio + 3D avatars + webcams, or when collaborating with people you do not want downloading your model assets into memory.
- Use **VTS VNet Collab** when everyone uses lightweight VTube Studio models, has tight upload bandwidth, and specifically wants interactive in-VTS prop pinning or physical model overlap.
  {% endhint %}

### Official VTube Studio Documentation References

- [VTube Studio Wiki — Multiplayer (VNet Collab)](https://github.com/DenchiSoft/VTubeStudio/wiki/Multiplayer): Explains VNet's paid Steam DLC setup (up to 6 users), automatic model/Live2D item syncing across participants, and Steam P2P networking.
- [VTube Studio Wiki — VNet Security](https://github.com/DenchiSoft/VTubeStudio/wiki/VNet-Security): Documents that shared models/items live decrypted in participants' memory during collabs and explicitly notes that _"in many cases, using video-sharing-based tools like VDO.Ninja, Discord, ping.gg or MultiV is the right choice."_
- [VTube Studio Wiki — Loading your own Models](https://github.com/DenchiSoft/VTubeStudio/wiki/Loading-your-own-Models): Notes how models with multiple/large texture atlases (such as `4096` textures) increase memory load and can lag or crash under heavy texture footprints.
- [VTube Studio Wiki — Lag Troubleshooting](https://github.com/DenchiSoft/VTubeStudio/wiki/Lag-Troubleshooting): Details GPU contention when running VTube Studio alongside GPU-heavy games (including running as Administrator for NVIDIA **GPU Priority**).
