# 30-Minute Resource & Stability Benchmark: Spout Put `0.2.80` vs. Game Capture `0.2.68`

> [!NOTE]
> **Historical benchmark (`v0.2.80`):** Kept for provenance. Superseded by the [December 7, 2026 v0.3 Benchmark & 4-Hour Soak Report](v0.3-2026-12-07/README.md). See [Benchmarks Index](README.md).

This report documents a concurrent 30-minute head-to-head run comparing **Spout Put `0.2.80`** (zero-copy GPU Side-by-Side alpha packing) against **Game Capture `0.2.68`** (browser-alpha H.264) streaming the same live 1080p60 transparent avatar source into OBS Studio.

---

## Test Host & Environment Specifications

| Component | Specification |
| --- | --- |
| **Operating System** | Windows 11 Pro N (`10.0.26200`, Build `26200`, 64-bit) |
| **CPU** | AMD Ryzen 9 5900XT (16 cores / 32 logical processors) |
| **GPU & Driver** | NVIDIA GeForce RTX 5070 Ti (16 GB VRAM / `16,303 MiB`, Driver `617.42`) |
| **System Memory** | 64 GB (`63.9 GB` usable) |
| **Receiver** | OBS Studio `33.0.1` receiving both streams concurrently in the same `Spout-Put` scene |
| **Video Source** | Live **Warudo** Spout2 `1920×1080` transparent avatar shared simultaneously by both apps |
| **Spout Put `0.2.80` Config** | `1920×1080` → `3840×1080` SBS H.264, `60 fps`, `9,000 kbps` target, NVIDIA H.264 Encoder MFT (zero-copy) |
| **Game Capture `0.2.68` Config** | `1920×1080` → `3840×1080` browser-alpha H.264, `60 fps`, `9,000 kbps` target, NVIDIA H.264 Encoder MFT |

---

## Measurement Method

* **Why H.264 only:** Upstream Game Capture `0.2.68` (the current upstream release) only supports packed alpha with H.264, making H.264 the only apples-to-apples packed comparison. Spout Put's direct in-process Media Foundation AV1 and HEVC packed paths have no upstream packed equivalent and are excluded from this comparison.
* **Measured window:** `1,785.0 s` (~30 minutes) across `358` samples at `5 s` intervals (`2026-11-30 08:16:50` → `08:46:35` CST), with the first `10 s` excluded as warm-up.
* **CPU & memory basis:** Process CPU percentages are system-wide (`100%` = all 32 logical processors), matching Windows Task Manager's CPU column. Cumulative CPU time integrates the 5 s process CPU samples over the 30-minute window.
* **GPU engine metric:** `GPU engine sum` adds `3D`, `VideoEncode`, `Copy`, and other Windows GPU performance-counter engines (so values can exceed 100); it is **not** the Task Manager `3D`-only percentage. Total host GPU is system-wide.
* **Authoritative dropped-frame & live-FPS endpoint:** Captured from both apps' live **Connection Health / Live Statistics** panels and Windows Task Manager at `08:48` immediately after the 30-minute window. *(Post-exit diagnostics JSON files written at `08:59` include a subsequent stalled Nsight Systems capture attempt and are noted separately below rather than used as the 30-minute endpoint.)*

---

## Process Resource Comparison (30-Minute Window)

| Metric | Spout Put `0.2.80` | Game Capture `0.2.68` | Difference |
| --- | ---: | ---: | --- |
| **CPU % (32 threads) — Median** | **0.34%** | 2.51% | **−86.5%** |
| **CPU % (32 threads) — p95 / Max** | **0.45% / 0.53%** | 3.10% / 3.30% | −85.5% / −83.9% |
| **Single-core equivalent CPU — Median** | **10.88%** | 80.32% | −86.5% |
| **Cumulative CPU time (30 min)** | **3.2 core-min** (`193.9 s`) | 24.6 core-min (`1,474.0 s`) | **−86.8%** |
| **Working set RAM — Median / Max** | **210.9 MB / 211.0 MB** | 315.9 MB / 327.2 MB | **−33.2%** median |
| **Private memory — Median / Max** | **324.1 MB / 324.3 MB** | 451.9 MB / 467.3 MB | **−28.3%** median |
| **GPU engine sum % — Median** | 16.67% | 15.94% | Comparable median |
| **GPU engine sum % — p95 / Max** | **17.90% / 18.26%** | 22.02% / 23.45% | Lower p95/peak |
| **Threads — Median** | 159 | 164 | −5 |
| **CPU / GPU spikes > 2× median** | 0 / 0 | 0 / 0 | Steady |

