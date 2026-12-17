# Spout Put v0.3 Benchmark & 4-Hour Soak Report (December 7, 2026)

> **Built for streamers & VTubers—with every raw CSV and collection script included so you can verify the numbers yourself.**
>
> Tested build: `0.2.95` (v0.3.0 beta candidate) vs. upstream `steveseguin/game-capture` `0.2.68` and OBS Studio `33.0.1` Browser Sources.

---

## 1. The Short Version (What Changes for Your Stream)

1. **Your avatar stays locked at 60 FPS instead of dropping to 31–39 FPS.**
   Across three 30-minute stress tests sending identical `3840×1080` Side-by-Side (SBS) transparent 1080p60 video at `12,000 kbps` on NVENC, every Spout Put sender stayed at **59.9–60.2 FPS** with **9–21 dropped frames** out of ~113,000–125,000 frames (**≤0.02%**). At the exact same settings on the same PC, original Game Capture `0.2.68` dropped **45,929–58,149 frames (36.5%–46.8%)** and slowed down to **30.8–38.9 FPS**.
2. **Sending uses ~7× less CPU and ~110 MB less RAM.**
   Spout Put used **0.22%–0.37% CPU** (`~187–221` core-seconds per 30 min) vs. **2.41%–2.48% CPU** (`~1,400–1,434` core-seconds) for Game Capture `0.2.68`. Even **4 Spout Put senders + the receiver host combined** (`640.9` core-s) used **less than half the CPU** of **1** Game Capture window (`1,405.9` core-s).
3. **Receiving in OBS via Spout Put Receiver cuts ingest cost nearly in half—and duplicating sources is free.**
   Replacing OBS Browser Sources with Spout Put's Built-in Spout Receiver cut per-stream ingest cost from **~0.52% CPU & ~261 MB RAM** (OBS `obs-browser-page` Chromium processes) down to **~0.29% CPU & ~132 MB RAM** per stream. Duplicating Spout sources inside OBS added **+0.03% CPU and +3.9 MB RAM** because OBS reuses the same shared GPU texture.
4. **A 5-stream collab costs less than 4 Browser Sources.**
   With **5 live 1080p60 transparent streams** running at once (mixing H.264, HEVC, and AV1), **OBS + all 5 receiver workers + the receiver host combined** (`2.29% CPU`, `1,480 MB RAM`) used **22% less CPU and 412 MB less RAM** than OBS alone needed for **4 Browser Sources** (`2.93% CPU`, `1,892 MB RAM`), with **0 disconnects** and **0 late drops** for 30 minutes.
5. **Zero memory leaks over 4 hours of continuous multistreaming.**
   In a separate **2-hour automated soak + 4-hour live validation** (`1 GUI + 3 isolated sender tabs + 3 hardware receivers`), total CPU across all **7 processes** averaged **1.16%**, and every receiver stayed within **+0.33–0.55 MB** between Hour 2 and Hour 4.

---

## 2. Why These Gaps Look "Too Good to Be True" (And Why They Are Real)

At first glance, seeing **9–21 dropped frames vs. 45,900–58,100 dropped frames** or **~2,300× fewer memory page faults** looks suspicious. Here is the exact hardware/OS reason both sides behave this way—and how to verify it in the raw files:

### A. Why Sending Is 6.5×–7.8× Lighter (GPU-Direct vs. System-RAM Copies)

| Mechanism | Original Game Capture `0.2.68` | Spout Put `0.2.95` | Raw Evidence |
| --- | --- | --- | --- |
| **Where SBS alpha packing runs** | Designed as a cross-platform tool; copies Warudo/VTS RGBA frames through system memory on the CPU each frame | Packs color + alpha side-by-side **directly on the GPU** (`GpuAlphaPacker` D3D11 pass) | [Run 1 `summary.md`](raw/run1-browser-ingest/summary.md) · [Run 2 `summary.md`](raw/run2-spout-ingest-2stream/summary.md) |
| **Memory churn (30 min)** | **497M–560M** Task Manager page faults (`~328–332 MB` WS) | **215K–253K** page faults (`~216–223 MB` WS) — **~2,200×–2,335× fewer** | Measured via Windows Task Manager counters at 30 min |
| **Result at 3840×1080 @ 60 fps** | System-RAM staging cannot sustain 60 fps under load: **222–701 encode timeouts**, **36.5%–46.8% dropped**, **30.8–38.9 FPS** | Encoder stays fed on GPU: **0–4 encode timeouts**, **≤0.02% dropped**, **59.9–60.2 FPS** | [Run 3 `send-windows.csv`](raw/run3-spout-ingest-5stream/send-windows.csv) |

