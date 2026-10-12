# Latency Tool — design

Two vtubers want to know how long the partner's picture takes to reach their own
OBS. This document designs the tool that measures it, and says plainly what is
*not* verified. It is a **design plus an HTML mock**. No production code exists
yet, and nothing described here has been run end to end.

Written 2026-10-11. Working directory
`D:\Projects\quick-heisenberg\Pilot-Gamecapture`. Everything this design adds
lives under `tools/latency-tool/`.

- **Clickable prototype:** [`prototype.html`](prototype.html) — one file, no
  install, double-click it.
- **Orientation for the next maintainer:** [`README.md`](README.md).
- **Open questions for the owner:** [§13](#13-questions-for-the-owner).

---

## 0. Where I disagree with the brief (read this first)

Ten things in the brief are wrong, under-specified, or true only on one machine.
Each one changes the design, so they are first.

1. **Mode A's arithmetic does not survive two machines.** Mode A is exact
   because both decoded instants come from **one publisher on one clock**
   (`tools/latency-probe/README.md`, "Mode A"). In this topology the left half is
   published by *me* and the right half by *the partner*, so
   `delta = t_ref - t_recv` is the difference of two clocks and is meaningless on
   its own — exactly as the brief says. The mode this tool builds is therefore
   **Mode A's scene and capture + Mode C's offset handshake**, and the answer is
   `delta + offset`, not `delta`. [§1](#1-the-measurement-stated-precisely).

2. **The routing-delay cross-check does not port.** `Sample.gap_frames` is
   `protocol.drop_count(recv.counter, ref.counter)` — the difference between two
   publishers' 16-bit frame counters. On one machine both halves are the same
   publisher, so that difference is the delay in published frames and is the
   cross-check that agreed with `delta` within 1 ms. Across two machines the two
   counters are independent and started at different times: the difference is
   **noise**. A later maintainer will "fix" a missing cross-check by switching it
   back on, so it is called out here, in code comments, and in the report's list
   of fields that are deliberately not computed. Its sound replacement is in
   [§7](#7-what-the-guest-sends-back-and-how-big-it-is).

3. **Mode B is available for free and should be kept.** The canvas is 1920x1080
   and the two pattern blocks occupy (0,0) and (960,0); (0,540) and (960,540)
   are empty. Pointing the *same* generated collection at **my own** view URL
   instead of the partner's puts my own pattern in the right half, on my own
   clock — that is Mode B, the offset-free round trip, and it is also a solo
   rehearsal of the entire chain before the friend is involved. One extra
   generated collection file buys both. [§6](#6-the-obs-collection-and-the-shader).

4. **Store-then-decode is not viable inside a GUI, so the two-pass split has to
   change shape.** The probe's `capture` stores every frame undecoded because
   the decoder costs 20-45 ms per block. Arithmetic: a 1920x1080 BGR frame is
   6.22 MB, so 20 s at 60 fps is **7.46 GB** of RAM (and 13.2 GB on a 2560x1440
   canvas, which is what this machine actually runs — see §5). The brief's
   "389,981,156 bytes for 20 s at 1080p60" is 325 KB per frame, which is a
   *compressed* frame. The tool therefore keeps the split's **reason** — the
   capture loop never decodes — but not its **mechanism**: a reader thread feeds
   a bounded ring, and two decoder threads consume it. [§8](#8-capture-preview-and-decode).

5. **"The left half is A's own pattern, added directly as a Spout source" means
   two receivers on one Spout sender.** A's OBS Spout source *and* A's Game
   Capture both attach to the tool's sender. Spout2 supports multiple receivers,
   but this has not been verified here. Question 6.

6. **The base canvas cannot be assumed, and on this machine it is not what the
   collection is authored for.** Measured just now in
   `%APPDATA%\obs-studio\basic\profiles\Untitled\basic.ini`:
   `BaseCX=2560`, `BaseCY=1440`, `OutputCX=1920`, `OutputCY=1080`. The existing
   probe collection is authored on a 1920x1080 canvas with items at (0,0) and
   (960,0). Whether OBS applies a collection's `resolution` block on switch is
   **unverified**, and whether the virtual camera outputs the base canvas
   (2560x1440, blocks where the collection put them) or the scaled output
   (1920x1080, blocks rescaled by 0.75) is **unverified**. So the tool probes
   the geometry instead of trusting it. [§8.3](#83-the-geometry-probe).

7. **The offset's error bar is the dominant error in the whole measurement, and
   over a relay it can exceed the quantity being measured.** The two machines
   are two home connections; a direct TCP endpoint is usually unreachable, so the
   four-timestamp exchange falls back to the magic-wormhole relay, which sets
   `relay=True` and `OffsetResult.relay_uncertainty_s = max(jitter, rtt) / 2`
   (`latency_probe/clock.py:124-126`). A relay RTT of 100 ms gives ±50 ms on a
   43-90 ms figure. The design must therefore (a) try a direct path first,
   (b) show the offset and its uncertainty as first-class fields, and
   (c) refuse to headline a figure the uncertainty swamps. [§4](#4-pairing-the-clock-offset-and-where-it-is-shown).

8. **The guest is "deliberately dumb" in decisions, not in work.** It still
   publishes Spout, runs OBS with the collection and the virtual camera, runs
   Game Capture, captures, decodes two blocks per frame and uploads samples. What
   it is spared is *choices* and *numbers*: it is told nothing it has to decide,
   and it never prints a latency, because the side that only answered the
   handshake holds an `OffsetResult` with `role="partner"` and
   `require_measured()` refuses it (`clock.py:98-107`). That refusal is the
   design, not an accident.

9. **Pairing must happen before the OBS collection is prepared**, because the
   generated collection bakes the partner's absolute view URL into a browser
   source. That ordering is unusual enough to state in the UI, not just in this
   document. [§3](#3-the-whole-flow-including-what-the-tool-cannot-do).

10. **Two small factual corrections to the brief, both about the pattern.**
    The brief says the pattern carries "a 12-bit counter". It does not:
    `protocol.COUNTER_BITS = 16` (`protocol.py:126-127`), and it has to be — a
    12-bit counter would wrap every 4096 published frames, which is 17 seconds at
    240 fps, and the drop detector's whole method is summing modular steps across
    a run. Related, and worth a one-line fix by whoever owns that file: the
    layout table in `protocol.py`'s module docstring still says
    "UTC day number since the epoch, **12 bits**" (line 52) while `DAY_BITS = 16`
    and `render_cells` writes `DAY_BITS` cells (`protocol.py:526`). The code is
    right and the comment is stale; I have not changed it this round, because
    `tools/latency-probe/` is not mine to edit.

---

## 1. The measurement, stated precisely

Notation: two machines, **A** (the host — the one that invites) and **B** (the
guest — the one that only receives). Each machine runs this tool and the same
OBS scene layout.

Each tool publishes its own pattern over a Spout sender (`latency-tool`, 1920x1080
base frame, pattern opaque in the colour half, 240 fps target, 240 Hz ramp —
`latency_probe.sender.Publisher` with `protocol.publish_canvas`). Each OBS shows
its **own** pattern directly, from its own Spout source (left half, 1:1, cropped
to 960x540), and the **partner's** pattern arriving through the partner's Game
Capture → VDO.Ninja → this OBS's browser source → the SBS unpack shader → a crop
to 960x540 (right half, at (960,0)). Each OBS outputs a virtual camera. Each tool
captures its own virtual camera.

So **one captured frame on A carries two publish instants, on two clocks**:

| decoded from | value | clock |
|---|---|---|
| left half (A's own Spout source) | `t_A` | A's |
| right half (B's pattern, arrived) | `t_B` | B's |

`delta_A = t_A - t_B`, in ms, is exactly what `protocol.decode` +
`modes.run_mode_a_decode` already produce from one frame. The offset handshake
gives `offset = B_clock - A_clock` (`clock.TimeSample.offset`, the
minimum-delay sample of `n`; host-owned, never transmitted to the guest).

```
B -> A one-way (what A is looking at)   L_BA = delta_A + offset_ms
A -> B one-way (from B's samples)       L_AB = delta_B - offset_ms
```

Sign check, because this is the mistake the probe's own selftest was written to
catch (`clock.one_way_from`'s docstring, `clock.py:141-168`): `offset` is
`partner - host`. Bringing B's reading onto A's clock means *subtracting* it, so
B's picture's age at A is `t_A - (t_B - offset) = delta_A + offset`. Getting the
sign wrong reports a figure out by twice the offset — 200 ms against a true
10 ms with a clock 100 ms fast, which reads as a plausible latency. The design
has one function that does this arithmetic and one test for it (a synthetic pair
of samples with a deliberate offset, reusing the probe's selftest idea), because
that is the single most dangerous line in the tool.

**Reported per direction:** `min`, `p50`, `p90`, `max`, `n`, the within-run
spread, rejected frames with reasons, duplicate captures, the achieved capture
and decode rates, and the offset with its method, RTT, jitter, offset spread and
±uncertainty. **Never a mean** — the probe's own rule, kept.

**What is inside and outside `L_BA`.** Inside: B's Spout publish → B's Game
Capture encode → WebRTC → A's browser source decode and buffer → A's OBS
composite → A's virtual-camera hop → A's capture. Outside: A's own Game Capture
leg (that is `L_AB`), and the real avatar's transparency, which is out of scope
for this round and checked by hand.

**Uncertainty, in the order that matters:**

1. the offset's uncertainty (`OffsetResult.uncertainty_s`: half the offset
   spread, or half the RTT when relayed — whichever is larger);
2. the **reference's hold time** in OBS: the left half is A's local Spout source,
   which the probe documents as "0-1 frames old" and never separated from the
   rest (`README.md`, "How much of `delta` is the browser source's own
   buffering"). At 240 fps that is ≤ 4.2 ms; a Spout source deliberately
   configured with a higher "tickspeedlimit" would be worse;
3. the UTC field's 1 ms grid, which is the resolution of `delta` and is
   deliberately not improved by folding the ramp phase in (probe README, "Mode
   A", and the measurement that removed the fold).

The report prints (1) and (2) next to every number, and refuses to headline a
figure at all when `uncertainty >= p50 / 2`:

> **Not usable as a latency.** The clock offset is uncertain by ±48.0 ms and the
> figure is 51.2 ms. The two machines' clocks could not be related more tightly
> than the quantity being measured. Re-run with a direct offset handshake, or
> treat this as "tens of ms".

That is a feature, not a disclaimer: the whole reason the brief says the
"two machines' clocks differ" consequence must be designed around rather than
discovered late.

---

## 2. The two roles: exactly what each user sees and clicks

Setup is **identical** on both machines; control is **asymmetric**. The window is
one wizard rail plus a status panel, and the only thing that differs between the
roles is the rail's second half.

### 2.1 Both roles, the same six steps

| Step | The button | What it does | What the user sees |
|---|---|---|---|
| 1 | *Start* | App opens; checks itself: Python build, the OBS folder, the Spout2 plugin, the device list, the tool's own folder (Spout's registry write needs a normal folder, F165) | A checklist, each row green / amber / red with a one-line fix |
| 2 | **Publish test pattern** | Starts the Spout sender `latency-tool`, 1920x1080 base frame, 240 fps / 240 Hz | "Publishing as `latency-tool` · 239.4 fps · 3840x1080 on the wire" and a Stop button |
| 3 | **Prepare OBS scene** | Generates `latency-tool.json` (and `latency-tool-solo.json`) into `%APPDATA%\obs-studio\basic\scenes\`, with **this machine's** absolute shader path, the **partner's** view URL, and the sender name substituted | "Written. In OBS: **Scene Collection → `latency-tool`**. If it is not in the menu yet, restart OBS." Plus the warning the existing collection README carries: switching collections replaces your live scene set |
| 4 | **I'm sending** (Game Capture) | Displays the exact values to type, and a Copy button: Input = Spout2 Capture → `latency-tool`; Alpha workflow ON; Packing = side-by-side horizontal; Room / Stream ID / Password as generated; then *Start* in Game Capture | The same five values, and "Game Capture cannot be configured by this tool — these are the values to type" |
| 5 | **Start OBS virtual camera** | Nothing but instruction and a re-check | "Click Start Virtual Camera in OBS, then press Check" |
| 6 | **Choose the camera** | Dropdown of DirectShow devices (`capture.list_directshow_video_devices()`), with `OBS Virtual Camera` preselected by name, never by index | The dropdown, plus **Preview** and two badges: `LEFT: your pattern — decoding` / `RIGHT: partner's pattern — decoding` |

The badges are the point of step 6. "Confirm it is pointed at the right output"
is done by the decoder, not by the eye: at ≥ 1 Hz the preview hands one frame to
the same decoder the measurement uses and reports whether each half decodes and
how old each decoded instant is. An eye that says "yes, two patterns" and a
decoder that says "registration failed" is the situation this prevents.

### 2.2 Host rail

| | |
|---|---|
| **Create invite** | Allocates a magic-wormhole code (`coord.WormholeChannel.allocate()`) and shows it big, with a Copy button, plus **Copy invite text instead** — the manual JSON blob for when the rendezvous server is blocked (`coord.HandshakePayload.to_json()`, the probe's own fallback) |
| **Partner: connected** | Green when the guest's payload arrives; shows the guest's view URL and its pattern version |
| **Measure clocks** | Runs the offset handshake, showing progress; the result panel below |
| **Arm** | Enabled only when every prerequisite is green; computes the agreed start instant |
| **Start run (20 s)** | Sends the start payload, both sides wait for the instant via `HandshakePayload.wait_for_start`, both capture |
| **Waiting for partner's samples** | Progress with the bytes received; a timeout path and a **paste the samples blob instead** box |
| **Result** | Both directions, the offset, the uncertainty, the frame accounting, and Export |

### 2.3 Guest rail

| | |
|---|---|
| **Join with a code** | A paste box and a Join button; also **paste the invite text instead** |
| **Waiting for the host to arm** | A single status line: "Connected. Alice is finishing setup." |
| **Run: 20 s** | The capture countdown, then "Decoding…", then "Sending samples…" |
| **Sending 8.4 KB** | Progress, and the mandatory copy/paste fallback: **Copy samples text**, so a blocked relay can be routed around by hand |
| **Done** | "Samples sent. Alice has the result." **No numbers.** The guest also never sees the offset: the offset is the host's measurement (`coord.run_offset_client` returns `role="partner"`, zero samples, by design) |

The guest's screen showing nothing numeric is a deliberate product decision: a
one-way figure on the answering side would carry no correction and would read as
a plausible latency.

---

## 3. The whole flow, including what the tool cannot do

```
  both machines, before pairing
  ├─ install the tool into a normal folder (§10: the folder is load-bearing)
  ├─ OBS installed, launched once (so %APPDATA%\obs-studio exists), then closed
  ├─ the third-party Spout2 plugin for OBS installed  [tool checks, cannot install]
  └─ Game Capture present, with the friend's room/stream/password to hand

  1. HOST  Create invite ──────────────► code ─────────────► GUEST  Join with a code
     • payload: role, protocol_version, own view URL, VDO room/stream/password,
       own capture geometry, offset endpoint, ramp rate, tool version
     • version mismatch (either layer) refuses to pair, per coord.HandshakePayload
  2. BOTH  Publish test pattern (Spout button)
  3. BOTH  Prepare OBS scene   → user switches collection in OBS  [tool cannot]
  4. BOTH  start Game Capture with the displayed values           [tool cannot: §13 Q1]
  5. BOTH  Start OBS virtual camera                               [tool cannot]
  6. BOTH  choose the camera, Preview, both badges green
  7. BOTH  Measure clocks (direct TCP, else relay)  ── offset ──► shown in both UIs
  8. HOST  Arm → agreed start instant = host now + 10 s
  9. HOST  Start run ── start payload ──► GUEST
     • both wait on the instant, corrected by the offset (see below)
     • both capture 20 s: reader thread + bounded ring + 2 decoder threads
     • both decode their own frames: t_own, t_partner, delta, counters
 10. GUEST sends decoded samples (≤48 KB chunks, gzip+base64) over the channel
 11. HOST  reads its own samples + the guest's, computes L_BA and L_AB, reports
 12. HOST  Export  (JSON with both sides' raw samples; the number is re-derivable)
```

**The synchronized start uses the measured offset**, which is why step 7 must
precede step 9 and why "offset never measured" is a hard block rather than a
warning. `HandshakePayload.wait_for_start` sleeps on `perf_counter` until
`start_utc_ms` on **the local clock** — correct on the host, which owns the
instant, and skewed by exactly the offset on the guest. The guest therefore
waits for `start_utc_ms + offset_ms` in its own clock, so the two capture windows
really do overlap. Skew is still logged and displayed on both sides, and the
README's claim stands: the skew does not bias `delta` (both instants of a frame
are decoded from that frame), it only shrinks the overlap. That distinction —
skew is data for `delta`, skew is an error for **frame accounting** — is worth
keeping in the report.

**The tool cannot, and does not pretend to:**

| Cannot | Why | The tool instead |
|---|---|---|
| Switch the OBS scene collection | OBS has no such external API without obs-websocket, which is explicitly out | Writes the file and tells the user the two clicks |
| Add or configure the shader filter | same; and OBS stores the shader path **absolutely** | Bakes this machine's absolute path into the generated collection |
| Install the OBS Spout2 plugin | third-party plugin, an installer | Checks `%ProgramData%\obs-studio\plugins\win-spout`, and says what is missing if it is not there |
| Configure Game Capture | no control API; but it does have a headless CLI (§13 Q1) | Displays the exact five values, copyable |
| Start/stop the OBS virtual camera | same | Instructs, then verifies by capturing |
| Make the browser source client connect | VDO.Ninja's own negotiation | Badge goes green when the right half decodes |
| Fix the base canvas | profile setting, in OBS's UI | Reads `BaseCX`/`BaseCY`, compares with the capture, and names the exact setting |

---

## 4. Pairing, the clock offset, and where it is shown

### 4.1 Pairing

`latency_probe.coord.WormholeChannel` is used as-is. The tool's payload is **its
own** dataclass with the probe's payload nested inside it, because
`HandshakePayload.from_json` rejects unknown fields (`coord.py:67-71`) and this
tool needs fields the probe does not have:

```json
{
  "tool": "latency-tool/1",
  "session": { "role": "host", "room": "...", "stream": "...", "password": "...",
               "own_view_url": "https://vdo.ninja/?view=...&room=...&solo&password=...",
               "canvas": [1920, 1080], "ramp_hz": 240, "sender": "latency-tool" },
  "probe": { "protocol_version": "latency-probe/1", "role": "host",
             "start_utc_ms": 0, "epoch_ms": 0, "ramp_hz": 240.0,
             "stream_url": "<own view url>", "offsets": {"endpoint": "..."},
             "channel": "magic-wormhole" }
}
```

Nesting keeps **the probe's own version check** on the measurement-relevant part
(`coord.HandshakePayload.from_json` raises on a `PROTOCOL_VERSION` mismatch) and
adds the tool's own `tool` version check beside it. Nothing in
`tools/latency-probe/` changes for this.

Both transports the probe already has are kept: magic-wormhole, and the manual
JSON blob pasted by hand. The channel actually used travels in the payload and is
shown in the UI (`channel: "magic-wormhole" | "manual"`), because the rendezvous
server is a third party and a blocked server must not kill a session — the
probe's own reasoning, unchanged.

### 4.2 The offset handshake

Reused verbatim from `clock.py` / `coord.py`, in this order:

1. **Direct TCP.** The host runs `coord.serve_offset_handshake(bind="0.0.0.0",
   port=0)` and puts the endpoint in the payload; the guest runs
   `coord.run_offset_client(host, port, samples=9)`. `measure_offset` takes nine
   four-timestamp samples and keeps the **minimum-delay** one, never an average.
   Works on a LAN, with a manual port-forward, or over IPv6.
2. **Relay.** If the direct attempt fails within the timeout, both sides run
   `coord.handshake_over_channel(channel, is_host)`, which reports
   `relay=True`, with the relay's round trip and jitter as the offset's error
   bar.

The UI shows, always, in one row: `offset = +12.480 ms · method: direct TCP ·
rtt 2.1 ms · jitter 0.7 ms · offset spread 0.4 ms · ±0.4 ms`. Relayed, that row
turns amber with `±31.2 ms` and a one-line explanation. If the guest never
answers the endpoint, the row says so and offers *Retry direct* and *Use the
relay*, and **Arm stays disabled** until an offset exists.

Open design question, flagged rather than decided: whether to require a direct
handshake and refuse a relayed session (my recommendation is to allow the relay
and let the uncertainty rule of §1 refuse the *figure* instead — refusing the
*session* would leave the owner unable to measure anything at all over two home
connections).

---

## 5. What the existing probe does that this tool reuses, unchanged

| Reused | Where | Why unchanged |
|---|---|---|
| The pattern, encoder, decoder | `protocol.py` | The whole point; also `--selftest`'s 510-corruption sweep and the CRC-8 |
| `publish_canvas` / `Publisher` | `protocol.py`, `sender.py` | Side-by-side packing provenance: pattern in the colour half, opaque, inside the crop |
| `SpoutSink` | `sender.py` | Its `SenderError` already explains the F165 low-label denial |
| `VirtualCamera` by device **name** | `capture.py` | "Indices shift, so callers match on the name" |
| `list_directshow_video_devices()` | `capture.py` | The camera dropdown |
| `run_mode_a_capture` / `run_mode_a_decode`, `Sample`, `ModeAResult` | `modes.py` | The statistics, the duplicate-capture rule, the midnight rule |
| `run_mode_b` | `modes.py` | The solo rehearsal / echo arm |
| `clock.measure_offset`, `OffsetResult.one_way_from` | `clock.py` | The four timestamps, the minimum-delay rule, the sign, the refusal |
| `coord.WormholeChannel`, `serve_offset_handshake`, `run_offset_client`, `handshake_over_channel`, `parse_manual` | `coord.py` | Pairing and the manual fallback |
| `bundle.save` | `bundle.py` | Optional: write the host's own capture in the probe's bundle format so `python -m latency_probe analyse` can re-derive the host's `delta` independently of this tool |
| `selftest` | `selftest.py` | Stays green, untouched |

New code this design needs (and nothing else):

1. `session.py` — the nested payload, the chunked sample transfer, the wire
   version checks.
2. `capture_service.py` — one DirectShow device, a reader thread, a bounded ring,
   two decoder threads, subscribers (preview / recorder), the geometry probe.
3. `remote.py` — the one arithmetic function (`L = delta ± offset`, direction
   chosen by role), the cross-machine frame accounting, the report assembly, and
   the "refuse when the offset swamps the figure" rule. **This is the file that
   gets the test** (§1).
4. `obs_scene.py` — the collection generator: absolute shader path, partner view
   URL, sender name, canvas, 1:1 crops; plus `-solo.json`.
5. `ui/` — the wizard, the preview, the result panel.
6. `run.py` — the entry point the PyInstaller spec points at.

**Deliberately not new:** no new pattern, no new decoder, no new statistics, no
rewrite of `modes.py`. Where the tool needs a figure the probe computes
differently, it composes the probe's public surface (`ModeAResult.reference_span`
and friends) instead of copying it.

---

## 6. The OBS collection and the shader

### 6.1 The decision

**Generate the collection on the user's machine, at pairing time, with that
machine's absolute paths and the partner's URL substituted.** Not "ship a
collection", not "walk them through a manual import".

Justification, in the order the failures actually happen:

- **The shader path is absolute.** Measured in
  `receiver/obs/sbs-latency-probe-scene.json`:
  `"shader_file_name": "D:/Projects/quick-heisenberg/Pilot-Gamecapture/receiver/sbs-alpha-unpack.shader"`.
  A shipped collection carries the *owner's* paths; on the tester's machine the
  filter finds no file and OBS shows no on-screen error at all — a silent black
  right half, which is the worst possible failure for this audience.
- **The browser source URL is absolute and partner-specific.** It contains the
  partner's room, stream id and password, which do not exist until pairing.
- **The canvas differs per machine.** Measured here: 2560x1440 base.
- **A manual import is the fallback, not the path.** Everyone's OBS version and
  folder layout differ, and "right-click → Filters → User-defined shader → Load
  shader text from file → point at a file" is exactly the kind of instruction
  this tool exists to delete.

So the tool writes the file where OBS looks for collections:

```
%APPDATA%\obs-studio\basic\scenes\latency-tool.json
%APPDATA%\obs-studio\basic\scenes\latency-tool-solo.json
```

and the user clicks `Scene Collection → latency-tool`. The mechanism is the one
`receiver/obs/README.md` already documents: the filename is the collection's
name, and `user.ini`'s `SceneCollectionFile` records the active one (verified
just now: `[Basic] SceneCollectionFile=Untitled.json`). The tool *reads* that key
so it can tell the user "you are still on `Untitled`" instead of assuming the
switch happened.

### 6.2 Where the shader file lives

Next to the exe: `<tool folder>\shader\sbs-alpha-unpack.shader`, copied there
from `receiver/sbs-alpha-unpack.shader` at build time. Reasons: the exe's folder
is a normal folder the user already has, it survives the repo being moved on the
owner's machine (which the tester never has), and it makes the provenance —
"this is the shader from the product repo, at this revision" — a file you can
look at. The generated collection then points at that absolute path. If the
shader file is missing at generation time, the tool refuses to generate rather
than write a collection it knows is broken.

Two things the tool checks and reports *before* the user switches collections:

- the Spout2 plugin: `%ProgramData%\obs-studio\plugins\win-spout` (present on
  this machine, measured). Without it, the `spout_capture` source renders
  nothing and the left half is blank.
- the shader file's existence at the path it just wrote, read back from the JSON.

**The alternative that would delete the absolute-path problem** is pasted-text
mode (`"from_file": false` plus `shader_text`), which the existing collection
README mentions but which this repo has never verified, and `verify-scene-collection.ps1`'s
69 assertions are written against `from_file: true`. Not the default; §13 Q4.

### 6.3 What the generated collection contains

Two scenes' worth of structure, but one scene each, authored for a **1920x1080
canvas** exactly like `sbs-latency-probe-scene.json`:

| Source | id | Native | Crop | Placed | Visible |
|---|---|---|---|---|---|
| `latency-tool sender (Spout, reference)` | `spout_capture`, `spoutsenders: "latency-tool"` | 1920x1080 | right 960, bottom 540 → 960x540 | (0,0) | yes |
| `VDO.Ninja partner (SBS alpha unpacked)` | `browser_source`, url = **partner's** view URL | 3840x1080 | right 2880, bottom 540 → 960x540 | (960,0) | yes |
| `SBS Alpha Unpack` filter on the browser source | `shader_filter` | — | — | — | enabled |

Every value above is the probe collection's, with two substitutions: the URL and
the absolute shader path. `-solo.json` is the same file with the browser URL
replaced by the user's **own** view URL, which turns the right half into the
Mode B echo arm (§0.3). Both files carry the existing collection's warning that
switching collections replaces the live scene set; the tool shows that warning
in its own words before writing.

**Design risk to flag:** the generated collection does not touch, merge with, or
back up the user's existing collections — it sits beside them. That is the safe
option (a merge would risk clobbering someone's scenes) but it means the user's
own scene is not visible during the test. If the owner wants the two test items
*added into the current collection* instead, that is a different and much riskier
feature. Question 5.

---

## 7. What the guest sends back, and how big it is

**Samples, not frames.** Decided already, and the design agrees: a frame is
6.22 MB at 1920x1080 BGR and 11.06 MB at 2560x1440, and nothing downstream needs
the pixels — the decode happens on the guest, after the capture loop, exactly
because the decoder cannot run inside a 60-240 Hz loop.

Per sample, the decoded frame gives nine numbers:

```
i, counter_ref, counter_recv, delta_ms, utc_ref_ms, utc_recv_ms,
phase_ref, phase_recv, captured_utc_ms
```

`counter_ref` is the guest's own publisher counter, `counter_recv` is the
**host's** counter as the guest saw it. Those two are what make cross-machine
frame accounting possible at all (§0.2) — `delta` alone would not.

Size, by arithmetic from the sample count, **not measured**:

| | |
|---|---|
| achieved sample rate | bounded by the decoder: ≈ 2 blocks / (2 threads × 45 ms) ≈ 22 samples/s, matching the probe's measured 24 Hz decode rate |
| a 20 s run | ≈ 440 samples |
| as a JSON array of 9-element arrays | ≈ 70 bytes/sample → **≈ 31 KB** |
| gzip + base64 | **≈ 8-12 KB** |

Plus a header of a few hundred bytes: the guest's `published_rate_hz`, its
capture and decode rates, rejected counts **with reasons**, duplicate captures,
its capture window (start/end on its own clock), its device label, its geometry,
and its pattern version.

Transport: chunked `WormholeChannel.send`/`receive`, ≤48 KB per chunk, with an
acknowledged chunk count, so a partial transfer is detected rather than decoded.
And the mandatory fallback: **Copy samples text** on the guest → paste box on the
host, because magic-wormhole's channel is a third party and, in this repo, has
never actually been exercised (`README.md`, "What has not been tested", item 5).

The host already has its own samples in memory; it never sends them. The guest
can optionally send nothing else at all.

---

## 8. Capture, preview, and decode

### 8.1 One capture instance, shared

> **Preview and measurement share exactly one DirectShow capture instance.**

One process at a time can hold a DirectShow device, and this design does not rely
on that being true. Even if a second open were allowed, a second open is a second
independent frame stream, so a preview taken from it would not be the frames the
measurement sees — the confirmation would be a well-meant lie. So:

`CaptureService` owns the only `cv2.VideoCapture` in the process
(`capture.VirtualCamera`, by device name, `CAP_PROP_BUFFERSIZE = 1`), plus one
reader thread. Subscribers:

| Subscriber | Behaviour |
|---|---|
| **Preview** | Copies the latest frame, draws it at ≤ 10 fps in the window scaled to fit. Drop-oldest; never blocks the reader. |
| **Geometry probe** | On the first frames, tries the two decode hypotheses of §8.3 once each and reports which worked. |
| **Badges** | While idle, decodes both halves at ≈ 1 Hz through the decoder worker pool, showing `LEFT ok, 18 ms old` / `RIGHT ok, 74 ms old`. **Disabled during a measurement run** so it cannot steal decoder time from the samples. |
| **Recorder** | During a run: the bounded ring (§8.2). |

Changing the device tears the service down and reopens it; the UI's dropdown is
the only other thing that can own a camera. Nothing else in the process opens a
device — including nothing in the OBS or Game Capture direction.

The preview is also the answer to "how do I know it is pointed at the right
output": the badges are decoder verdicts on the *actual* frames the measurement
will use, not a separate preview stream.

### 8.2 The capture ring

The probe's two-pass split exists because decoding costs 20-45 ms per block. Two
blocks per frame is 40-90 ms, which does not fit any capture cadence this tool
wants (60-240 Hz). The tool keeps the *reason* and changes the *mechanism*:

```
reader thread  ──►  bounded ring (8 frames, drop-oldest)  ──►  2 decoder threads
   never decodes        counts what it dropped                   decode both halves,
   never blocks          (frames_dropped_by_decoder)              append Samples
```

- RAM: 8 × 6.22 MB ≈ 50 MB at 1920x1080, 8 × 11.06 MB ≈ 88 MB at 2560x1440.
- Achieved sample rate ≈ 22/s instead of the capture rate; the probe's own
  position is that a slower decode yields fewer samples and does not bias
  `delta`, and the tool reports both rates so the reader can judge.
- Frames dropped by the decoder are counted and reported, never hidden.
- Default run length **20 s**, matching the three live sessions the probe
  reports, giving ≈ 440 samples per side per direction.
- **Fallback for a slow machine:** `modes.run_mode_a_capture` + `bundle.save`
  store-then-decode, at the cost of the RAM in §0.4. Not the default; offered
  when the achieved sample count falls below a floor (say 20 samples) — which is
  also the "capture too short to decode" failure state (§9.5).

### 8.3 The geometry probe

Measured here: the base canvas is 2560x1440 while the collection is authored for
1920x1080. Two hypotheses cover the realistic cases, and the tool tries both on
the first captured frames:

| Hypothesis | Origins | Cell width | Meaning |
|---|---|---|---|
| `1:1` | (0,0), (960,0) | 30 px | the virtual camera outputs the base canvas; items land where the collection put them |
| `scaled` | (0,0), (960·W/1920, 0) after resizing the frame to 1920x1080 | 30 px after resize | the virtual camera outputs a scaled canvas |

The probe's decoder already rejects a wrong geometry loudly rather than decoding
nonsense (`cell width ... off the canonical`, `registration failed`), which is
what makes a two-hypothesis probe cheap and honest. The chosen hypothesis, the
captured frame size and the resolved origins are **displayed in the UI** and
written into the report, because a maintainer's first question about a weird
number will be "what geometry was that?".

If neither hypothesis decodes, the tool says which of the three it is, using the
decoder's own error and the two edges of the scene: left missing (Spout sender
not visible to OBS — wrong sender name, or the plugin missing), right missing
(partner's stream not arriving — browser URL, partner not pushing), or neither
(not the OBS virtual camera, or the virtual camera is not started).

---

## 9. Failure states a real tester will hit

Each one names what the user sees, what the tool checked, and the one action that
fixes it. All of them are in the prototype.

1. **Wrong camera selected.** The dropdown was left on the webcam, or a phone.
   The tool sees frames that decode in neither half, and the device name is not
   OBS's. It says: "Frames are arriving from `HD Webcam C920`. This is not the
   OBS virtual camera, so there is no pattern in it. Choose `OBS Virtual Camera`."
   Arm stays disabled. *Also covers:* the right device selected while OBS's
   virtual camera is off — the probe's `capture_frames` already detects the
   static placeholder that OBS serves before it is started (`capture.py:400-452`)
   and the tool surfaces that message verbatim.
2. **Partner not connected.** The invite code expired, the friend typed it wrong,
   or the rendezvous server is unreachable (`coord.CoordError`'s message names
   the server). The tool shows the code with a countdown, offers **New code**,
   and always offers **Copy invite text instead** — the manual blob path the
   probe already implements so a blocked server cannot kill a session.
3. **Pattern not visible in the preview.** Three variants, distinguished by which
   badge is red: left (own Spout sender down or misnamed in OBS), right (partner
   not sending, or the browser source has not negotiated), both (the camera or
   the canvas). Each carries its own one-line fix.
4. **Offset never measured.** The guest never answered the endpoint, or the relay
   is blocked. **Arm is disabled, with the reason**, because the agreed start
   instant is placed on the host's clock and corrected by the offset — without an
   offset the windows cannot be made to overlap, and no figure can be produced.
   Retry direct / use relay / paste the endpoint by hand.
5. **Capture too short to decode.** Under ~20 samples. The tool refuses to print a
   percentile and instead prints the counts and the reasons: frames read, frames
   null, samples obtained, `reject_reasons` (registration failed / checksum
   mismatch / cell width / row contrast / …), decode rate. "*Too few samples to
   report: 6 samples from 1204 frames read, 1198 rejected — `registration
   failed` 1198. The right half is not where the decoder is looking; see the
   geometry above.*"
6. **Spout refused (err=5, low-integrity folder).** The `exe` was unzipped into
   the project tree, or launched from a low-integrity shell. `SpoutSink` already
   raises the explanation (F165: workspace tree carries a Low mandatory label,
   `OpenFileMapping(ALL)` fails with err=5). The tool shows it verbatim and adds:
   "Move the folder to your Desktop or Documents and start it again."
7. **OBS has never run.** `%APPDATA%\obs-studio\` does not exist, so there is no
   scenes folder to write into. "Open OBS once, close it, then press this again."
8. **The OBS Spout2 plugin is missing.** Checked at
   `%ProgramData%\obs-studio\plugins\win-spout`. Without it the generated
   collection's left source is a missing-source placeholder. The tool says so
   *before* the user switches collections, and links to nothing (no network).
9. **The canvas is not 1920x1080.** Read from the profile and confirmed against
   the capture. The tool names the exact setting: `OBS → Settings → Video →
   Base (Canvas) Resolution → 1920x1080`, and notes that the generated collection
   is authored for that canvas. It never edits OBS's profile.
10. **Pattern version mismatch.** A stale exe on one side. Refused at pairing,
    with both versions printed (`latency-probe/1` vs what the partner sent).
11. **The guest's samples never arrive.** The host's own capture is complete and
    its own half of the measurement is intact. The host shows a timeout, keeps
    its own `delta` distribution, and offers the paste box. It does not print a
    one-way figure for the missing direction.

---

## 10. GUI toolkit recommendation

**Recommendation: CustomTkinter (MIT), with Pillow for the preview and
`opencv-python-headless` for capture.** Fallback if the owner wants zero
third-party UI dependencies: plain `tkinter`/`ttk`. Only if a native look is
worth roughly +150-250 MB: PySide6 (LGPLv3, dynamic linking is fine for a
closed distribution).

Reasons, in order:

1. **Size and startup are dominated by the payload, not the toolkit.** Measured
   on this machine in the probe's venv:
   `cv2` 112.4 MB (`cv2.pyd` 82.3 MB + `opencv_videoio_ffmpeg500_64.dll`
   29.4 MB), `numpy` 31.1 MB, `OpenGL` 14.6 MB (SpoutGL's dependency),
   `pywin32` 5.2 MB, `dxcam` 2.1 MB, `magic-wormhole` 1.8 MB. Against that,
   tkinter + tcl/tk costs **10.6 MB measured** (`_tkinter.pyd` 0.05,
   `tcl86t.dll` 1.78, `tk86t.dll` 1.47, `Lib\tkinter` 0.60, `tcl/` 6.70).
   CustomTkinter adds roughly 1 MB of Python on top — **estimated**, it is not
   installed here and installing it needs a network fetch this session forbids.
2. **The preview is a bitmap, so no video widget is needed.** The frames come
   from OpenCV as numpy arrays; the preview is a downscaled `PIL.ImageTk`
   `PhotoImage` in a `Label`. A toolkit with a native video sink buys nothing the
   design needs, because a native sink would be a *second* frame path — exactly
   what §8.1 forbids.
3. **No dependency conflict, verified rather than assumed.** `opencv-python`
   5.0.0.93 installs **no Qt libraries** here: the only DLL in the `cv2`
   directory is `opencv_videoio_ffmpeg500_64.dll` (measured by listing every
   `.dll` under `site-packages\cv2`). So the traditional cv2-vs-PySide6 DLL war
   does not apply to this version, and `headless` is chosen for size and for not
   shipping an unused FFmpeg DLL, not to avoid a conflict.
4. **Startup, measured where it can be.** The dominant one-dir startup term is
   imports: `import numpy` **230 ms**, `+cv2` **260 ms**, `+tkinter` **294 ms**
   (three runs each, `Measure-Command` around the interpreter, process start
   included). Qt adds several hundred ms on top of that — **estimated**.
5. **Licence.** CustomTkinter MIT, tkinter PSF, Pillow MIT-CMU, numpy BSD,
   opencv Apache-2.0 (the wheel's bundled FFmpeg is the one to confirm, §13 Q10).
   No GPL anywhere, matching the repo's ban.

**What PyInstaller actually costs** — and this must be honest, because the whole
number is an estimate here. PyInstaller is **not installed** in this environment
and installing it is a network fetch, which this session forbids, so nothing was
built:

| Build | Estimate | Basis |
|---|---|---|
| one-dir, no pruning | **≈ 150-190 MB** on disk | sum of measured component sizes (python312.dll 6.65 MB, cv2 112.4, numpy 31.1, OpenGL 14.6, tkinter+tcl 10.6, pywin32 5.2, dxcam 2.1, wormhole 1.8) minus stdlib PyInstaller's analysis drops |
| one-dir, pruned | **≈ 95-125 MB** | dropping `dxcam` + the window-capture fallback (−2.1 MB), `pywin32` if it is not needed (−5.2 MB), the bundled FFmpeg DLL if live DirectShow capture does not need it (−29.4 MB) |
| one-file | **≈ 60-90 MB** to download | the above, compressed; plus 1-3 s per launch to extract to `%TEMP%\_MEIxxxxxx` |
| PyInstaller's own bootloader | **< 1 MB** | not measured here |

**How to measure it instead of estimating it** (for the build round; needs
network access, which this session does not have):

```powershell
python -m venv .venv-build
& .\.venv-build\Scripts\python.exe -m pip install pyinstaller numpy opencv-python-headless Pillow customtkinter SpoutGL PyOpenGL magic-wormhole pygrabber pywin32
& .\.venv-build\Scripts\python.exe -m PyInstaller --noconfirm --windowed --name latency-tool `
    --collect-all SpoutGL --add-data "shader;sbs-alpha-unpack.shader" run.py
Get-ChildItem dist\latency-tool -Recurse | Measure-Object Length -Sum      # one-dir size
Measure-Command { .\dist\latency-tool\latency-tool.exe }                    # cold start
```

The design assumes `--windowed` (no console window, ever — a console flashing up
is the exact thing this audience is suspicious of) and that the tool never opens
a terminal for any step, including failures: errors are panels, not tracebacks.

---

## 11. Packaging and distribution

- **One-file or one-dir?** Recommendation: **one-dir, delivered as a single .zip
  with one top-level folder**, because (a) startup is ~0.3 s of imports with no
  per-launch extraction, (b) the Spout sender's process context and working
  directory are obviously "a normal folder", which is load-bearing (F165), and
  (c) a mis-detected dependency can be fixed by the owner by hand.
  The one-file build is a legitimate alternative and the better *download*
  experience; it costs 1-3 s per launch and extracts ~150 MB into `%TEMP%` each
  time. If the owner prefers it, nothing in the design changes — but it is a
  trade to state, not to hide. §13 Q3.
- **The folder is load-bearing.** The exe must live somewhere normal
  (`%USERPROFILE%\Desktop\LatencyTool\`). Started from inside the project tree,
  Spout's registry write is denied (err=5) and no OBS source can see the sender.
  The tool checks its own directory at start-up and warns (failure state 6).
- **Estimated sizes:** §10's table, all estimates from measured component sizes.
- **The unsigned-executable warning.** There is no code-signing certificate, so:
  - SmartScreen: *"Windows protected your PC"* → **More info** → **Run anyway**;
  - Chromium downloads: *"latency-tool.zip isn't commonly downloaded"* → keep;
  - some chat clients and mail providers refuse or rewrite a bare `.exe`, so ship
    a `.zip`;
  - antivirus may quarantine it; a self-extracting full build of OpenCV is a
    common false-positive shape.
  The UI must therefore say, in plain words on its first screen: who made it, what
  it talks to (the magic-wormhole relay, and VDO.Ninja only through the user's own
  OBS and Game Capture), that it installs nothing, writes only
  `%APPDATA%\obs-studio\basic\scenes\latency-tool*.json` and its own run reports,
  and it shows **the exe's own SHA-256 and size with a Copy button** so the owner
  can tell the friend what they should be running. This is a trust feature for a
  specific audience, not a security control, and it costs a few lines.

---

## 12. What is unknown or unverified

Read this as the honest status line: **nothing in this design has been run.**

- **Not run at all:** every flow in this document. No production code exists. The
  deliverable this round is a design and an HTML mock.
- **A second machine has never existed in this environment.** Mode A′
  (`delta + offset` across two machines) has never run anywhere, and neither has
  the four-timestamp handshake over a real network — the probe's own README says
  the same (`README.md`, "No second machine"): only loopback and a simulated pair
  of clocks.
- **The prototype was not clicked through in a browser.** No browser tool is
  available in this session. What was done instead is a Node harness over the
  extracted reducer, driving every scenario's action sequence and asserting each
  step is legal and reaches its end state: `node tools/latency-tool/check-model.mjs`
  → **24/24 checks passed, exit 0**. That is a **gate, not testing**; no browser
  rendered the page and nothing was measured.
- **The DirectShow single-open constraint is the brief's statement, not verified
  here.** The design shares one capture instance regardless (§8.1).
- **Whether OBS honours a scene collection's `resolution` block on switch** is
  unverified. The block exists in the JSON (`"resolution": {"x":1920,"y":1080}`),
  and the base canvas on this machine is 2560x1440. The geometry probe exists
  because of this.
- **Whether the OBS virtual camera outputs the base canvas or the scaled output
  resolution** is unverified. Both hypotheses are probed.
- **Two receivers on one Spout sender** (A's OBS Spout source and A's Game
  Capture, both on the tool's sender) is unverified.
- **Whether the OBS Spout2 plugin is installed on the tester's machine** cannot be
  checked from here. It is installed here (`%ProgramData%\obs-studio\plugins\win-spout`).
- **magic-wormhole has never been exercised in this repo**, including a chunked
  transfer of anything (probe README, "What has not been tested", item 5). The
  manual paste fallbacks exist because of this, on both directions of the session.
- **The `scaled` geometry hypothesis has never been tested against a real OBS**,
  and resizing a captured frame before decoding is new code with no evidence
  behind it.
- **No PyInstaller build has been made.** PyInstaller is not installed here and
  installing it needs a network fetch this session forbids. Every size and startup
  number in §10 and §11 is an **estimate built from measured component sizes**;
  §10 carries the exact recipe to measure them for real.
- **Excluding `opencv_videoio_ffmpeg500_64.dll` (29.4 MB) is untested.** Live
  DirectShow capture should not need it; nothing here proves it.
- **The one-file build's `%TEMP%` extraction interacting with Spout's registry
  write or OpenGL context creation is unverified.**
- **The plugin's exact name on a tester's machine** (`win-spout` directory) is
  measured here only.
- **Nothing about the real avatar or transparency** is in scope or influenced by
  this design; the pattern is opaque. The probe's own README carries the same
  limitation.

---

## 13. Questions for the owner

The owner answers these before the real build starts.

### Answers (owner, 2026-10-11)

**Q1, 3, 4, 5, 8, 11, 12, 13, 14, 15, 16, 17, 18 — accepted as recommended.** They were put to
the owner as a batch with a recommendation against each; no objection was raised, so the build
starts from: hand-configured Game Capture first with auto-launch later; one-dir PyInstaller
shipped as a zip; the shader loaded from file rather than pasted; a separate scene collection
rather than merging into the user's; 20 s at 240 fps / 240 Hz; the window-capture fallback
dropped; the guest seeing diagnostics but no latency figure; JSON plus a copy-paste text
summary into `Documents\LatencyTool\runs\`; a warning rather than a refusal below the tested
OBS version; the solo rehearsal shipped; the host's own capture also written in the probe's
bundle format; the owner as host; and a three-minute pairing timeout.

**Q6 — answered by existing use, not a preference.** The owner's own product setup already runs
two Spout receivers against one sender: OBS's `Spout2 Capture` and Game Capture both receive
Warudo, every session. No fallback is needed.

**Q7 — answered by evidence.** The generated collection pins the canvas at 1920x1080, and that
is what makes the probe's fixed `--reference 0,0 --received 960,0` coordinates valid on a
profile whose canvas is 2560x1440. The tool must never edit the profile; the collection carries
the canvas.

**Q9 — answered.** The 389,981,156-byte figure is the probe's *compressed* npz of 1201 frames at
1920x1080: `frames` is uint8 1201x1080x1920x3, i.e. 7.46 GB raw. The agent's arithmetic was
right and the figure is compressed. Moot since the owner chose decoded samples over a bundle.

**Q10 — unresolved, and treated as unresolved.** `opencv_videoio_ffmpeg500_64.dll` contains
FFmpeg's x264 message, so it should not be called LGPL on this evidence. Not a blocker for
friend-only testing; a release gate. The licence-clean route already exists in this repository:
pull the virtual camera with the project's own LGPL `ffmpeg.exe` (`native-qt/third_party/
ffmpeg-win64`) instead of OpenCV.

**Transport: magic-wormhole's relay is accepted** ("yeah the relay is no problem"). NAT
traversal is out of scope for the first build. The consequence is recorded rather than hidden:
the relay puts a public server inside the measurement, so the offset error bar is roughly
±10-30 ms rather than ±2 ms, and the tool must say so wherever it prints a figure.

**Q19, raised by the owner's own context and answered here: a 720p sender cannot be measured,
and it is not a preference.** Game Capture's 720 options exist for low-bandwidth users, so the
question of measuring one is a real one. It cannot work with this pattern: the pattern block is
**960 px wide** (`protocol.py`, `BLOCK_W = 960`) and `publish_canvas()` **raises** if the block
would straddle the half boundary of the base frame. A 1280x720 base has a half width of 640, so
the block straddles and the publisher refuses. The publisher must therefore run at **1920x1080
or wider**; this is enforced in code, not merely discouraged, and it is why the design states
that resolution as a requirement.

### Owner review of the prototype, 2026-10-11

Verdict: *"that looks mostly fine for the test tool"*, with two additions.

1. **A "Start Spout sender" button, above the preview window.** The tool publishes the pattern
   itself; the user must not be asked to run anything from a terminal.
2. **A "Start Game Capture" button**, launching the application *with whatever environment
   arguments logging needs*. The button is expected to bring the app up configured and
   instrumented, not to leave the user to set it up by hand.

**The environment knowledge those buttons have to encode**, all of it learned by running the
application on this machine rather than read from its documentation:

- `GAME_CAPTURE_PIPELINE_DIAG=1` — enables the `[PipelineDiag]` window every 5 s.
- **`GAME_CAPTURE_RTC_LOG` must be left unset or empty.** Any value at all *enables* verbose
  libdatachannel logging, and one session written that way produced a **74 MB** log. Setting it
  to `0` does not disable it.
- `VERSUS_FRAME_TRACE=<path>` writes a per-frame trace and **truncates the file on open**, so
  every run needs its own path or the previous run's evidence is destroyed.
- The app must be launched **from a folder outside the workspace tree**. This repository carries
  a Low mandatory label and Spout's sender registry write is denied from a process started
  inside it (`OpenFileMapping(ALL)` fails with err=5). The same applies to the pattern sender
  the tool publishes: running the tool from inside the tree is a development-only arrangement,
  and it will show the err=5 message rather than a picture.
- The application already accepts a fully specified headless command; read its real flags from
  `native-qt/src/main.cpp` around lines 230-410 rather than assuming them, and pass the room,
  stream id and password there.

1. **May the tool launch Game Capture itself?** `native-qt/src/main.cpp` already
   accepts a fully specified headless command:
   `game-capture.exe --headless --source=spout --spout-sender=latency-tool
   --alpha-packing=side-by-side-horizontal --room=… --stream=… --password=…
   --fps=… --bitrate-kbps=… --duration-ms=…` (args at `main.cpp:230-410`, and the
   `GAME_CAPTURE_SPOUT_SENDER` env var at `main.cpp:522-528`). Launching it would
   delete the biggest manual step. Or must the user configure it by hand every
   session, first time and every time?
2. **Who chooses the VDO.Ninja room / stream id / password** — the tool (random,
   displayed, copied into Game Capture) or the user (typed, from Game Capture)?
3. **One-file or one-dir PyInstaller**, given §11's trade (1-3 s per launch and
   ~150 MB of `%TEMP%` extraction vs a single file to send)?
4. **Pasted-text shader** (`from_file: false` + `shader_text`, which would delete
   the absolute-path problem entirely) — do you want it attempted and verified,
   or is the absolute-path collection the accepted route? It is unverified in
   this repo and the existing verifier asserts `from_file: true`.
5. **Collection strategy:** a *new* scene collection alongside the user's own
   (safe; their scene is not visible during the test), or the tool *merging* its
   two items into the collection they already have (nicer; risks clobbering
   someone's scenes)? My recommendation is the separate collection.
6. **Two Spout receivers on one sender** (OBS's Spout source and Game Capture,
   both on `latency-tool`) — do you already know this works, or should the
   design add a fallback (e.g. the tool publishes two senders with different
   names)?
7. **Should the tool change the base canvas?** My design never edits OBS's
   profile; it reads `BaseCX`/`BaseCY` and instructs. Do you want it to offer to
   change the canvas to 1920x1080 for the test (and back afterwards)?
8. **Run length and rates.** 20 s default, 240 fps / 240 Hz ramp on both ends —
   as the probe's README recommends for a real session? Or longer, for more
   samples against a slow decoder?
9. **The 389,981,156-byte figure.** My arithmetic says 20 s at 1080p60 is 7.46 GB
   uncompressed (6.22 MB/frame) and 13.2 GB at 2560x1440. Is your figure a
   compressed bundle? The answer decides whether the store-then-decode fallback
   is realistic at all.
10. **Licence.** `opencv-python` 5.0.0.93 ships
    `opencv_videoio_ffmpeg500_64.dll` (29.4 MB). Is that wheel's FFmpeg the LGPL
    build, given the repo's ban on GPL? If it cannot be confirmed, do you accept
    the untested exclusion of that DLL (live DirectShow capture should not need
    it)?
11. **Is the window-capture fallback (`dxcam`, `WindowSource`, untested per the
    probe's README) wanted at all?** Dropping it removes ~7 MB and a whole
    untested code path from a tool whose audience will not debug it.
12. **Should the guest see *no* numbers** (my recommendation, and what
    `clock.OffsetResult.require_measured` already enforces), or a diagnostics
    panel — its own decode rate, its own left/right badge states, "samples sent"?
13. **Report output:** JSON only, or JSON plus a copy-paste text summary plus a
    PNG screenshot of the preview? And where: `%USERPROFILE%\Documents\LatencyTool\runs\`?
14. **OBS version floor.** The generated collection's schema is OBS 32.2.2's. A
    much older OBS may not import it. Warn, or refuse below a version?
15. **Should the solo rehearsal (own stream in the right half = Mode B, offset-free
    echo) ship in the first build?** It doubles as a rehearsal for the owner and
    as the offset-free cross-check for the result, at the cost of one extra
    generated collection and one extra browser source.
16. **Do you want the host's own capture also written in the probe's bundle
    format**, so `python -m latency_probe analyse --bundle …` can re-derive the
    host's `delta` independently of this tool? It is nearly free (`bundle.save`
    exists), and it makes the tool's number checkable by the tool the owner
    already trusts.
17. **Which side is the host?** Always the owner, or whichever side can serve a
    direct TCP endpoint for the offset handshake?
18. **Pairing timeout.** How long should the tool wait for the friend before it
    says "make a new code" — 3 minutes, 10 minutes?

---

## 14. Files in this directory

| File | What it is |
|---|---|
| `DESIGN.md` | This document |
| `prototype.html` | The clickable mock: both roles, every flow, every failure state, stub data labelled as stub data |
| `check-model.mjs` | A gate over the mock's state model, **not testing**: it extracts the pure `Model` module, checks it touches no DOM global, syntax-checks the page shell, and drives all eight scenarios in both roles. `node tools/latency-tool/check-model.mjs` → **24/24, exit 0** (2026-10-11). It found nine real ordering defects in the mock's own state machine, which is what it is for |
| `README.md` | Orientation, how to open the mock, and the status of every claim here |
