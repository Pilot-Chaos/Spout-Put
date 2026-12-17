# Spout Put receiver diagnostic capture

- Window: 1800 s (warm-up 30s excluded), 900 samples at 2s.
- Started: 2026-12-07T11:09:41.3167090-06:00  Finished: 2026-12-07T11:39:41.3212193-06:00
- Label: sending-only-30m
- Host: 32 logical cores, Microsoft Windows NT 10.0.26200.0
- PIDs: app=37192 obs=11208 game=36516

## Process cost (system-wide CPU %; GPU engine sum can exceed 100)

| Role | CPU median | CPU p95 | CPU max | CPU mean | CPU min | CPU stddev |
|---|---:|---:|---:|---:|---:|---:|
| app | 0.37% | 0.56% | 0.95% | 0.38% | 0% | 0.11 |
| worker | - | - | - | - | - | - |
| obs | 0.88% | 1.37% | 2.97% | 0.91% | 0% | 0.3 |
| game | 2.42% | 3.21% | 5.33% | 2.43% | 0.32% | 0.49 |

| Role | GPU median | GPU p95 | GPU max | GPU mean | GPU min | GPU stddev |
|---|---:|---:|---:|---:|---:|---:|
| app | 15% | 16% | 20% | 14.71% | 13% | 1.19 |
| worker | - | - | - | - | - | - |
| obs | 21% | 23% | 26% | 21.04% | 18% | 1.24 |
| game | 12% | 17% | 23% | 12.78% | 9% | 2.34 |

| Role | WS MB median | WS MB p95 | WS MB max | WS MB mean | WS MB min | WS MB stddev |
|---|---:|---:|---:|---:|---:|---:|
| app | 222.8 | 223 | 223 | 222.5 | 220.7 | 0.52 |
| worker | - | - | - | - | - | - |
| obs | 466.7 | 472.5 | 512.1 | 468.19 | 464.5 | 7.46 |
| game | 328.15 | 342.6 | 349 | 329.17 | 306.1 | 10.69 |

## OBS subtree (main process + browser sources)

Each `browser-source` row is one OBS browser source (its CEF page process); its `browser-renderer` child belongs to the same source, so per-source memory is both rows.

| Role | CEF type | Name | PID | Samples | CPU median | WS MB median | Private MB median | GPU median | Threads median |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| obs | obs-main | obs64 | 11208 | 900 | 0.88 | 466.7 | 839.6 | 21 | 312 |
| obs-child | browser-aux | sl-browser | 6708 | 900 | 0.02 | 166.6 | 95.6 | 0 | 89 |
| obs-child | browser-source | obs-browser-page | 27824 | 900 | 0.8 | 308.4 | 634 | 14 | 156 |
| obs-child | browser-source | obs-browser-page | 27836 | 900 | 0.29 | 37.9 | 16.2 | 0 | 22 |
| obs-child | browser-source | obs-browser-page | 27920 | 900 | 0 | 17.6 | 9.2 | 0 | 11 |
| obs-child | browser-source | obs-browser-page | 28076 | 900 | 0.19 | 145.3 | 72.8 | 0 | 41 |
| obs-child | browser-source | obs-browser-page | 28124 | 900 | 0.25 | 144.4 | 68.8 | 0 | 51 |
| obs-child | browser-source | obs-browser-page | 28428 | 900 | 0 | 20.7 | 9.5 | 0 | 12 |
| obs-child | browser-source | obs-browser-page | 30912 | 900 | 0.25 | 143.6 | 68.3 | 0 | 49 |
| obs-child | browser-source | obs-browser-page | 34044 | 900 | 0.17 | 151.1 | 79 | 0 | 41 |
| obs-child | browser-source | obs-browser-page | 7300 | 900 | 0 | 29.7 | 15.6 | 0 | 15 |
| obs-child | browser-aux | sl-browser-page | 16432 | 900 | 0 | 75.7 | 72.9 | 0 | 54 |
| obs-child | browser-aux | sl-browser-page | 21756 | 900 | 0 | 35.3 | 13.8 | 0 | 20 |
| obs-child | browser-aux | sl-browser-page | 26588 | 900 | 0 | 17 | 9.2 | 0 | 11 |
| obs-child | browser-aux | sl-browser-page | 10784 | 900 | 0 | 28.4 | 15.5 | 0 | 14 |
| obs-child | browser-aux | sl-browser-page | 2436 | 900 | 0 | 103.9 | 50.8 | 0 | 34 |

