# Spout Put receiver diagnostic capture

- Window: 1800 s (warm-up 30s excluded), 900 samples at 2s.
- Started: 2026-12-07T12:28:47.9643287-06:00  Finished: 2026-12-07T12:58:47.9787529-06:00
- Label: v3-5stream-30m
- Host: 32 logical cores, Microsoft Windows NT 10.0.26200.0
- PIDs: app=8972, 10084, 19748, 28064, 46276 obs=20784 game=38172

## Process cost (system-wide CPU %; GPU engine sum can exceed 100)

| Role | CPU median | CPU p95 | CPU max | CPU mean | CPU min | CPU stddev |
|---|---:|---:|---:|---:|---:|---:|
| app | 0.22% | 0.44% | 1.78% | 0.22% | 0% | 0.14 |
| worker | 0.27% | 0.54% | 1.05% | 0.29% | 0% | 0.14 |
| obs | 0.8% | 1.16% | 1.66% | 0.81% | 0.18% | 0.21 |
| game | 2.41% | 3.26% | 5.15% | 2.45% | 0.4% | 0.52 |

| Role | GPU median | GPU p95 | GPU max | GPU mean | GPU min | GPU stddev |
|---|---:|---:|---:|---:|---:|---:|
| app | 14% | 22% | 24% | 14.05% | 0% | 7.92 |
| worker | 4% | 6% | 6% | 3.82% | 1% | 1.4 |
| obs | 20% | 23% | 24% | 20.56% | 17% | 1.39 |
| game | 12% | 14% | 19% | 12.25% | 8% | 1.47 |

| Role | WS MB median | WS MB p95 | WS MB max | WS MB mean | WS MB min | WS MB stddev |
|---|---:|---:|---:|---:|---:|---:|
| app | 222.9 | 252.9 | 253.5 | 210.37 | 116.4 | 48.9 |
| worker | 107.9 | 113.2 | 113.2 | 108.85 | 103.4 | 3.06 |
| obs | 372.3 | 373.5 | 373.5 | 371.49 | 366.2 | 1.99 |
| game | 331.5 | 344 | 353.6 | 331.02 | 314.1 | 10.87 |

## OBS subtree (main process + browser sources)

Each `browser-source` row is one OBS browser source (its CEF page process); its `browser-renderer` child belongs to the same source, so per-source memory is both rows.

| Role | CEF type | Name | PID | Samples | CPU median | WS MB median | Private MB median | GPU median | Threads median |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| obs | obs-main | obs64 | 20784 | 900 | 0.8 | 372.3 | 539.6 | 20 | 268 |
| obs-child | browser-aux | sl-browser | 28256 | 900 | 0.02 | 174.1 | 99.1 | 0 | 89 |
| obs-child | browser-aux | sl-browser-page | 31336 | 900 | 0 | 74.6 | 72.3 | 0 | 54 |
| obs-child | browser-aux | sl-browser-page | 4464 | 900 | 0 | 35.6 | 14.1 | 0 | 20 |
| obs-child | browser-aux | sl-browser-page | 12164 | 900 | 0 | 17.2 | 9.2 | 0 | 11 |
| obs-child | browser-aux | sl-browser-page | 38888 | 900 | 0 | 32.2 | 18.5 | 0 | 16 |
| obs-child | browser-aux | sl-browser-page | 33044 | 900 | 0 | 112.3 | 53.3 | 0 | 42 |

| OBS subtree total | Median | P95 | Max | Mean | Min | StdDev |
|---|---:|---:|---:|---:|---:|---:|
| CPU % (all OBS processes) | 0.83% | 1.22% | 1.75% | 0.85% | 0.18% | 0.22 |
| Working set MB | 818.4 | 832 | 832.9 | 818.55 | 811.2 | 3.96 |
| Private MB | 806.7 | 810.9 | 811.8 | 806.75 | 799.7 | 2.42 |
| GPU engine sum | 20 | 23 | 24 | 20.56 | 17 | 1.39 |
| Browser sources (count) | 0 | 0 | 0 | 0 | 0 | 0 |
| Browser WS MB (page + renderer) | 0 | 0 | 0 | 0 | 0 | 0 |

## OBS internal stats (obs-websocket GetStats)

| Metric | Median | P95 | Max | Mean | Min | StdDev |
|---|---:|---:|---:|---:|---:|---:|
| OBS active FPS | 60 | 60 | 60 | 60 | 59.02 | 0.05 |
| OBS average render ms | 0.81 | 0.96 | 1.45 | 0.82 | 0.63 | 0.09 |
| OBS CPU % | 0.81% | 0.96% | 1.47% | 0.81% | 0.49% | 0.11 |
| OBS memory MB | 372.28 | 373.46 | 373.52 | 371.49 | 366.16 | 1.99 |

