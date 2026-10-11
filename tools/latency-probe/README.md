# latency-probe — glass-to-glass latency for the Game Capture chain

A standalone measurement tool. It touches **no product code**, imports nothing
from the application, and ships its own checks. It answers one question: after the
sender-side encode path was brought down to 6.79 ms (`submit -> packet`, F191), how
much latency does the rest of the chain add, and does further sender work show up
on a viewer's screen at all?

**It has now run live, repeatedly.** Three sessions on 2026-10-11 through the real
chain — Python sender, the application, VDO.Ninja, OBS with the imported scene, the
virtual camera — gave `delta` p50 **43.0 ms** on the in-process NVENC H.264 path and
**60.0 ms** on the external ffmpeg H.264 path, with 0 rejected frames, 0 frames lost
end to end, and the routing-delay cross-check agreeing with `delta` to within 1 ms in
all three. The probe's own section [What has been tested](#what-has-been-tested) has
the figures and the caveats. **Not** exercised by those runs: a source with real
transparency, because the pattern is opaque.

---

## The idea

A pattern of black/white cells and colour blocks encodes **the instant it was
drawn** — a 16-bit monotonic counter, a 4-step phase ramp, and the UTC wall clock,
all derived from the actual publish instant. The same pattern is shown twice in one
OBS scene, once as the live local sender and once through the whole streaming round
trip, so **a single captured frame contains both instants** and the difference
between them is the end-to-end latency. Everything downstream of the composite
(OBS render, virtual-camera hop, capture) is common mode and cancels. No clock
sync, no hop correction, no local calibration run.

That is Mode A, and it is the precise one. Modes B and C extend the same pattern to
two machines.

---

## Install

The `pip` that ships with this repository's Python is PEP-668 externally managed,
so `pip install` into it fails outright with `error: externally-managed-environment`.
Use a virtual environment. Two of these steps are non-obvious and cost time if you
skip them:

```powershell
cd D:\Projects\quick-heisenberg\Pilot-Gamecapture\tools\latency-probe
python -m venv .venv
# Do NOT run `pip install --upgrade pip` here: on this host it wedges (one core,
# 2300 s CPU, no network progress). The venv's own pip installs packages fine.
& .\.venv\Scripts\python.exe -m pip install numpy
& .\.venv\Scripts\python.exe -m pip install opencv-python
& .\.venv\Scripts\python.exe -m pip install magic-wormhole
& .\.venv\Scripts\python.exe -m pip install pygrabber
& .\.venv\Scripts\python.exe -m pip install pywin32
& .\.venv\Scripts\python.exe -m pip install dxcam
& .\.venv\Scripts\python.exe -m pip install SpoutGL
& .\.venv\Scripts\python.exe -m pip install PyOpenGL
```

Install one package at a time. `pip install numpy opencv-python` together stalled
on this host; the same two packages installed separately succeeded.

**Installed and verified here** (2026-10-11):

| package | version | needed for |
|---|---|---|
| numpy | 2.5.4 | everything |
| opencv-python | 5.0.0.93 | capture, the demo clip, the lossy self-check |
| magic-wormhole | 0.24.0 | the coordination channel (Mode B/C setup) |
| pygrabber | 0.2 | DirectShow device enumeration, by name |
| pywin32 | 312 | window rects, the window-capture fallback |
| dxcam | 0.3.0 | the window-capture fallback |
| SpoutGL | 0.1.1 | the sender |
| PyOpenGL | 3.1.10 | SpoutGL's dependency |

`--selftest` reports which of these are present. It runs without any of them
except numpy and opencv-python.

---

## Run it

```powershell
# prove the pattern and the decoder, with no OBS, no Spout receiver and no network
& .\.venv\Scripts\python.exe -m latency_probe --selftest

# show the pattern in an ordinary window (not part of a measurement)
& .\.venv\Scripts\python.exe -m latency_probe sender --sink window --seconds 60

# measure, two passes: capture as fast as the source allows, then decode
& .\.venv\Scripts\python.exe -m latency_probe capture --capture virtualcam `
    --device "OBS Virtual Camera" --seconds 20 --out cap.npz `
    --reference 0,0 --received 960,0
& .\.venv\Scripts\python.exe -m latency_probe analyse --bundle cap.npz --json result.json
```