| OBS subtree total | Median | P95 | Max | Mean | Min | StdDev |
|---|---:|---:|---:|---:|---:|---:|
| CPU % (all OBS processes) | 2.93% | 4.2% | 6.31% | 2.99% | 0.41% | 0.73 |
| Working set MB | 1891.9 | 1900.4 | 1939.4 | 1892.42 | 1881.1 | 9.09 |
| Private MB | 2071.9 | 2077.3 | 2082.5 | 2072.05 | 2057 | 3.15 |
| GPU engine sum | 35 | 40 | 42 | 35.31 | 31 | 2.16 |
| Browser sources (count) | 9 | 9 | 9 | 9 | 9 | 0 |
| Browser WS MB (page + renderer) | 997.1 | 1001.6 | 1003.3 | 995.84 | 986.9 | 4.3 |

## OBS internal stats (obs-websocket GetStats)

| Metric | Median | P95 | Max | Mean | Min | StdDev |
|---|---:|---:|---:|---:|---:|---:|
| OBS active FPS | 60 | 60 | 60 | 60 | 60 | 0 |
| OBS average render ms | 0.96 | 1.15 | 1.39 | 0.96 | 0.74 | 0.11 |
| OBS CPU % | 0.91% | 1.1% | 2.81% | 0.91% | 0.15% | 0.18 |
| OBS memory MB | 466.71 | 471.51 | 512.11 | 468.17 | 464.54 | 7.44 |

- Render skipped frames over the window: **0** (of +107610 rendered).
- Output skipped frames over the window: **0** (of +107610 output).

## System-wide CPU (answers the idle-time question)

| Metric | Median | P95 | Max | Mean | Min | StdDev |
|---|---:|---:|---:|---:|---:|---:|
| System CPU % | 32.7% | 44.3% | 54.9% | 32.58% | 15.7% | 7.25 |
| System CPU idle % | 64.6% | 76.9% | 79.9% | 65.92% | 44.1% | 6.99 |
| Host GPU % | 37% | 42% | 52% | 34.12% | 22% | 6.21 |

## Background load (per-tick totals: Firefox, Warudo, VTS)

| Role | Samples | CPU median | CPU p95 | CPU max | GPU median | GPU p95 | WS MB median |
|---|---:|---:|---:|---:|---:|---:|---:|
| firefox | 900 | 1.39% | 2.88% | 7.09% | 0% | 0% | 4450.75 |
| warudo | 900 | 5.81% | 7.83% | 13.49% | 8% | 8% | 3264.9 |
| vts | 900 | 4.66% | 7.05% | 12.39% | 1% | 2% | 878.1 |

## App instances (multi-sender stress)

| Role | PID | Path | Samples | CPU median | CPU p95 | CPU max | GPU median | WS MB median | Threads median |
|---|---:|---|---:|---:|---:|---:|---:|---:|---:|
| app | 37192 | <bench-dir>\spout-put.exe | 900 | 0.37 | 0.56 | 0.95 | 15 | 222.8 | 166 |

## Receive cards (live diagnostics JSON)

_No card samples. Enable Help -> Record Diagnostics JSON to Log Folder while a card is live, then re-run._

## Sender-side cadence (captured app logs)

| Log | Windows | fps mean | fps min | fps max | fps stddev |
|---|---:|---:|---:|---:|---:|
| spout-put-debug.log | 362 | 60.12 | 60 | 60.2 | 0.1 |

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