### B. Why Receiving Is ~2× Lighter (Shared GPU Texture vs. Embedded Chromium)

- **OBS Browser Sources (`obs-browser-page.exe`)** run a full Chromium (CEF) renderer tab and WebRTC stack inside OBS for each source. In Run 1, **4 active VDO.Ninja browser sources** spawned **9 `obs-browser-page` processes** consuming **997.1 MB RAM**, **~2.10% CPU** (`~1,178` core-s above the idle plugin baseline), **14% GPU decode**, and **~840 MB dedicated VRAM** on the shared CEF GPU process alone.
- **Spout Put Receiver (`spout-put-receiver.exe`)** decodes each stream out-of-process on D3D11 hardware (`FFmpeg D3D11VA`), unpacks SBS alpha on the GPU, and publishes a standard **Spout2 shared texture**. Inside OBS, `Spout2 Capture` reads that GPU texture directly with **zero Chromium renderer processes** (`obs-browser-page = 0`), keeping OBS itself flat at **0.83% CPU**, **818–847 MB RAM**, **20% GPU**, and **0.72–0.81 ms** render time whether receiving 2 or 5 streams.

---

## 3. Test Setup & Realistic Streaming Load

Every 30-minute run (`1,800 s`, `900` samples at `2 s` intervals, `30 s` warm-up excluded) ran under a real streamer workload—not an empty desktop:

- **PC:** AMD Ryzen 9 5900XT (16 cores / 32 threads) · 64 GB RAM · NVIDIA RTX 5070 Ti (16 GB VRAM, driver `617.42`) · Windows 11 Pro N (Build `26200`)
- **OBS Studio `33.0.1`:** Actively encoding `1080p60` to Twitch Bandwidth Test mode (`~6,031–6,226 kbps` across all 3 runs, **0 network drops**)
- **Background apps running continuously across Runs 1–3:**
  - **Firefox** playing 2 live Twitch streams (`1.39%–1.59%` CPU, `4.45–5.02 GB` WS)
  - **Warudo** (`5.81%–6.13%` CPU, `8%` GPU, `~3.27 GB` WS)
  - **VTube Studio** (`4.66%–5.18%` CPU, `1%` GPU, `~880 MB` WS)
- **Stream payload:** `1920×1080` @ `60 fps` transparent Spout2 avatars packed to `3840×1080` SBS @ `12,000 kbps` hardware NVENC.

| Run | What Was Tested | Collection Window | Raw Data |
| --- | --- | --- | --- |
| **Run 1 (`Browser Ingest`)** | 1× Spout Put `0.2.95` + 1× Game Capture `0.2.68`, ingested via **4 OBS Browser Sources** (2 WebRTC peers per sender) | `2026-12-07 11:09:41 → 11:39:41` | [`raw/run1-browser-ingest/`](raw/run1-browser-ingest/) |
| **Run 2 (`Spout Ingest, 2 Streams`)** | 1× Spout Put `0.2.95` + 1× Game Capture `0.2.68` (1 peer each), ingested via **Spout Put Receiver → OBS Spout2** (both duplicated in OBS at ~15 min) | `2026-12-07 11:48:58 → 12:18:58` | [`raw/run2-spout-ingest-2stream/`](raw/run2-spout-ingest-2stream/) |
| **Run 3 (`Spout Ingest, 5 Streams`)** | **4× Spout Put `0.2.95`** (H.264, 2× HEVC, AV1) + **1× Game Capture `0.2.68`**, all 5 ingested via **Spout Put Receiver → OBS Spout2** | `2026-12-07 12:28:48 → 12:58:48` | [`raw/run3-spout-ingest-5stream/`](raw/run3-spout-ingest-5stream/) |
| **4-Hour Soak (`3 Send + 3 Recv`)** | 1× GUI host + **3× `--sender-worker` tabs** + **3× `spout-put-receiver.exe`** (AV1, H.264, HEVC) | `2026-12-07 22:20:46 → 2026-12-08 02:19:08` | [`raw/soak-2hr-4hr-3send-3recv/`](raw/soak-2hr-4hr-3send-3recv/) |

