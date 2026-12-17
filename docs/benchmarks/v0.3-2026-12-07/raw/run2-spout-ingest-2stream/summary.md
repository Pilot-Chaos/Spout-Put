# Spout Put receiver diagnostic capture

- Window: 1800 s (warm-up 30s excluded), 900 samples at 2s.
- Started: 2026-12-07T11:48:58.3696628-06:00  Finished: 2026-12-07T12:18:58.3786228-06:00
- Label: send1-receive2-30m
- Host: 32 logical cores, Microsoft Windows NT 10.0.26200.0
- PIDs: app=8972, 30976 obs=8944 game=2916

## Process cost (system-wide CPU %; GPU engine sum can exceed 100)

| Role | CPU median | CPU p95 | CPU max | CPU mean | CPU min | CPU stddev |
|---|---:|---:|---:|---:|---:|---:|
| app | 0.12% | 0.46% | 1.18% | 0.19% | 0% | 0.17 |
| worker | 0.22% | 0.49% | 1.13% | 0.24% | 0% | 0.14 |
| obs | 0.8% | 1.13% | 2.02% | 0.81% | 0.11% | 0.19 |
| game | 2.48% | 3.21% | 5.36% | 2.49% | 0.22% | 0.47 |

| Role | GPU median | GPU p95 | GPU max | GPU mean | GPU min | GPU stddev |
|---|---:|---:|---:|---:|---:|---:|
| app | 6.5% | 16% | 16% | 7.17% | 0% | 7.19 |
| worker | 3% | 4% | 4% | 2.74% | 1% | 0.88 |
| obs | 20% | 23% | 25% | 20.07% | 18% | 1.25 |
| game | 14% | 18% | 22% | 13.91% | 10% | 2.14 |

| Role | WS MB median | WS MB p95 | WS MB max | WS MB mean | WS MB min | WS MB stddev |
|---|---:|---:|---:|---:|---:|---:|
| app | 165.1 | 246.5 | 246.7 | 168.79 | 115.8 | 53.55 |
| worker | 107 | 114.6 | 114.6 | 107.33 | 98.6 | 6.82 |
| obs | 404.1 | 406.5 | 408.6 | 404.29 | 397.7 | 2.49 |
| game | 328.25 | 342.7 | 349.9 | 329.88 | 314.2 | 10.88 |

## OBS subtree (main process + browser sources)

Each `browser-source` row is one OBS browser source (its CEF page process); its `browser-renderer` child belongs to the same source, so per-source memory is both rows.

| Role | CEF type | Name | PID | Samples | CPU median | WS MB median | Private MB median | GPU median | Threads median |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| obs | obs-main | obs64 | 8944 | 900 | 0.8 | 404.1 | 629.6 | 20 | 278 |
| obs-child | browser-aux | sl-browser | 20944 | 900 | 0.02 | 172.2 | 97.2 | 0 | 89 |
| obs-child | browser-aux | sl-browser-page | 28084 | 900 | 0 | 74.6 | 71.8 | 0 | 54 |
| obs-child | browser-aux | sl-browser-page | 27840 | 900 | 0 | 36.8 | 14.7 | 0 | 24 |
| obs-child | browser-aux | sl-browser-page | 27932 | 900 | 0 | 17.2 | 9.2 | 0 | 11 |
| obs-child | browser-aux | sl-browser-page | 27824 | 900 | 0 | 29.5 | 15.8 | 0 | 16 |
| obs-child | browser-aux | sl-browser-page | 21592 | 900 | 0 | 110.6 | 51.7 | 0 | 40 |

| OBS subtree total | Median | P95 | Max | Mean | Min | StdDev |
|---|---:|---:|---:|---:|---:|---:|
| CPU % (all OBS processes) | 0.83% | 1.16% | 2.04% | 0.84% | 0.11% | 0.19 |
| Working set MB | 847 | 848.2 | 859.7 | 845.36 | 837.4 | 2.94 |
| Private MB | 892.9 | 897.5 | 898.1 | 891.93 | 882.6 | 4.17 |
| GPU engine sum | 20 | 23 | 25 | 20.07 | 18 | 1.25 |
| Browser sources (count) | 0 | 0 | 0 | 0 | 0 | 0 |
| Browser WS MB (page + renderer) | 0 | 0 | 0 | 0 | 0 | 0 |

## OBS internal stats (obs-websocket GetStats)