- Render skipped frames over the window: **6** (of +107444 rendered).
- Output skipped frames over the window: **6** (of +107444 output).

## System-wide CPU (answers the idle-time question)

| Metric | Median | P95 | Max | Mean | Min | StdDev |
|---|---:|---:|---:|---:|---:|---:|
| System CPU % | 40.2% | 47% | 51.5% | 39.91% | 25.1% | 4.58 |
| System CPU idle % | 59.1% | 63.5% | 75.2% | 59.26% | 45.2% | 3.32 |
| Host GPU % | 41% | 44% | 49% | 41.13% | 27% | 2.73 |

## Background load (per-tick totals: Firefox, Warudo, VTS)

| Role | Samples | CPU median | CPU p95 | CPU max | GPU median | GPU p95 | WS MB median |
|---|---:|---:|---:|---:|---:|---:|---:|
| firefox | 900 | 1.59% | 3.79% | 7.7% | 0% | 0% | 5023.6 |
| warudo | 900 | 6.13% | 8.35% | 14.3% | 8% | 9% | 3272.2 |
| vts | 900 | 5.18% | 7.95% | 12.54% | 1% | 2% | 883.3 |

## App instances (multi-sender stress)

| Role | PID | Path | Samples | CPU median | CPU p95 | CPU max | GPU median | WS MB median | Threads median |
|---|---:|---|---:|---:|---:|---:|---:|---:|---:|
| app | 8972 | <bench-dir>\spout-put.exe | 900 | 0.05 | 0.1 | 0.35 | 0 | 116.5 | 111 |
| app | 10084 | <bench-dir>\spout-put.exe | 900 | 0.29 | 0.46 | 0.73 | 22 | 252.4 | 164 |
| app | 19748 | <bench-dir>\spout-put.exe | 900 | 0.27 | 0.46 | 1.78 | 14 | 246.7 | 166 |
| app | 28064 | <bench-dir>\spout-put.exe | 900 | 0.27 | 0.44 | 1.11 | 22 | 216.9 | 165 |
| app | 46276 | <bench-dir>\spout-put.exe | 900 | 0.22 | 0.39 | 1.62 | 13 | 223.1 | 164 |
| worker | 27968 | <bench-dir>\spout-put-receiver.exe | 900 | 0.29 | 0.56 | 0.95 | 4 | 105.6 | 111 |
| worker | 47152 | <bench-dir>\spout-put-receiver.exe | 900 | 0.34 | 0.61 | 1.05 | 4 | 111.9 | 111 |
| worker | 47820 | <bench-dir>\spout-put-receiver.exe | 900 | 0.29 | 0.54 | 0.84 | 4 | 107.9 | 111 |
| worker | 48652 | <bench-dir>\spout-put-receiver.exe | 900 | 0.29 | 0.54 | 0.98 | 6 | 106.6 | 111 |
| worker | 49072 | <bench-dir>\spout-put-receiver.exe | 900 | 0.17 | 0.34 | 0.62 | 2 | 113 | 111 |

## Receive cards (live diagnostics JSON)

| Sender | Card indices | fps mean | fps min | fps max | fps stddev | bitrate mean | late_drops delta | reconnects delta | decoder |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| SpoutPut: PixiTest | 0 | 59.97 | 58 | 61 | 0.58 | 11963.56 | 0 | 0 | FFmpeg D3D11VA |
| SpoutPut: VTSTEST | 1 | 59.9 | 57.94 | 62 | 0.62 | 11946.97 | 0 | 0 | FFmpeg D3D11VA |
| SpoutPut: PixiTest2 | 2 | 59.93 | 57 | 62 | 0.64 | 11976.87 | 0 | 0 | FFmpeg D3D11VA |
| SpoutPut: PilotNocturneCollab | 3 | 60.02 | 57.2 | 62 | 0.6 | 12016.72 | 0 | 0 | FFmpeg D3D11VA |
| SpoutPut: gamecapturecurrent | 4 | 31.38 | 27.64 | 54.24 | 2.55 | 6280.34 | 0 | 0 | FFmpeg D3D11VA |

- States observed: live

## Sender-side cadence (captured app logs)

| Log | Windows | fps mean | fps min | fps max | fps stddev |
|---|---:|---:|---:|---:|---:|
| spout-put-debug.log | 363 | 60.11 | 59.8 | 60.2 | 0.11 |
| spout-put-debug-0e6bbb9b-8598-4307-a78b-08b5820075e2.log | 362 | 60.11 | 59.8 | 60.2 | 0.11 |
| spout-put-debug-f9b24c8c-5105-42e7-9db0-fde68b4a0d30.log | 362 | 60.11 | 59.8 | 60.2 | 0.11 |
| spout-put-debug-ff51a155-9dad-4c59-88f7-73ee89eb936c.log | 362 | 60.11 | 59.8 | 60.2 | 0.11 |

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