---

## 4. Detailed Results

### A. Sending Transparent Avatars (Spout Put `0.2.95` vs. Game Capture `0.2.68`)

| Metric (30-Min Window) | Spout Put `0.2.95` | Game Capture `0.2.68` |
| --- | --- | --- |
| **Delivered FPS (Run 1 / Run 2 / Run 3)** | **60.0 / 60.1 / 59.9–60.0 fps** | 34.4 / 38.9 / 30.8 fps |
| **Dropped frames (30 min)** | **9** (0.008%) / **9** (0.007%) / **15–21 each** (0.012%–0.019%) | **49,818** (42.0%) / **45,929** (36.5%) / **58,149** (46.8%) |
| **Encode timeouts (30 min)** | **0 / 1 / 1–4** | 701 / 488 / 222 |
| **CPU % median per sender** | **0.37% / 0.32% / 0.22%–0.29%** | 2.42% / 2.48% / 2.41% |
| **CPU core-seconds (30 min)** | **220.5 s** (Run 1) · **640.9 s** for *all 4 senders + recv host* (Run 3) | 1,399.7 s (Run 1) · 1,405.9 s (Run 3) |
| **Working Set RAM median** | **216.2–252.4 MB** | 328.2–331.5 MB |
| **Task Manager page faults** | **215,152** (Run 1) · **252,608** (Run 2) | **502,432,677** (Run 1) · **560,130,393** (Run 2) |

### B. Bringing Collab Streams into OBS (Browser Sources vs. Built-in Spout Receiver)

| Metric (30-Min Window) | Run 1: **4** OBS Browser Sources | Run 2: **2** Spout Receivers *(duped)* | Run 3: **5** Spout Receivers |
| --- | ---: | ---: | ---: |
| **OBS `obs-browser-page` processes / RAM** | **9 procs / 997.1 MB** | **0 / 0 MB** | **0 / 0 MB** |
| **OBS subtree CPU (median / p95)** | 2.93% / 4.20% (`1,721.0` core-s) | **0.83% / 1.16%** (`485.7` core-s) | **0.83% / 1.22%** (`486.1` core-s) |
| **OBS subtree Working Set / Private MB** | 1,891.9 / 2,071.9 MB | **847.0 / 892.9 MB** | **818.4 / 806.7 MB** |
| **OBS subtree GPU % (median)** | 35% | **20%** | **20%** |
| **OBS avg frame render time (median / p95)** | 0.96 / 1.15 ms | **0.72 / 0.88 ms** | **0.81 / 0.96 ms** |
| **OBS skipped frames (render / output)** | 0 / 0 (of 107,610) | 1 / 1 (of 107,611) | 6 / 6 (of 107,444 = 0.0056%) |
| **Spout Put Receiver (host + workers)** | — | 0.51% CPU · 5% GPU · 330.9 MB WS | 1.46% CPU · 19% GPU · 661.1 MB WS |
| **Total Ingest Cost (OBS + Receiver)** | **2.93% CPU · 1,892 MB · 35% GPU** *(4 streams)* | **1.34% CPU · 1,178 MB · 25% GPU** *(2 streams)* | **2.29% CPU · 1,480 MB · 39% GPU** *(5 streams)* |
| **Receiver late drops / reconnects** | — | **0 / 0** | **0 / 0** |
| **Host idle headroom remaining** | 64.6% CPU idle · 63% GPU free | 65.1% CPU idle · 65% GPU free | 59.1% CPU idle · 59% GPU free |