| Metric | Median | P95 | Max | Mean | Min | StdDev |
|---|---:|---:|---:|---:|---:|---:|
| OBS active FPS | 60 | 60 | 60 | 60 | 60 | 0 |
| OBS average render ms | 0.72 | 0.88 | 1.12 | 0.73 | 0.54 | 0.09 |
| OBS CPU % | 0.81% | 0.98% | 1.14% | 0.81% | 0.48% | 0.1 |
| OBS memory MB | 404.06 | 406.5 | 408.42 | 404.29 | 397.7 | 2.49 |

- Render skipped frames over the window: **1** (of +107611 rendered).
- Output skipped frames over the window: **1** (of +107611 output).

## System-wide CPU (answers the idle-time question)

| Metric | Median | P95 | Max | Mean | Min | StdDev |
|---|---:|---:|---:|---:|---:|---:|
| System CPU % | 34.1% | 43.4% | 53.2% | 34.64% | 21.3% | 5.1 |
| System CPU idle % | 65.1% | 70.5% | 78.4% | 64.54% | 44.8% | 4.49 |
| Host GPU % | 35% | 39% | 42% | 35.36% | 24% | 2.51 |

## Background load (per-tick totals: Firefox, Warudo, VTS)

| Role | Samples | CPU median | CPU p95 | CPU max | GPU median | GPU p95 | WS MB median |
|---|---:|---:|---:|---:|---:|---:|---:|
| firefox | 900 | 1.54% | 2.87% | 4.04% | 0% | 0% | 4743.25 |
| warudo | 900 | 5.9% | 7.81% | 15.26% | 8% | 8% | 3266.6 |
| vts | 900 | 4.98% | 7.18% | 11.13% | 1% | 2% | 881.8 |

## App instances (multi-sender stress)

| Role | PID | Path | Samples | CPU median | CPU p95 | CPU max | GPU median | WS MB median | Threads median |
|---|---:|---|---:|---:|---:|---:|---:|---:|---:|
| app | 8972 | <bench-dir>\spout-put.exe | 900 | 0.05 | 0.1 | 0.15 | 0 | 115.9 | 111 |
| app | 30976 | <bench-dir>\spout-put.exe | 900 | 0.32 | 0.51 | 1.18 | 14 | 216.2 | 164 |
| worker | 28296 | <bench-dir>\spout-put-receiver.exe | 900 | 0.29 | 0.56 | 1.13 | 3 | 114.1 | 112 |
| worker | 46732 | <bench-dir>\spout-put-receiver.exe | 900 | 0.17 | 0.39 | 0.63 | 2 | 100.9 | 112 |

## Receive cards (live diagnostics JSON)

| Sender | Card indices | fps mean | fps min | fps max | fps stddev | bitrate mean | late_drops delta | reconnects delta | decoder |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| SpoutPut: PixiTest | 0 | 60.04 | 58.76 | 62 | 0.47 | 12024.18 | 0 | 0 | FFmpeg D3D11VA |
| SpoutPut: VTSTEST | 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |  |
| SpoutPut: PixiTest2 | 2 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |  |
| SpoutPut: Camtest | 3 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |  |
| SpoutPut: gamecapturecurrent | 4 | 36.54 | 28.74 | 56.55 | 4.95 | 7283.21 | 0 | 0 | FFmpeg D3D11VA |
| SpoutPut: Stream 6 | 5 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |  |

- States observed: live, stopped

## Sender-side cadence (captured app logs)

| Log | Windows | fps mean | fps min | fps max | fps stddev |
|---|---:|---:|---:|---:|---:|
| spout-put-debug.log | 362 | 60.11 | 59.8 | 60.2 | 0.1 |

## Artifacts

- `processes.csv`
- `system.csv`
- `cards.csv`
- `send-windows.csv`
- `events.txt`
- `app-log-tail.txt`
- `app-logs`
- `card-logs`
- `diagnostics`

## Caveats

- The diagnostics JSON refreshes on a timer while a card is live; at 2s sampling a card row can repeat the previous snapshot.
- fps is the worker's one-second latch; late_drops and reconnects are cumulative, so the summary reports deltas.
- CPU is system-wide percent (100 = all cores); GPU engine sums can exceed 100.
- GPU per process is sampled every 3 tick(s) and carried forward between samples; total_gpu_pct comes from nvidia-smi every tick. Unsampled ticks are never written as 0.
- The capture adds small observer overhead (PowerShell sampling and occasional nvidia-smi).

