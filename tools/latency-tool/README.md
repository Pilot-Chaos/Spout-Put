# latency-tool — design round

A Windows GUI tool that measures the end-to-end latency of the Game Capture →
VDO.Ninja → OBS path **between two people**, each watching the other's picture.
This folder holds the **design and a clickable mock**, not the tool.

**Status: nothing here has been run as software.** No production code exists. No
measurement has been taken. The prototype is an HTML file; it was driven headlessly
through its state model (a gate), not clicked through in a browser, because no
browser is available in this session.

| File | What it is |
|---|---|
| `DESIGN.md` | The design: both roles, the whole flow, the mode, the clock offset, the OBS collection, the capture pipeline, packaging, what is unverified, and the questions the owner must answer |
| `prototype.html` | The clickable mock. One file, no install, no network. Open it by double-clicking it. Every number in it is **stub data**, labelled as such in the UI |
| `check-model.mjs` | A gate over the mock's state model. Not testing — see below |

## Open the mock

Double-click `prototype.html`, or:

```powershell
Start-Process 'D:\Projects\quick-heisenberg\Pilot-Gamecapture\tools\latency-tool\prototype.html'
```

It shows both roles (toggle at the top left), the ten prerequisites that gate the
run, every action as a free-play button, and eight guided walkthroughs — the happy
path plus the seven failures a real tester hits: wrong camera, partner never
connects, pattern not where the decoder looks, offset never measured or too
uncertain, capture too short to decode, Spout refused (err=5), and the partner's
samples never coming back.

## The gate

```powershell
node tools/latency-tool/check-model.mjs
```

It extracts the mock's pure `Model` module, checks it references no DOM global,
syntax-checks the page shell, then drives every scenario in both roles and asserts
each step is legal exactly when the scenario says it is. **24/24 checks passed,
exit 0** (recorded 2026-10-11). Per `AGENTS.md` this is a gate over a mock, not
testing: no browser rendered it and nothing measured anything. It is kept because
it caught nine real ordering defects in the mock's own state machine, which is
evidence the gating logic is doing something.

## The crux, in three lines

Each captured frame carries **two publish instants on two clocks**: my own pattern
(Spout, my clock) on the left, the partner's arriving pattern (their clock) on the
right. So `delta = t_mine − t_theirs` is meaningless alone, and the answer is

```
L(partner → me) = delta_mine  + offset
L(me → partner) = delta_theirs − offset      offset = partner_clock − my_clock
```

The offset comes from `tools/latency-probe/latency_probe/clock.py`'s four-timestamp
exchange, minimum-delay sample, host-owned. **The offset's uncertainty is the
dominant error in the whole measurement** — over a relayed handshake it can exceed
the quantity being measured — so the design shows it prominently and refuses to
headline a figure it swamps.

## What it reuses, unchanged

`tools/latency-probe/` — the pattern, the decoder, the statistics, the capture
device-by-name, the Spout sender, the offset handshake and the pairing channel. Its
measurement core and its `--selftest` are not touched. Verified this session:
`python -m latency_probe --selftest` → **18/18 checks passed, exit 0**.

## What is deliberately not here

- No production code, no PyInstaller build, no spec file. This round is a design.
- No second machine. The two-machine topology has never run anywhere.
- No browser click-through of the mock.
- No measurement of any kind.

`DESIGN.md` §12 lists every remaining unknown in one place; §13 is the numbered
list of questions the owner answers before the build starts.