**Run 3 per-stream receiver verification** (all 5 active simultaneously for 30 minutes via `FFmpeg D3D11VA`):
- `SpoutPut: PixiTest` (H.264): **59.97 fps** mean · `11,964 kbps` · **0** late drops · **0** reconnects
- `SpoutPut: VTSTEST` (HEVC): **59.90 fps** mean · `11,947 kbps` · **0** late drops · **0** reconnects
- `SpoutPut: PixiTest2` (HEVC): **59.93 fps** mean · `11,977 kbps` · **0** late drops · **0** reconnects
- `SpoutPut: PilotNocturneCollab` (AV1): **60.02 fps** mean · `12,017 kbps` · **0** late drops · **0** reconnects
- `SpoutPut: gamecapturecurrent` (Game Capture `0.2.68` H.264): **31.38 fps** mean · `6,280 kbps` · **0** receiver late drops *(limited by the Game Capture sender)*

### C. 2-Hour Multi-Sender/Receiver Soak + 4-Hour Live Check

After landing the multistream sender tabs, unified AV1/PTS-paced playout buffer, and GUI timer/stylesheet leak fixes on `0.2.95`, a 7-process rig (`1 GUI + 3 isolated --sender-worker tabs + 3 spout-put-receiver.exe workers` on AV1, H.264, and HEVC) ran continuously for **4+ hours** (`241` automated samples over the first `120.02 min` + live check at `3.97 hr`):

| Process Role | 2-Hr Private Bytes (`0 → 60 → 120m`) | Hour-2 Δ | 4-Hr Private Bytes (`2h → 4h`) | Avg System CPU % | Normalized 30-Min Burn |
| --- | --- | ---: | --- | ---: | ---: |
| **Parent GUI** (`45456`) | `149.24 → 150.35 → 150.33 MB` | **`-0.02 MB`** | `150.33 → 150.44 MB` (`+0.11 MB`) | **0.02%** | `9.9` core-s |
| **Receiver 0 — AV1** (`19024`) | `148.04 → 148.80 → 148.80 MB` | **`0.00 MB`** | `148.80 → 149.13 MB` (`+0.33 MB`) | **0.19%** | `107.3` core-s |
| **Receiver 1 — H.264** (`9968`) | `157.45 → 159.09 → 159.27 MB` | **`+0.18 MB`** | `159.27 → 159.82 MB` (`+0.55 MB`) | **0.21%** | `120.9` core-s |
| **Receiver 2 — HEVC** (`46856`) | `163.64 → 165.27 → 165.46 MB` | **`+0.19 MB`** | `165.46 → 165.80 MB` (`+0.34 MB`) | **0.16%** | `94.1` core-s |
| **3× `--sender-worker` tabs** | `266.7–274.5 → 267.6–313.2 MB` | `+0.05–+0.80 MB` | `267.6–313.2 → 277.0–319.0 MB` *(one-time ~44 MB pool step)* | **0.16%–0.21%** each | `94.8–120.6` core-s each |
| **All 7 Processes Combined** | — | — | — | **1.16% total** | `666.2` core-s |

- All 3 senders held **60.0 fps** (`300–301 frames / 5 s`) through the 4-hour mark (~864,000 frames per stream) with **0** warnings on AV1, **1** slow-frame warning (`35 ms`) on sender 2, and **1** slow-frame warning (`37 ms`) on sender 0.
- All 7 processes combined (`3 senders + 3 receivers + GUI`) burned **666.2 core-seconds / 30 min**—still **less than half** the CPU of a **single** Game Capture `0.2.68` sender (`1,400–1,474` core-s / 30 min).

---

## 5. Honest Caveats & Methodology Notes

