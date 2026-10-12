# latency-tool — the remote latency test tool

A Windows GUI tool that measures how long the partner's picture takes to reach your
own OBS, across two machines. It is the build of [`DESIGN.md`](DESIGN.md); the design
is the specification and this README is the operating manual plus the honest status
line.

**Built and run on 2026-10-11, one machine.** Everything below marked *unrun* has not
been run. See [What has been run](#what-has-been-run) and
[What has NOT been run](#what-has-not-been-run) before quoting any number.

| File | What it is |
|---|---|
| `run.py` | The entry point. Also `--self-check`, `--capture-check`, `--smoke-ui` |
| `ui.py` | The window: wizard rail, the three controls above the preview, the result panel |
| `capture_service.py` | One capture device per process, a reader thread, a bounded ring, two decoder threads, the geometry probe |
| `remote.py` | **The arithmetic**: `L(partner→host) = delta_host + offset`, `L(host→partner) = delta_partner − offset`, the per-side frame accounting, and the two refusal rules. This is the file with the test |
| `session.py` | The nested pairing payload, the chunked sample transfer, the manual paste fallback, the free-text location |
| `obs_scene.py` | The OBS scene collection generator: absolute shader path, partner URL, sender name, 1920x1080 canvas |
| `offline.py` | The whole path with no GUI: the gate that exercises capture, decode, merge, report and export |
| `make_fixture.py` | Builds the synthetic clip `offline.py` runs against |
| `build.py` | The PyInstaller one-dir build and the zip |
| `tests/` | `test_remote.py` (the offset's sign), `test_session.py`, `test_obs_scene.py` |

## The three minutes that matter

1. **Start Spout sender** — the tool publishes the pattern itself. You are never asked
   to run anything from a terminal.
2. **Start Game Capture** — launches the application headless with
   `--source=spout --spout-sender=latency-tool --alpha-packing=side-by-side-horizontal`
   plus the room, stream id and password from the panel, and with the environment its
   logging needs (below).
3. **The virtual-camera preview** with the two decoder badges. `LEFT: your pattern`
   and `RIGHT: partner's` are **decoder verdicts on the frames the measurement will
   use**, not a second preview stream.

## Run it

### The folder is load-bearing: run it from outside this repository

The product tree carries a **Low mandatory label**, and Spout's sender registry write is
denied from a process started inside it — `OpenFileMapping(ALL)` fails with **err=5**,
and no OBS source can see the sender. This is recorded as F165 and it is not a bug in
this tool.

So: **unzip and launch from a normal folder**, e.g.

```powershell
Expand-Archive tools\latency-tool\dist\latency-tool.zip -DestinationPath $env:USERPROFILE\Desktop
& "$env:USERPROFILE\Desktop\latency-tool\latency-tool.exe"
```

The window's own checklist checks this and says so in red when it is wrong, and the
`SpoutSink` error is shown verbatim when a publish is refused.

**An agent or harness shell cannot test the sender**, even from outside the tree: the
stamp on the folder grants a mandatory label (SID `S-1-15-3-...`, `Mandatory Label\Low
Mandatory Level`) whose `NO_WRITE_UP` still applies because the process token's
*effective* integrity is what a low-integrity shell lowers. The publish path therefore
has to be confirmed by a person double-clicking the exe, and this session's own publish
test is labelled accordingly below.

### From source

The measurement core is not installed anywhere, so it is added to `sys.path` by
`bootstrap.py`; nothing else is needed beyond the venv that already exists:

```powershell
cd tools\latency-tool
& ..\latency-probe\.venv\Scripts\python.exe run.py
```

## Environment and flags the Game Capture button encodes

All of this was learned by running the application on this machine, none of it is in its
documentation, and all of it is in `ui.GameCaptureProcess.start`:

- **`GAME_CAPTURE_PIPELINE_DIAG=1`** — enables the `[PipelineDiag]` window every 5 s.
- **`GAME_CAPTURE_RTC_LOG` is removed from the child environment.** Any value at all
  enables verbose libdatachannel logging (`native-qt/src/main.cpp:490-508`) and one
  session written that way produced a **74 MB** log; `0` does not disable it. The
  variable is deleted, not set to empty.
- **`VERSUS_FRAME_TRACE=<path>` is a fresh path per run** —
  `<runs>\frame-trace-<timestamp>.csv` — because the trace file is **truncated on open**
  and a reused path destroys the previous run's evidence.
- Flags come from `native-qt/src/main.cpp:230-410`: `--headless`, `--source=`,
  `--spout-sender=`, `--alpha-packing=`, `--room=`, `--stream=`, `--password=`,
  `--resolution=`, `--fps=`, `--bitrate-kbps=`, `--duration-ms=`. Nothing under
  `native-qt/` is modified.
- The application adds a **stdout sink in headless mode**, so its stdout is drained on a
  thread into `<runs>\game-capture-stdout-<timestamp>.log`; a full pipe would block the
  child.
- `--windowed` is used, so **no console window ever appears**, for this program or for
  any child it starts (`CREATE_NO_WINDOW`).

## The measurement, in one paragraph

Each tool publishes its own pattern over a Spout sender named `latency-tool` and
captures its **own** OBS virtual camera. Left half of the captured frame is this
machine's own pattern from its own Spout source; right half is the partner's pattern
after the whole chain. So one captured frame carries two publish instants on two clocks,
and `delta = own − partner` alone is meaningless. With `offset = partner_clock −
host_clock` from the four-timestamp handshake:

```
L(partner -> host) = delta_host  + offset      what you are looking at
L(host -> partner) = delta_partner - offset    what they are looking at
```

`remote.py` has one function per direction and `tests/test_remote.py` proves the sign on
samples built from a known offset (123.4 ms) and a known latency (31 ms) — including
that a reversed sign lands on `31 − 2×123.4 ms`, which reads as a plausible latency.
`remote.py` never computes the probe's routing-delay cross-check
(`gap_frames`): it is the difference of two **independent** publishers' counters and is
noise across machines. The per-side replacement is in `frame_accounting`.

Two refusal rules, both in `remote.py`:

- `uncertainty >= p50 / 2` → **"NOT USABLE AS A LATENCY"**, and nothing is headlined;
- a negative `p50` → refused as well, because the commonest cause is a reversed offset
  sign.

Never a mean. `min`, `p50`, `p90`, `max`, the within-run spread, `n`, the rejection
reasons, the duplicate captures, the achieved capture and decode rates, and the offset
with its method, RTT, jitter, spread and ±uncertainty.

## Pairing, and the state of magic-wormhole — read this before the first session

The design's pairing path is magic-wormhole. **It does not work in this environment**,
and not because of the network. Against the `magic-wormhole` 0.24.0 that is installed,
`latency_probe.coord.WormholeChannel` fails before any socket is opened:

```
TypeError: create() got an unexpected keyword argument 'transit_helper'
```

and even with the argument removed, `wormhole.create()` requires a reactor and adapts it
through `twisted.internet.interfaces.IReactorTime`:

```
TypeError: ('Could not adapt', <ProactorEventLoop running=False closed=False debug=False>,
            <InterfaceClass twisted.internet.interfaces.IReactorTime>)
```

and the `Wormhole` object has no `allocate()` — the blocking helper API
(`wormhole.blocking`) that provided it is gone from the package. Twisted is not
installed and is not a declared dependency.

`tools/latency-probe` is **not** modified: the fix is a dependency change, and per the
build brief that is a question rather than an edit. See
[Questions](#questions-this-round-could-not-answer).

**What works today is the design's own fallback, in both directions, and the UI has a
button for each:**

| Step | Host | Guest |
|---|---|---|
| 1 | *Create invite* fails with the message above | |
| 1′ | *Copy invite text* → send it however you like | *Paste invite text* → your reply is put on the clipboard, send it back |
| 2 | | *Copy samples text* → send it back |
| 2′ | *Paste partner's samples* → the report is produced | |

Pairing by paste has no live channel, so the **relayed** offset handshake is
unavailable; the direct TCP endpoint that *Measure the clocks* advertises is the path,
which needs a reachable address (LAN, IPv6, or a manual port-forward).

## What each step needs from a human

The tool cannot and does not pretend to do these, per DESIGN.md §3:

- **Switch the OBS scene collection.** It writes
  `%APPDATA%\obs-studio\basic\scenes\latency-tool.json` (and `-solo.json`) and tells you
  the two clicks. If the entry is not in OBS's menu yet, restart OBS.
- **Add or configure the shader filter.** It bakes this machine's absolute path into the
  generated collection, copies the shader from `receiver/sbs-alpha-unpack.shader` into
  `<tool folder>\shader\`, and refuses to generate a collection whose shader path it
  cannot read back.
- **Install the OBS Spout2 plugin.** It checks `%ProgramData%\obs-studio\plugins\win-spout`
  and warns before you switch collections.
- **Start the OBS virtual camera.** It instructs, then verifies by capturing, and OBS's
  own static placeholder is detected and named.
- **Fix the base canvas.** It reads `BaseCX`/`BaseCY` (measured here: **2560x1440**, output
  1920x1080), names `OBS → Settings → Video → Base (Canvas) Resolution`, and never edits
  your profile. The generated collection pins 1920x1080 in its own `resolution` block,
  which is what makes the probe's fixed `(0,0)` / `(960,0)` coordinates valid.
- **Configure Game Capture.** The headless flags are passed *for* you by the button.

## Your rough location (added at the operator's request)

Both sides have a **free text box** for where they are — "Berlin, DE", "rural Ontario",
anything. It is recorded in the pairing payload, in the samples blob, and in the report
under `locations`, and the report's headline reads
`rural Ontario  ->  Berlin, DE  |  ...`.

It is **only what you type**. No IP lookup, no timezone, no hostname, no geolocation of
any kind; the tool performs no lookup and has no code that could. The JSON says so in
its own note so a reader of the file cannot mistake it for a derived value. Leave it
blank and the report says `(location not given)` rather than guessing.

## Gates — exact commands

```powershell
# 1. the measurement core is untouched and still green (must stay 18/18, exit 0)
cd tools\latency-probe
& .\.venv\Scripts\python.exe -m latency_probe --selftest

# 2. this tool's unit tests
cd ..\latency-tool
& ..\latency-probe\.venv\Scripts\python.exe -m unittest discover -s tests

# 3. the synthetic clip the offline gate runs against
& ..\latency-probe\.venv\Scripts\python.exe make_fixture.py --out artifacts\fixture.mp4 `
    --frames 600 --delay-ms 47

# 4. the whole path with no GUI: capture -> decode -> merge -> report -> export,
#    with the other machine's samples synthesized from a known offset and latency
& ..\latency-probe\.venv\Scripts\python.exe offline.py --source file `
    --file artifacts\fixture.mp4 --seconds 8 --fake-partner `
    --fake-offset-ms 123.4 --fake-true-ms 31 --location "Berlin, DE" `
    --partner-location "rural Ontario" --tag gate

# 5. the real capture device, from source (needs the OBS virtual camera running)
& ..\latency-probe\.venv\Scripts\python.exe run.py --capture-check 10 `
    --device "OBS Virtual Camera"

# 6. the build, and the packaged gates
& ..\latency-probe\.venv\Scripts\python.exe build.py --clean
.\dist\latency-tool\latency-tool.exe --self-check
.\dist\latency-tool\latency-tool.exe --smoke-ui 1500
.\dist\latency-tool\latency-tool.exe --capture-check 6 --file artifacts\fixture.mp4
```

Steps 1-6 are **gates**, not testing, by `AGENTS.md`'s rule and the build brief's. Step 4
decodes a synthetic clip; step 5 reads real frames from a real camera but that camera is
not showing this tool's scene, so the halves do not decode (reported, not hidden); step 6
shows a packaged bundle can open a camera, read frames and construct its window. **No
measurement of anything has been produced by any of them.**

## What has been run

On this machine, 2026-10-11:

| Run | Result |
|---|---|
| `python -m latency_probe --selftest` | **18/18 checks passed, exit 0** — the measurement core is untouched |
| `python -m unittest discover -s tests` | **49 tests, OK, exit 0** (three consecutive runs, no flakes after the timing tests were rewritten) |
| `offline.py --source file … --fake-partner` | **the whole path ran**: geometry probed `1:1` on a real 1920x1080 compressed frame, 46-62 samples, **0 rejected, 0 duplicates**, both directions recovered from a known 123.4 ms offset and a 31 ms latency, report and JSON written with the two typed locations |
| `offline.py --source device --device "OBS Virtual Camera" --seconds 6` | **43 real frames read** from the OBS virtual camera through the bundled ffmpeg, all rejected with `registration failed` because the scene being output is not this tool's (the operator's own test scene), and the tool named the missing edge instead of inventing a number |
| Spout publish, from a folder outside the tree | **180 frames published at 59.99 fps** in 3 s to sender `latency-tool`, 3840x1080 wire frame, via `latency_probe.sender.SpoutSink` |
| `run.py --self-check` (source and **packaged**) | measurement core, pattern version, shader, LGPL ffmpeg, OBS profile (2560x1440), Spout2 plugin, tool-folder check — all resolved, from both |
| `latency-tool.exe --smoke-ui 1500` (**packaged**) | the window was constructed, the event loop pumped, the camera list read, the checklist and trust line built, and it closed — exit 0 |
| `latency-tool.exe --capture-check 6 --file …` (**packaged**) | **41 frames read and 41 samples decoded, 0 rejected**, geometry `1:1`, 0 dropped by the decoder — the packaged bundle's capture, decode and geometry path works |
| `latency-tool.exe --capture-check 5 --device "OBS Virtual Camera"` (**packaged**) | **34 real frames read** from the camera at 1920x1080@60, 34 rejected `registration failed` for the reason above |
| `obs_scene.generate` | both collections written and read back in a temp folder: 1920x1080 pinned, sender name/URL/absolute shader path substituted, item positions and crops identical to `receiver/obs/sbs-latency-probe-scene.json`, shader settings equal to the verified reference's |
| The four-timestamp handshake over a real loopback socket | completed, `n=5`, offset 0 ms, the answering side's result refuses to produce a figure — the transport, the port allocation and `require_measured` all exercised |
| The chunked sample transfer | a **4,000-sample blob larger than one 48 KB chunk** round-tripped intact; a short transfer and an out-of-order chunk are both **refused rather than decoded** |
| The manual paste fallback | invite blob and samples blob round-trip through text; a truncated paste and a wrong tool version are refused with usable messages |
| The offset's sign, by unit test | both directions recover the known 31.0 ms; a reversed sign gives `31 − 2×123.4 = −215.8 ms` and the run is refused |
| The build | one-dir bundle **308.5 MB**, zip **125.1 MB**; the GPL-suspected `opencv_videoio_ffmpeg500_64.dll` (29.4 MB) was **excluded**, and `cv2.VideoCapture(7, cv2.CAP_DSHOW)` was measured to open a device and read frames with that DLL renamed away |

## What has NOT been run

**In the words the build brief asks for: unrun.**

- **The live end-to-end measurement on this one machine.** The binding step is OBS: the
  scene collection has to be switched to `latency-tool` and the virtual camera has to be
  started **by a person**, because OBS exposes no such API without obs-websocket, which
  the design excludes. Until that happens the captured frames are the operator's own test
  scene and neither half decodes. So this is **unrun**, and the two runs above that touch
  a real camera are gate runs that report rejections.
- **The two-machine path, in full.** The offset handshake over a real network, the guest
  returning samples over the wire, the host merging two real machines' samples, and
  whether the two capture windows really overlap. Structurally complete and **unverified**:
  what has been exercised is one machine (loopback handshake, in-process transfer pair,
  hand-built partner samples).
- **The live magic-wormhole channel.** Not merely unrun — **it cannot run** against the
  installed `magic-wormhole` 0.24.0. Pairing by paste is implemented and tested;
  the relayed offset handshake has no replacement and is **unrun**.
- **A person clicking the GUI.** The window has been constructed and pumped by
  `--smoke-ui`, and its handlers have been driven in-process; **no human has clicked a
  button and no button's full flow has run end to end through the mouse.** The paste
  buttons in particular are wired and their parsing is unit-tested, but they are
  **unrun** as UI actions.
- **The Stop button.** It is wired to the capture loop's abort flag and the report
  records `"stopped by the user before the full duration"` in `stop_reason`, so a
  stopped run cannot be mistaken for a complete one — but **no run has been stopped
  through the window**.
- **The second offset measurement** (`offset_after`, for mid-run clock drift). It is
  implemented and the report prints the movement, but only one measurement is taken by
  the current run flow, so `offset_after` is always `None` and **unrun**.
- **The host's capture written in the probe's bundle format** (DESIGN.md §13 Q16,
  accepted). `bundle.save` is not called by this tool, so
  `python -m latency_probe analyse --bundle …` cannot yet re-derive the host's `delta`.
  **Not implemented**, and therefore unrun.
- **The guest's screen showing it sent samples**, and the guest never seeing a figure.
  The code path is written and the guest is refused an offset by design; **unrun**
  against a real second window.
- **OBS rendering the generated collection at all.** The JSON matches the verified
  reference structurally (asserted by test); whether OBS imports it, whether the Spout2
  plugin attaches, and whether the virtual camera outputs the base canvas or a scaled
  one are all **unrun**. The geometry probe exists for that last one and has only ever
  been fed the synthetic clip.
- **The solo rehearsal** (`latency-tool-solo.json`, own URL in the right half) —
  generated, structurally tested, **unrun**.
- **`opencv_videoio_ffmpeg500_64.dll` and the GPL question** (DESIGN.md Q10). Measured:
  live `cv2.VideoCapture` capture does not need it, so it is excluded from the bundle.
  That is evidence, not a licence conclusion, and the question stays **open**.
- **The packaged exe launched from a normal folder.** The bundle has only been run from
  `tools\latency-tool\dist\latency-tool\`, i.e. **inside the tree**, where the tool
  itself correctly reports that Spout will be refused. Unzip it to the Desktop before
  judging the sender.

## Known limitation: a pattern block at the very corner of the frame

Found while building the fixture, in `latency_probe.protocol.decode` — **not** in this
tool, and not worked around:

**The decoder cannot locate a registration mark that sits in the image's own first rows.**
The coarse mark search runs on a 3× downsampled image, and at the frame boundary its
correlation peak for the top-left mark lands 15 coarse pixels (45 real pixels) down and
to the right — measured: score **0.90 at coarse (0,15)** against **0.66 at the true
origin** — so the refined read finds no codeword cells inside the image and the whole
frame is rejected as `registration failed`.

The generated collection places both blocks at `(0,0)` and `(960,0)`, as the design says,
so **a live session may hit this**. The fixture insets both blocks by 10 px
(`make_fixture.py --inset`, default 10) so the decode path under test is the one a real
scene exercises. If a live run rejects every frame with `registration failed` while the
preview clearly shows two patterns, inset the two sources by ~10 px in OBS — one drag
each — and it will decode. A proper fix belongs in `protocol.decode`'s mark search and is
a question, not an edit here.

## Questions this round could not answer

1. **The magic-wormhole dependency mismatch.** `tools/latency-probe/latency_probe/coord.py`
   cannot work with `magic-wormhole` 0.24.0 (no `transit_helper`, needs Twisted, no
   `allocate()`), and this tool is not allowed to edit it. Which is the intended fix: pin
   a magic-wormhole version that ships the blocking API, or add Twisted, or drop the
   rendezvous server and make paste the documented path? Everything else about pairing —
   payload, version checks, chunking, acks, manual fallback — is built and tested.
2. **The decoder's frame-origin failure** above. Fix it in `protocol.decode`, or make the
   generated collection place the items at an inset and document that the probe's
   `--reference 0,0 --received 960,0` then needs the same inset?
3. **`offset_after`.** Should the run flow take the second offset measurement (an extra
   ~9-sample exchange immediately after the capture), or is drift out of scope for this
   build? The report already prints it when it exists.
4. **`bundle.save` for the host's own capture** (accepted in §13 Q16) is not wired up.
   Should it be, before anyone quotes a figure?
5. **Where should the reports go?** `Documents\LatencyTool\runs\` is not writable for
   this account (`PermissionError: [WinError 5] Access is denied` creating it), so the
   tool falls back to `<tool folder>\runs\` and says so. A portable tool writing beside
   itself is fine; confirm that is wanted rather than a `%LOCALAPPDATA%` location.
6. **One design decision was checked rather than taken on trust**: the two formulas in
   DESIGN.md §1 are correct as written, but only after working the clock algebra in both
   directions — `delta_host = true − offset` and `delta_partner = true + offset`. A
   plausible-looking construction (the one this tool's synthetic partner used first) gave
   the wrong answer in both directions, which is why `remote.py` carries the derivation
   and `tests/test_remote.py` asserts the numbers rather than the prose.