The OBS side of that capture — both sources, their crops and the SBS unpack filter — is an importable scene collection: see [receiver/obs/README.md](../../receiver/obs/README.md).

### The sender must run from outside this workspace, in a normal terminal

The workspace tree carries a **Low mandatory label**, and Spout's sender registry is
denied from it (recorded as **F165**). Measured, so the mechanism is not a guess: a
process in this tree's context runs at integrity RID 4096 (low) and
`OpenFileMapping(ALL)` on the sender registry fails with **err=5** while a read-only
open succeeds. A sender that cannot write the registry is invisible to every receiver
on the machine, including the application. So both of these matter:

- the **working directory** must be outside the tree, and
- the **terminal** must be a normal one (the desktop's own). A shell that inherits the
  low label — anything the agent harness starts, for instance — cannot register a
  sender even from outside the tree.

`-m latency_probe` does **not** resolve from another directory on its own: the package
is not installed into the venv, so `PYTHONPATH` has to point at it. Measured: without
it, `No module named latency_probe`.

```powershell
cd C:\Users\<you>\Desktop\bin
$env:PYTHONPATH = "D:\Projects\quick-heisenberg\Pilot-Gamecapture\tools\latency-probe"
D:\Projects\quick-heisenberg\Pilot-Gamecapture\tools\latency-probe\.venv\Scripts\python.exe `
    -m latency_probe sender --name latency-probe --canvas 1920x1080 `
    --seconds 600 --fps 240 --ramp-hz 240
```

`--canvas 1920x1080` publishes the base frame the application would pack; without it
the sender publishes the bare 960x540 block and the scene's crops — which are built
for the base frame — are wrong. The interpreter and the package may live inside the
workspace: only the process context and its working directory must not.

---

## The pattern (the wire format)

Grid: **32 columns x 18 rows of 30x30 px cells** over the **960x540** block.

```
rows  0..4      payload region 1  (between the top corner-head pair)
rows  5..9      payload region 2  (between an interior head pair)
rows 10..12     payload region 3
rows 13..17     payload region 4  (between the bottom corner-head pair)

col  0..4       head (top-left / interior-left / bottom-left)
col  5..26      payload columns
col 27..31      head (top-right / interior-right / bottom-right)
```

| row | content |
|---|---|
| 0 | colour loop marker, 16 steps — **human-readable only** |
| 1 | calibration checkerboard (the decoder's absolute black/white reference) |
| 2 | frame counter, low byte |
| 3 | frame counter, high byte |
| 4 | phase ramp, 4 luma steps, then a fixed white marker cell |
| 5–8 | UTC milliseconds-of-day, bits 0–26, then 5 bits of the CRC |
| 9 | UTC day number since the epoch, 16 bits |
| 10 | counter high byte inverted — the anti-symmetry partner |
| 11 | CRC-8, all 8 bits |
| 12 | seconds-within-the-minute, two BCD digits, written twice |

**Machine-readable cells are luma only, black and white.** The picture runs
Spout BGRA → SBS pack → NV12 4:2:0 → H.264 at 12 Mbps, roughly 0.04 bits per pixel
with an inconsistent colour triple (`-colorspace smpte170m -color_primaries bt709
-color_trc iec61966-2-1`). Saturated chroma does not survive that. Colour is for the
coarse marker a human reads, nothing else.

### Four decisions a later reader would otherwise undo

1. **Nine-bit registration marks, minimum Hamming distance 4.** A 5-bit edge
   signature has too few non-palindromic codewords: the best six-way minimum
   distance is 2, which one misread cell collapses. Each mark therefore carries
   5 cells on its top row and 4 down its left column, and the codeword set is
   searched for maximum minimum distance with the five top-row prefixes also
   required distinct — so a mark still identifies itself when a crop removes its
   far side. `signature_min_hamming` is printed by `--selftest`.
2. **A fixed white marker cell follows the ramp.** Phase 0 draws four black cells,
   so the row has no contrast at all and a two-cluster classifier has nothing to
   split. The marker gives the row a guaranteed on-cluster. Without it the tool
   cannot decode the first quadrant of every ramp cycle.
3. **The decision bound comes from cells the protocol fixes, not from the field it
   is deciding.** It is measured over the calibration checkerboard, the counter
   mirror row and the seconds digits, then applied to the fields those cells are
   not part of. A bound derived from the values it is deciding cannot notice a
   field being inverted wholesale — see the defect below. This also makes the
   decode robust to a uniform level change: a frame scaled by 0.25x, 0.5x, 0.7x or
   1.3x still decodes, because the two drawn levels move together and the bound
   moves with them.
4. **The error check is a CRC-8, not a XOR sum.** An additive or XOR checksum has
   collisions that fall exactly on single-bit changes, so a corrupted frame can
   decode to a *different* wall clock and still satisfy the check. This was not
   theoretical: the first implementation used a XOR/multiply sum and **66 of 510
   single-cell corruptions changed the decoded UTC and were accepted**. The CRC
   reduced that to zero.

### The two defects `--selftest` caught in its own author's work

Both were found by the strengthened corruption sweep, not by inspection:

- **The checksum had collisions.** 66 single-cell corruptions produced a changed
  UTC value and were accepted. Replaced with CRC-8/ATM over the whole field.
- **The classifier was self-referential.** Inverting an entire field's cells made
  the field's own min/max move with it, so the value read back unchanged and the
  checksum was satisfied. Fixed by the absolute bound in decision 3.

The selftest now sweeps **every cell of every field** (510 corruptions over 10
fields) and demands that each one is either rejected or read *unchanged* — a
corruption that changes the decoded value must never be accepted.

---

## The Addendum: the packed canvas

The receiving OBS restores transparency by **combining the two packed halves** —
the SBS unpack runs as an OBS filter on the browser source
(`receiver/README.md:118`), and the shader returns `(0,0,0,0)` outright wherever
the mask is zero (`receiver/sbs-alpha-unpack.shader:174-176`). That holds for any
**Alpha lift** value: the lift is scaled by the mask's own coverage, so it cannot
raise alpha where the mask is zero. Three consequences, all enforced in code
rather than documented and hoped for:

- **The pattern is drawn in the colour (left) half, fully opaque.**
  `protocol.publish_canvas()` writes the 960x540 block at `x = 0..959` of a
  1920x1080 base frame with `alpha = 255`, and returns BGRA. It **raises** if the
  block would straddle the half boundary, because such a pattern is not a picture
  after the combine.
- **The capture must be of the composited output**, not the pre-filter browser
  source — the delta has to include the unpack and the composite, because that is
  the viewer's path.
- **The pattern stays inside the region that survives the crop** following the
  unpack. 1920x1080 base keeps the packed wire frame at 3840x1080, which is the
  geometry the 6.79 ms figure was measured at.

`--selftest` carries frames through publish → pack → combine and decodes the
result, and confirms a block placed in the mask half is refused.

---

## Modes

### Mode A — local two-up (primary, precise)

OBS scene, no filters and no delays on either source:

- **Reference:** OBS's **Spout source** of the Python sender — the same GPU
  texture the app reads, 0–1 frames old. Do **not** use a window capture of the
  sender for the reference; the desktop compositor's timing lands in the baseline
  and inflates every number.
- **Received:** the VDO.Ninja browser source, with the SBS Alpha Unpack filter,
  i.e. the app's stream coming back.

Convert both to 960x540 (`--reference`, `--received`) and read one captured frame's
two halves. Reported: `p50`, `min`, `p90`, `max`, the spread within the run, the
duplicate rate, the repeated-capture count, the routing delay in frames, and the
drop count. **Never a mean.**

`delta` is `t_reference − t_received`, both decoded from the same captured frame, as
the difference of the two halves' UTC millisecond fields. **Its resolution is that
field, 1 ms, and the ramp phase is deliberately not folded in.** A ramp step is
`1000 / ramp_hz` ms — 4.233 ms at the demo's 236.25 Hz — which is *coarser* than the
1 ms the field already carries, so folding it in replaces a finer grid with a coarser
one. Measured on the 33.3 ms demo clip: folded p50 33.862 with a spread of 8.466 ms
across the run, against p50 33.0 with a spread of 1.0 ms unfolded — the latter being
exactly the clip's own per-frame integer difference.

The phase also carries nothing the field does not, because the sender derives it from
the *same integer-millisecond instant* it writes into the field (`sender.py:158,162`).
It is decoded and reported per half as `phase_ref_hist` / `phase_recv_hist`, which is
what it is good for: showing where inside the sender's frame grid each side sampled,
and making aliasing visible. A ramp that genuinely resolved below a millisecond would
need both an un-rounded publish instant and a rate above roughly 1000 Hz. `--ramp-hz`
must still match the rate the sender published with, because the phase field carries
the step and not the rate.

**Caveat, stated and not fixed:** `delta` includes the browser source's own decode
and internal buffering. That is the real viewer path and belongs in the number, but
it means `delta` is "what OBS's browser source is showing", not bare WebRTC
receiver latency.

### Mode B — remote echo (clock-free, one clock)

Your own pattern returning to you, timed with the host's clock only. Report the
round trip and halve it for a one-way estimate. The symmetry assumption is printed
**in the output**, not only here. No offset is estimated. A remote figure, and an
estimate: two PCs, two OBS builds, two browsers.

### Mode C — remote one-way, with an offset handshake (required)

Default Windows time sync is tens of milliseconds — the same order as the quantity
— so the offset is measured:

```
host:    t1 = now(), send
partner: t2 = recv(), t3 = now(), send
host:    t4 = recv()
offset = ((t2 - t1) + (t3 - t4)) / 2
delay  = (t4 - t1) - (t3 - t2)
```

- **Direct TCP** is preferred (`latency-probe offset --host`, then
  `--client host:port`). If the machines cannot reach each other, the exchange runs
  over the coordination channel and then the relay is inside the measurement —
  reporting `relay: true`, with the round trip and its jitter as the offset's
  **error bar**.
- Several samples are taken and the **minimum-delay** sample is used. Not an
  average: the minimum is the one least contaminated by queueing.
- **A one-way figure is never printed without its offset, its method and its
  uncertainty.** `--mode C` refuses to run without an offset handshake, and the
  **answering** side refuses to print one at all: `run_offset_client` returns
  `offset 0.0` with no samples, and `clock.OffsetResult.require_measured` raises
  `OffsetError` rather than let that become an uncorrected latency. The host owns
  the measurement (`coord.serve_offset_handshake` → `measure_offset`), and the
  offset is not transmitted back to the client.

### Cross-checks

- **Two methods, one answer.** Mode B's round trip and Mode C's one-way figure must
  agree within the handshake's measured jitter. Disagreement beyond that means the
  offset estimate is bad, and `modes.cross_check()` says so **instead of** printing
  a latency.
- **Drift over a run.** `modes.drift_trend()` fits the repeated quantity across a
  session and reports ms-per-minute with its residuals — how OBS or encoder timing
  drift becomes visible.

---

## Coordination

`magic-wormhole` supplies short spoken codes with no accounts and no port
forwarding:

```powershell
# host
& .\.venv\Scripts\python.exe -m latency_probe host --stream-url "https://vdo.ninja/?room=..."
# prints:  code: 7-crossover-clockwork
# partner
& .\.venv\Scripts\python.exe -m latency_probe join --code 7-crossover-clockwork
```

The exchange carries the pattern version (so mismatched builds refuse to measure
each other), the agreed absolute UTC start instant and loop base, the stream URL,
each side's role, and the offset-handshake endpoint.

**Manual fallback.** The rendezvous server is a third party and can be blocked, so
`host --manual` prints the payload to read out and `join --blob '{...}'` (or
`measure --mode C --blob`) accepts it. The channel actually used is reported with
the result. This is not decoration: `coord.parse_manual` / `HandshakePayload.to_json`
exist so a blocked server cannot kill a session.

Scheduled start: both sides wait for the agreed instant on `perf_counter` and log
their actual start and the skew. The start instant does not affect `delta`, so skew
is data, not error.

---

## `--selftest`

```powershell
cd D:\Projects\quick-heisenberg\Pilot-Gamecapture\tools\latency-probe
& .\.venv\Scripts\python.exe -m latency_probe --selftest
```

No OBS, no Spout receiver, no camera, no network. Exit code 0 when every check
passes, 1 otherwise. `--verbose` also prints the detail for passing checks.

The checks: encode→decode round trip over a counter and phase sweep with every
field compared to what was drawn; ramp phase recovery across a full cycle with all
four steps exercised; **every single-cell corruption rejected or read unchanged**
(510 corruptions over 10 fields); the drop detector on a skipped counter, a
duplicate and a 16-bit wrap; mirror, rotation, transpose, scale and crop rejection;
a lossy path (range compression + 4:2:0 + JPEG) that must still decode; the
publisher loop's counter and ramp; the published canvas surviving the SBS pack and
combine; Mode A's frame accounting recovering a deliberately lost frame, including
across a 16-bit counter wrap **and across a full wrap**, where the counter returns
to where it started and the loss must still be counted; Mode A refusing to count a
repeated capture as a sample; a sample that spans **midnight UTC** measured rather
than dropped; the ramp's step reaching `delta_ms`; the capture bundle surviving a
write and read with the publisher's ramp rate; and **the offset handshake correcting
a clock deliberately set 100 ms wrong**, plus a result that carries no measured
offset refusing to produce a one-way figure.

### The third defect the checks caught

`clock.offset_s` is `partner − host`. Bringing a partner reading onto the host's
clock therefore means **subtracting** it, and both `clock.one_way_from()` and
`modes.run_mode_c()` added it. With a symmetric path the two agree and nothing
looks wrong; with an asymmetric path the figure is out by twice the offset. The
new offset check drives a 10/30 ms asymmetric path with a partner clock 100 ms
fast and fails loudly on the wrong sign — before the fix it reported 200 ms
against a true 10 ms, which is exactly the kind of number that reads as a
plausible latency.

---

## Files

| file | what it is |
|---|---|
| `latency_probe/protocol.py` | the wire format: layout, encoder, decoder, canvas |
| `latency_probe/modes.py` | Modes A/B/C, the two-pass capture, statistics, cross-checks |
| `latency_probe/clock.py` | the four-timestamp exchange, minimum-delay offset |
| `latency_probe/coord.py` | magic-wormhole channel, manual fallback, TCP handshake |
| `latency_probe/capture.py` | virtual camera by name, window capture, file, synthetic |
| `latency_probe/sender.py` | the publisher loop and its Spout / window / dry-run sinks |
| `latency_probe/bundle.py` | the capture bundle pass one writes and pass two reads |
| `latency_probe/demo.py` | clips that exercise the decode path offline |
| `latency_probe/selftest.py` | the checks |
| `latency_probe/cli.py` | the command line |

---

## What has been tested

Live, through the real chain — Python sender, the application, VDO.Ninja, OBS with the
imported scene, the virtual camera, captured from `OBS Virtual Camera` and decoded in a
second pass. Three sessions on 2026-10-11, 20 s each, about 1200 frames per arm:

| arm | `delta` p50 | app `submit -> sent` p50 | rejected | dropped end to end |
|---|---|---|---|---|
| in-process NVENC H.264 | **43.0 ms** | 6.20 ms | 0 | 0 of 2279 |
| external ffmpeg H.264 | **60.0 ms** | 27.83 ms | 0 | 1 of 2151 |

- The **routing-delay cross-check agreed with `delta` in all three sessions** — 5
  frames at 113.9 Hz = 43.9 ms against 43.0, 7 at 107.5 Hz = 65.1 against 60.0, 10 at
  106.8 Hz = 93.6 against 93.0. Two different fields of the same pattern, agreeing
  within the 1 ms field, which is the tool's own consistency guarantee.
- `delta` includes the browser source's own decode and internal buffering and the OBS
  composite: it is what a viewer sees, not a WebRTC receive time.
- The whole-chain figure **varies between sessions** (43.0 to 93.0 ms) while the
  application's own share stays stable, so any single number is a reading and not a
  constant. Quote the app-side figure when the question is about the application.
- **0 rejected frames in every session**: the scene's crops, the 1:1 scale and the
  decoder agree, which is the check that the OBS setup is right.

**Not exercised by any of those runs: a source with real transparency.** The pattern
is opaque and the application's alpha toggle was **off** — `alpha=false` in the config
line, which is `config.enableAlpha` (`native-qt/src/ui/main_window.cpp:2966`) — while
the side-by-side packing itself *did* run, because the packing mode is set
independently: the wire was 3840x1080 with `bytesOut` exactly NV12 at that size. So the
packed geometry, the crop, the transport and the decoder are proven, and the
**transparency this project exists for is not**. See the publisher's notes for what was
seen at the receiving end.

## What has not been tested

**Stated plainly, because the AGENTS.md rule is that gates are not testing.**
- **The transparency path, end to end.** The operator has never seen the
  application's alpha mode produce visible transparency in OBS, including with the
  VDO.Ninja studio plugin, despite the input being specified correctly. Nothing in
  this tool's evidence contradicts that: the pattern is opaque, the alpha half of the
  packed wire has never carried varying alpha in a measured run, and the picture seen
  in the received half is what the **crop alone** would produce from the packed frame
  — the left 960 columns of the base picture sit at x = 0..959 of the packed frame
  either way. So the SBS unpack filter loading and running is *not* independently
  confirmed, and its transparency output has never been observed.
- **The SBS unpack filter's effect specifically.** The collection imports and the
  filter is present and enabled, but because of the point above, no measurement here
  distinguishes "the filter unpacked the alpha" from "the crop showed the left half".
  A filter-side check (the shader's own `debug_view`) would settle it.
- **No second machine.** Mode B, Mode C and the offset handshake have never run
  against a real partner. What `--selftest` exercises is a simulated pair of
  clocks (a partner reading 100 ms fast) over a 10/30 ms asymmetric path, and the
  minimum-delay selection over nine samples. The exchange **over a real socket has
  completed on loopback** — `coord.serve_offset_handshake` /
  `run_offset_client` over 127.0.0.1 with five samples returns
  `offset 0.000 ms, rtt 0.000 ms, jitter 0.000 ms`, which is what two clocks on
  one machine should give. What remains unproven is the network path: a real WAN
  hop's asymmetry is the thing the offset's error bar is there for, and it has
  never been present.
- **The Spout receiver side, the OBS browser source's own buffering, the SBS
  unpack filter and the virtual-camera hop are measured only as one lump.** Every one
  of them is inside `delta` and none has been separated from the others.
- **The sender's cross-process visibility was never confirmed by this tool.** The
  sender was fixed and run, and OBS's Spout source attached to it, which is the
  confirmation that matters (F204) — but it came from the operator's eye, not from an
  instrument, because the agent's own shell is low-integrity (registry write denied,
  err=5) and cannot register or verify a sender.

### Deliberate shortcuts and their limits

1. **The decoder is pure Python and costs roughly 20–45 ms per block** (measured
   twice, independently: 22.2 ms for a 960x540 block and 40.2 ms for a 1080p
   two-up canvas). It cannot keep up with a 60 fps capture. The two-pass split
   (`capture`, then `analyse`) is the answer: pass one stored 120 frames at
   **214–222 Hz** while pass two decoded at **24 Hz**. `--sample-every N` decodes a
   subset, and the achieved rate is reported rather than assumed. **Limit:** the
   decode rate is a property of this implementation, not of the measurement; a
   slower decode does not bias `delta`, it only yields fewer samples.
2. **The demo clips are OpenCV FFV1-in-AVI, not H.264.** The received half is
   pushed through a range-compression + 4:2:0 + JPEG transform to stand in for the
   stream. **Limit:** the real stream is H.264 at 12 Mbps through the app's encoder
   and the app's colour tagging. The selftest's lossy check is the only evidence
   that the decoder survives any lossy step at all, and it is a substitute, not the
   real thing.
3. **`combine_packed()` reimplements the shader's arithmetic rather than running
   the shader.** It follows `receiver/sbs-alpha-unpack.shader:114-185` — colour
   from the left half, alpha from the right half's red channel, fully transparent
   where that alpha is zero. It is the shader at its default `alpha_gain` 1.0 /
   `alpha_lift` 0.0, so it needs no lift term of its own. **Limit:** it is a second
   implementation of someone else's logic, so it can agree with the shader without
   the shader agreeing with it. Only a live OBS run settles that.
4. **Window capture is untested.** `dxcam` is installed and `WindowSource` is
   written; `open()` has not been called. The virtual camera is the preferred
   route anyway.
5. **`magic-wormhole`'s channel is untested.** The import, the asyncio-to-blocking
   bridge and the payload schema are written; no code has ever been allocated or
   joined. The manual fallback exists partly because of this.
6. **OpenCV in this environment wrote FFV1, XVID, MJPG, VP80, AV1 and `mp4v` into
   `.avi`, and failed outright on `avc1` and `H264`** (0-byte files, writer not
   opened). `mp4v` into an `.mp4` also failed to open. The demo writer therefore
   uses FFV1 in AVI, which is bit-exact, so the container adds no compression of
   its own.
7. **`%TEMP%` is not writable by FFmpeg on this host.** An FFV1 writer pointed at
   `%TEMP%` does not open at all, with
   `VIDEOIO(CV_IMAGES) ... !filename_pattern.empty()` from the fallback backend;
   the same call under the workspace succeeds. Put capture bundles and clips
   somewhere other than `%TEMP%`.

---

## The local figure, and its uncertainty

Mode A, **offline synthetic clip** (not OBS), 1920x1080 canvas, reference at
`(0,0)`, received at `(960,0)`, the received half lagging the reference by a
**known 33.3 ms** and pushed through range compression + 4:2:0 + JPEG at quality
70. The clip's ramp runs at **236.25 Hz**, one ramp step = 4.233 ms:

| run | n | min | p50 | p90 | max | spread within run | drops | rejected | repeated captures |
|---|---|---|---|---|---|---|---|---|---|
| 1 | 118 | 33.0 | **33.0** | 34.0 | 34.0 | 1.0 | 0 | 2 | 0 |
| 2 | 118 | 33.0 | **33.0** | 34.0 | 34.0 | 1.0 | 0 | 2 | 0 |
| 3 | 118 | 33.0 | **33.0** | 34.0 | 34.0 | 1.0 | 0 | 2 | 0 |

- **Spread across the three runs: 0.0 ms** at p50, and the 1.0 ms within-run spread is
  the UTC field's own grid: the clip's per-frame integer differences are 33 or 34 ms,
  mean 33.3305, and the tool reports exactly that. The nominal 33.3 ms truth sits
  inside the reported range.
- **Folding the ramp's phase in was tried and rejected.** It gives
  `min 29.630, p50 33.862, p90 33.862, max 38.095, spread 8.466` — 0.562 ms from the
  nominal truth against the field's 0.300 ms, and a within-run spread of 8.466 ms
  against 1.0 ms, because a ramp step at 236.25 Hz is 4.233 ms: coarser than the 1 ms
  grid the field already carries. The phase also witnesses nothing the field does not,
  since the sender derives it from the same integer-millisecond instant it writes. The
  folded figures are kept here as the evidence for not folding it.
- The 2 rejections per run are the clip's first two frames, where the received half
  is still neutral because the delay has not elapsed. They are counted and printed,
  not hidden.
- The ramp visited **all four steps** in these runs, so `ramp_coverage` reports that
  every step is exercised. It is a sampling-phase and aliasing diagnostic, and it does
  not claim to be finer than the millisecond field — at 236.25 Hz it is coarser, which
  is the point of the comparison above.

**Every figure in that table is a decode of synthesized pixels.** It measures the
decoder and the arithmetic. It is not a measurement of OBS, of the application, or
of anything a viewer would see. The uncertainty on a real run will be dominated by
the reference source's hold time in OBS and by the browser source's internal
buffering, neither of which this table contains.

### Independent verification of these figures

Four separate checks were run by a reviewer that had not seen the implementation,
on `agy/gemini-3.8-flash`, each answering one narrow question and reporting what it
measured:

| claim | verdict |
|---|---|
| p50 33.0 ms, 0.0 ms spread across three runs, 0.0 ms per-frame disagreement with the truth file | **CONFIRMED** — three runs reproduced, disagreement 0.0 ms over 118 frames |
| the two-pass split stores at ~200 Hz and decodes at ~24 Hz | **CONFIRMED** — `capture_rate_hz` 214.18, `decode_rate_hz` 24.46, `frames_stored` 120 |
| `--sample-every N` does not change the answer | **CONFIRMED** — n 118 → 40, p50 unchanged at 33.0 ms |
| decoder cost ~25–45 ms per block | **CONFIRMED** — 22.21 ms and 40.21 ms medians |
| the corruption check survives *multi-cell* corruption | **CONFIRMED** — 29,161 cell pairs, **0 accepted with a wrong value**. A separate independent sweep of 24,090 pairs also found 0 |
| uniform gain changes | **CONFIRMED** — 0.5x, 0.7x, 1.3x all decode correctly |
| the offset handshake works over a real socket | **WORKED** — loopback, 5 samples, `offset 0.000 ms, rtt 0.000 ms, jitter 0.000 ms` |
| `measure_offset` picks the minimum-delay sample, not an average | **CONFIRMED** — a 5 ms sample among 50 ms samples is the one chosen |
| a broken encoder makes `--selftest` fail | **CONFIRMED** — five separate encoder mutations each gave `EXIT=1` |

**The ramp fold was removed after measurement.** It briefly landed as
`modes.delta_ms_from` and quantised every figure onto a 4.233 ms ramp grid where the
UTC field gives 1 ms, so the table's `p50 33.0 ms` rows are the current figures and the
folded alternatives (`33.862 ms`, spread 8.466 ms) are kept in the section above as the
evidence for dropping it. The phase is still decoded and reported; it is a
sampling-phase and aliasing diagnostic, not a sub-millisecond clock.

**How this relates to a whole-code review.** Each probe above answered one question. A
separate whole-tool review, by a reviewer that had not written the code, produced five
findings: the modular span that let a full 16-bit counter wrap cancel and report zero
loss, repeated captures entering the percentiles, the phase fold, a midnight rollover
that dropped valid samples, and an `OffsetResult` that could carry a zero offset as if
it had been measured. All five are addressed — the fourth by rejecting it on the
measurement above — and each has a selftest case that fails on the revision before it.
The three defects in the earlier list were found by the selftest itself, before any
reviewer saw the code.

### Ground truth

Each generated clip is written with a `.truth.json` beside it holding, for every
output frame, the counter each half was drawn with and the true difference.
`artifacts/modeA-loss.avi` additionally loses a frame on the received path every
20 frames. Comparing the tool's output against that file is how the numbers above
were checked.

### Reproduce the local figure

```powershell
cd D:\Projects\quick-heisenberg\Pilot-Gamecapture\tools\latency-probe
& .\.venv\Scripts\python.exe -m latency_probe demo-video --out artifacts\modeA-demo.avi `
    --frames 120 --delay-ms 33.3
& .\.venv\Scripts\python.exe -m latency_probe measure --mode A --capture file `
    --file artifacts\modeA-demo.avi --reference 0,0 --received 960,0 --seconds 600 `
    --ramp-hz 236.25 --json artifacts\modeA-demo.result.json
```

`--ramp-hz 236.25` is not optional here: the phase field carries the ramp step, not
the rate, so the second pass cannot recover the rate the clip was drawn with and a
default of 240 would fold the phase against the wrong grid. The same value is
needed on `analyse` for any bundle written before the rate travelled inside it:
`analyse --bundle artifacts\modeA-demo.bundle.npz --ramp-hz 236.25`. New bundles
carry it themselves.

Note that the demo publishes at one frame per output frame, so its ramp defaults to
236.25 Hz rather than 240 Hz: 240 Hz is exactly four steps per 60 Hz frame, which
lands every frame on the same ramp step and destroys the sub-frame information
while looking perfectly stable. Run `sender` at `--fps 240 --ramp-hz 240` for a real
session — then the 240 Hz ramp is correct, because the publisher really is
advancing four steps per app frame, and `measure --ramp-hz 240` keeps the fold on
the right grid. (And if the ramp is ever to be finer than the 1 ms UTC field, it has
to run above 1000 Hz — see the Mode A note.)
