---
description: "Interactive bandwidth & hardware calculators, Built-in Spout Receiver vs. Browser Source ingest costs, and NVIDIA GeForce NVDEC multi-stream capacity benchmarks (GTX 1080 to RTX 5090)."
---

# GPU Capacity Matrix & Calculators

Receiving multiple packed `3840×1080` or `2560×720` streams places real load on your GPU's hardware video decoder (**NVDEC**) and **VRAM**. On Windows, Spout Put's **Built-in Spout Receiver** cuts per-stream ingest cost roughly in half compared to OBS Browser Sources and makes duplicating Spout sources across OBS scenes nearly free; the [December 7, 2026 Benchmark & 4-Hour Soak Report](https://github.com/Pilot-Chaos/Spout-Put/blob/main/docs/benchmarks/v0.3-2026-12-07/README.md) has the measured numbers. Use the companion calculators before a collab, and check the GPU matrix below to make sure the host's PC can decode every partner simultaneously.

---

## Companion Interactive Calculators

Both interactive Spout Put calculators are hosted directly in the browser via GitHub Pages (so they run with full interactive JavaScript alongside these GitBook docs):

| Calculator | Browser Tool | What It Checks |
| --- | --- | --- |
| **Calculators Hub** | [Open Calculators Hub](https://pilot-chaos.github.io/Spout-Put/) | Shared launch page with quick guidance for choosing between the simple check and full lobby planner. |
| **Simple Bandwidth Calculator** | [Open Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) | 1-minute upload/download sanity check factoring in partner count, P2P multiplication, and your Twitch/YouTube multistream bitrate. |
| **Advanced Collab & Hardware Planner** | [Open Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html) | Full lobby planner: enter each streamer's GPU, VRAM, OBS version (`33+` vs `31–32`), and internet speeds to assign per-streamer AV1, HEVC, or H.264 presets and export/share a lobby config. |

![Spout Put Advanced Collab and Hardware Planner showing per-streamer GPU, OBS, and bandwidth tuning](../.gitbook/assets/14-calculators-preview.png)

{% hint style="tip" %}
**Offline copies also included:** Standalone HTML copies live in [`docs/calculators/`](https://github.com/Pilot-Chaos/Spout-Put/tree/main/docs/calculators) in the repository if you ever want to download and open them locally without internet access.
{% endhint %}

---

## Pixel Throughput Scaling Math

NVIDIA benchmarks hardware NVDEC capacity against a standard **`1920×1080` (`2,073,600 px`)** baseline:

* **`3840×1080` (1080p SBS packed):** `4,147,200 px` → **`2.0×`** standard 1080p decoder load per stream.
* **`2560×720` (720p SBS packed):** `1,843,200 px` → **`0.89×`** standard 1080p decoder load per stream.
* **Frame rate scaling:** **`60 fps`** uses exactly **`2.0×`** the NVDEC clock cycles and D3D11 shared-texture copy bandwidth of **`30 fps`**.

---

## Concurrent Stream Capacity Matrix (GeForce GTX 1080 → RTX 5090)

This matrix estimates how many **simultaneous SBS packed OBS Browser Sources** a receiving GPU can decode cleanly while compositing and broadcasting a 1080p/720p OBS canvas. Figures are **throughput-based practical estimates** scaled from NVIDIA's 1080p NVDEC specifications and OBS Browser Source overhead—not individual lab measurements on every card.

**This matrix describes the Browser Source fallback.** The practical column assumes Chromium (`obs-browser-page`) overhead inside OBS. With the **Built-in Spout Receiver** on Windows, decoding runs in Spout Put's worker processes and OBS only reads the shared Spout texture, so the relevant ceiling is the raw NVDEC column (plus VRAM for the receiver workers), not the Chromium-constrained practical column.

Values are shown as **`Estimated Practical OBS Limit / (Raw NVDEC Silicon Ceiling)`**:

| GPU Generation & Models | Incoming Stream | Codec | 30 fps *(OBS Practical / Raw NVDEC)* | 60 fps *(OBS Practical / Raw NVDEC)* | Primary Bottleneck |
| --- | --- | --- | --- | --- | --- |
| **Blackwell Flagship**<br>*(RTX 5080, 5090 — 16–32 GB, 2 NVDECs)* | **3840×1080** | **AV1** | **~24–28** / *(36)* | **~14–16** / *(18)* | Chromium IPC & OBS render thread |
| | | **HEVC** | **~28–32** / *(62)* | **~16–18** / *(31)* | Chromium compositor / CEF overhead |
| | | **H.264** | **~28–32** / *(72)* | **~16–18** / *(36)* | Chromium compositor / CEF overhead |
| | **2560×720** | **AV1 / HEVC / H.264** | **~40+** / *(82–162)* | **~24–28** / *(41–81)* | OBS main render loop / CEF processes |
| **Blackwell Mainstream**<br>*(RTX 5060 Ti 16GB, 5070, 5070 Ti — 1 NVDEC)* | **3840×1080** | **AV1** | **~15–17** / *(18)* | **~8–9** / *(9)* | NVDEC throughput |
| | | **HEVC** | **~22–26** / *(31)* | **~12–14** / *(15)* | Chromium compositor & NVDEC |
| | | **H.264** | **~24–28** / *(36)* | **~14–16** / *(18)* | Chromium compositor & NVDEC |
| | **2560×720** | **AV1** | **~32–36** / *(41)* | **~16–19** / *(20)* | NVDEC & CEF texture sharing |
| | | **HEVC / H.264** | **~38–42** / *(70–81)* | **~22–25** / *(35–40)* | Chromium compositor / CEF processes |
| **Ada Lovelace**<br>*(RTX 4060 Ti 16GB, 4070–4090 — 1 NVDEC)* | **3840×1080** | **AV1** | **~14–16** / *(16)* | **~7–8** / *(8)* | NVDEC throughput |
| | | **HEVC** | **~20–24** / *(27)* | **~11–13** / *(13)* | NVDEC & Chromium compositor |
| | | **H.264** | **~13–15** / *(15)* | **~6–7** / *(7)* | **NVDEC H.264 block** |
| | **2560×720** | **AV1** | **~30–35** / *(38)* | **~15–18** / *(19)* | NVDEC throughput |
| | | **HEVC** | **~36–40** / *(61)* | **~20–24** / *(30)* | Chromium compositor / CEF overhead |
| | | **H.264** | **~28–32** / *(33)* | **~14–16** / *(16)* | **NVDEC H.264 block** |
| **Ampere**<br>*(RTX 3060 12GB, 3080–3090 Ti — 1 NVDEC)* | **3840×1080** | **AV1** | **~11–13** / *(13)* | **~5–6** / *(6)* | NVDEC throughput |
| | | **HEVC** | **~17–19** / *(20)* | **~8–10** / *(10)* | NVDEC throughput |
| | | **H.264** | **~10–11** / *(11)* | **~5** / *(5)* | **NVDEC H.264 block** |
| | **2560×720** | **AV1** | **~24–28** / *(29)* | **~12–14** / *(14)* | NVDEC throughput |
| | | **HEVC** | **~34–38** / *(45)* | **~18–21** / *(22)* | NVDEC & CEF texture sharing |
| | | **H.264** | **~22–25** / *(26)* | **~11–13** / *(13)* | **NVDEC H.264 block** |
| **Turing**<br>*(RTX 2060–2080 Ti, GTX 1650 Super–1660 Ti — 1 NVDEC)* | **3840×1080** | **AV1** | **0** *(CPU fallback)* | **0** *(CPU fallback)* | No AV1 hardware decode |
| | | **HEVC** | **~16–19** / *(21)* | **~8–10** / *(10)* | NVDEC & VRAM (on 6–8 GB cards) |
| | | **H.264** | **~10–12** / *(12)* | **~5–6** / *(6)* | **NVDEC H.264 block** |
| | **2560×720** | **HEVC** | **~32–36** / *(49)* | **~16–20** / *(24)* | VRAM & CEF texture sharing |
| | | **H.264** | **~22–26** / *(28)* | **~11–13** / *(14)* | **NVDEC H.264 block** |
| **Pascal**<br>*(GTX 1060, 1070, 1070 Ti, 1080, 1080 Ti — 1 NVDEC)* | **3840×1080** | **AV1** | **0** *(CPU fallback)* | **0** *(CPU fallback)* | No AV1 hardware decode |
| | | **HEVC** | **~11–13** / *(13)* | **~5–6** / *(6)* | NVDEC throughput |
| | | **H.264** | **~10–11** / *(11)* | **~5** / *(5)* | NVDEC throughput |
| | **2560×720** | **HEVC** | **~24–28** / *(30)* | **~12–14** / *(15)* | NVDEC throughput |
| | | **H.264** | **~21–24** / *(26)* | **~11–12** / *(13)* | NVDEC throughput |

---

## Key Hardware Constraints to Watch

1. **8 GB VRAM Ceiling & Built-in Receiver Savings:** Cards with **8 GB VRAM** (GTX 1070/1080, RTX 2070/2080, RTX 3070, RTX 4060, RTX 5060) hit a practical ceiling around **~8–10 Browser Source streams at `3840×1080`** or **~15–18 at `2560×720`** because each OBS Browser Source uses roughly **200–300 MB of VRAM**—especially while a game is also running on the same GPU. Using Spout Put's **Built-in Spout Receiver** drops per-stream memory and removes Browser Sources from OBS; the [benchmark report](https://github.com/Pilot-Chaos/Spout-Put/blob/main/docs/benchmarks/v0.3-2026-12-07/README.md) has the measured figures.
2. **H.264 vs. HEVC Decoder Asymmetry:** On Pascal, Turing, Ampere, and Ada Lovelace GPUs, the H.264 hardware decode block has roughly **35–45% lower stream capacity** than HEVC. On Blackwell (RTX 50-series), NVIDIA doubled H.264 decode throughput.
3. **NVENC Session Limit:** On the tested RTX 5070 Ti (matching NVIDIA's NVENC support matrix), GeForce drivers permit up to **12 concurrent sessions** per GPU; however, NVIDIA's Application Note lists **8 sessions** for non-qualified GeForce GPUs, and limits vary by GPU model and driver branch. **Each active Send tab encodes once—not once per watching partner** (whether 1 or 10 partners watch your link, that Send tab still uses just **1 NVENC session**; only upload bandwidth scales per viewer). You only use additional NVENC sessions for your main OBS broadcast/recording or if you open extra **Send tabs** via **`+ New sender`** (e.g., streaming a screenshare alongside your avatar).
4. **Match OBS Browser Source FPS to Sender FPS:** If using the Browser Source fallback, always set each Browser Source's **FPS** property to match the incoming stream (`30` vs `60`) so OBS does not perform extra unnecessary frame copies—and always keep **`Shutdown source when not visible`** checked.
5. **AMD Radeon Quick Note:** **RX 7000 / 9000** cards support hardware AV1 encode and decode; **RX 6600–6950 XT** support AV1 decode (great for receiving) but not AV1 encode (send with H.264 or HEVC instead). Run **Settings → Run Compatibility Check** to verify your exact GPU before a collab.