---

## Endpoint Playback & Task Manager Cross-Check (`08:48`)

| Reading (`08:48` post-run capture) | Spout Put `0.2.80` | Game Capture `0.2.68` |
| --- | ---: | ---: |
| **Live FPS** | **60.0 fps** | 37.2 fps |
| **Dropped frames** | **7** (`0.0/s`) | **33,060** (`22.4/s`) |
| **Task Manager page faults** | **231,332** | **557,091,446** |
| **Wire video bitrate** *(see note)* | 9,140 kbps | 5,513 kbps |

> **Note on wire bitrate:** Neither app used a separate legacy VP9 alpha track; both sent one packed H.264 stream and encoded identical per-frame sizes (`18,728` vs. `18,731 bytes/frame`, matching `9,000 kbps @ 60 fps` CBR). Game Capture's lower wire bitrate (`5,513 kbps` at `37.2 fps` in the `08:48` capture; `5,939 kbps` across `1.94 GB` vs. `2.93 GB` lifetime) reflects fewer frames transmitted under `60 fps` CBR due to dropped frames, not reduced per-frame quality.
>
> **Note on page faults:** Page faults are lifetime Task Manager counters. Upstream Game Capture `0.2.68` (current upstream release) does not route RGBA Spout2 textures directly on the GPU, so Warudo's RGBA feed falls back to per-frame host staging—consistent with the `557,091,446` page faults and downstream frame drops. Spout Put `0.2.80` routes RGBA Spout2 textures directly on the GPU, keeping lifetime page faults at `231,332`.

---

## Frame Capture Cadence & Host Context

* **Capture cadence from logs (`356` 5-second windows):** Both apps continued capturing at `60.11 fps` (`106,991` frames reported for Spout Put vs. `106,992` for Game Capture against `106,800` expected; capture shortfall `18` vs. `17`). Game Capture's `33,060` dropped frames occurred downstream of capture during encoding/browser-alpha processing.
* **Host & OBS Studio `33.0.1` context during the run:**
  * Host total GPU utilization: median `34.0%`, p95 `37.0%`, max `40.0%`; total GPU memory median `5,114.0 MB`.
  * OBS Studio (`obs64.exe`): median CPU `3.26%`, median working set `1,005.35 MB`, median GPU engine sum `25.29%`.

---

## Methodological Caveats

1. **Concurrent execution:** Both applications ran side by side into the same OBS Studio instance and shared the same GPU and NVENC hardware simultaneously, so GPU percentages reflect concurrent host/engine load rather than isolated solo runs.
2. **Bitrate & frame drops:** Neither app used a separate legacy VP9 alpha track; both sent one packed H.264 stream at `~18.73 KB/frame` (`9,000 kbps @ 60 fps` CBR). Game Capture's lower average wire bitrate tracks its `33.8%` frame-drop rate (`103,598` vs. `156,461` frames sent) rather than encoder throttling.
3. **Post-run Nsight stall excluded from endpoint:** A subsequent Nsight Systems capture attempt at `08:59` stalled briefly, bringing lifetime exit JSON counters to `12` drops (`59.89 fps`) for Spout Put and `51,607` drops (`39.64 fps`) for Game Capture. The `08:48` capture reflects the actual 30-minute run endpoint.
4. **Sampling observer:** Process counters were sampled every 5 s via PowerShell and `nvidia-smi`, which introduces negligible host observer overhead equally across the run.