- **Pre-release build tested:** Measurements were taken on `0.2.95` (the v0.3.0 alpha/beta candidate) rather than a tagged `0.3.0` binary; the final `0.3.0` version bump happens after beta testing.
- **Run 1 vs. Run 2/3 stream-count parity:** Run 1 used **4 active OBS Browser Sources** (2 WebRTC connections per sender) while Run 2 used **2 Spout Receiver streams** (1 per sender, visually duplicated inside OBS at ~15 min) and Run 3 used **5 Spout Receiver streams**. All comparisons in Section 4 normalize by stream count (`~0.52% CPU / ~261 MB` per browser stream vs. `~0.29% CPU / ~132 MB` per Spout Receiver stream) as well as comparing 5 Spout streams directly against 4 Browser Sources.
- **Constant Streamlabs plugin baseline in OBS:** Across all 3 runs, OBS hosted 6 idle `sl-browser` processes (`0.02% CPU`, `0% GPU`, `427–446 MB WS`) unrelated to either ingest method. They are included in the OBS subtree totals above and subtracted when computing per-stream `obs-browser-page` cost.
- **2h/4h soak background load:** During the overnight soak, `Warudo` (`2.86 GB` WS), `OBS` (`282 MB` WS), `Firefox` (`13.5 GB`), `Chrome` (`5.5 GB`), `Discord` (`1.45 GB`), and `Steam` (`1.05 GB`) were running (`19%` GPU, `6.15 / 16.3 GB` VRAM), while `VTube Studio` and active OBS Twitch encoding were not running (`19%` GPU vs. `35%–41%` in Runs 1–3).
- **Run 3 HEVC warnings:** `events.txt` logged 5 isolated single-frame HEVC reference warnings (`Error constructing the frame RPS`) across 30 minutes on cards 1–2 with **0** late drops, **0** reconnects, and **59.90–59.93 fps** delivered.
- **Privacy sanitization:** Local machine user paths in the copied raw CSVs/summaries were replaced with `<bench-dir>` / `<user-home>`; all numeric measurements and timestamps are untouched.

---

## 6. Raw Audit Files

- Collector script (Runs 1–3): [`raw/collect-diagnostics.ps1`](raw/collect-diagnostics.ps1)
- Run 1 (4 OBS Browser Sources): [`summary.md`](raw/run1-browser-ingest/summary.md) · [`processes.csv`](raw/run1-browser-ingest/processes.csv) · [`system.csv`](raw/run1-browser-ingest/system.csv) · [`send-windows.csv`](raw/run1-browser-ingest/send-windows.csv) · [`events.txt`](raw/run1-browser-ingest/events.txt)
- Run 2 (2 Spout Receivers, duplicated in OBS): [`summary.md`](raw/run2-spout-ingest-2stream/summary.md) · [`processes.csv`](raw/run2-spout-ingest-2stream/processes.csv) · [`system.csv`](raw/run2-spout-ingest-2stream/system.csv) · [`cards.csv`](raw/run2-spout-ingest-2stream/cards.csv) · [`send-windows.csv`](raw/run2-spout-ingest-2stream/send-windows.csv) · [`events.txt`](raw/run2-spout-ingest-2stream/events.txt)
- Run 3 (5 Spout Receivers — H.264 / HEVC / AV1): [`summary.md`](raw/run3-spout-ingest-5stream/summary.md) · [`processes.csv`](raw/run3-spout-ingest-5stream/processes.csv) · [`system.csv`](raw/run3-spout-ingest-5stream/system.csv) · [`cards.csv`](raw/run3-spout-ingest-5stream/cards.csv) · [`send-windows.csv`](raw/run3-spout-ingest-5stream/send-windows.csv) · [`events.txt`](raw/run3-spout-ingest-5stream/events.txt)
- 2-Hour Soak + 4-Hour Validation: [`soak_2hr_20261207_222045_summary.txt`](raw/soak-2hr-4hr-3send-3recv/soak_2hr_20261207_222045_summary.txt) · [`soak_2hr_20261207_222045.csv`](raw/soak-2hr-4hr-3send-3recv/soak_2hr_20261207_222045.csv) · [`monitor_resources.ps1`](raw/soak-2hr-4hr-3send-3recv/monitor_resources.ps1)
