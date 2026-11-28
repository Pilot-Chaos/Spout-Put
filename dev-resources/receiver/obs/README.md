# OBS scene collection for testing the packed-alpha unpack shader

An importable **OBS 32.2.2** scene collection that sets up the receiver side of the
side-by-side (SBS) packed-alpha format, so `receiver/sbs-alpha-unpack.shader` can be
exercised in OBS without clicking the filter together by hand.

| File | What it is |
| --- | --- |
| `sbs-alpha-unpack-test.json` | The scene collection. This is the thing you copy into OBS. |
| `make-scene-collection.ps1` | Regenerates the JSON from this machine's live collection. Provenance is in its header comment. |
| `verify-scene-collection.ps1` | 69 assertions proving the JSON against the reference collection and against the `.shader` file. Run it after regenerating. |
| `sbs-latency-probe-scene.json` | A second collection, for `tools/latency-probe`: both halves of a Mode A measurement in one 1920x1080 scene. See [below](#the-latency-probe-collection-sbs-latency-probe-scenejson). |
| `make-latency-probe-scene.ps1` | Regenerates that JSON. Provenance is in its header comment. |

The schema is **not invented**. Every structural block is copied verbatim from an
artefact OBS 32.2.2 wrote on this machine:

> `%APPDATA%\obs-studio\basic\scenes\Untitled.json` — read-only, never modified.
> Specifically the `shader_filter` named **BLOCKER** on the browser source
> **Browser 5**, the scene **PACKED OUT**, and the browser source **Browser 7**.

Run `pwsh -File receiver/obs/verify-scene-collection.ps1` to re-check that claim.

---

## What the collection contains

One scene, **`SBS ALPHA TEST`**, holding two browser sources
that both point at the same VDO.Ninja viewer URL
(`https://vdo.ninja/?view=NINJATEST2&room=PixiMeatTest&solo&password=PixiMeatTest`,
copied from the reference — edit it in the source properties for a different stream).
**This imported collection pins a 2560x1440 canvas**, which is this machine's and is *not* the
standard: on any other canvas the item transforms will be wrong, so use the Lua script instead
(it fits to whatever canvas you have) or press Ctrl+F on each source after importing.

| Source | Size | Filter | Crop | Visible on import |
| --- | --- | --- | --- | --- |
| `VDO.Ninja PACKED (alpha unpacked)` | 3840x1080 | **`SBS Alpha Unpack`** (`shader_filter`, enabled) | right 1920 → left half only | **yes** |
| `VDO.Ninja NORMAL (no shader)` | 1920x1080 | none | none | no |

The filter is configured as:

* `shader_file_name` = `D:/Projects/quick-heisenberg/Pilot-Gamecapture/receiver/sbs-alpha-unpack.shader`
  — **absolute**, which is how OBS stores it (the reference does the same). It is also
  forward-slashed, as OBS writes it.
* `from_file` = true ("Load shader text from file"), `override_entire_effect` = false
  (so "Use Effect File (.effect)" is **off**, as `receiver/README.md` requires).
* every uniform the shader declares, at the shader's own documented default:
  `split_point` 0.5, `limited_range` false, `unmultiply` false, `alpha_gain` 1.0,
  `alpha_lift` 0.0, `blank_right_half` true, `debug_view` 0.
* `enabled` = **true**. You do not have to touch the filter.

The shader's `notes` uniform is a `widget_type = "info"` widget and is therefore *not*
written as a setting — the reference proves that, and the verifier checks it.

---

## The latency-probe collection (`sbs-latency-probe-scene.json`)

A second, separate collection for **`tools/latency-probe`** — read that tool's README
first; this file is only the OBS half of it. One scene, **`SBS LATENCY PROBE`**, on a
**1920x1080** canvas, holding the *same pattern twice* so that one captured frame
carries both instants and the end-to-end latency is their difference:

| Source | Native size | Filter | Crop | Lands on canvas | Visible on import |
| --- | --- | --- | --- | --- | --- |
| `latency-probe sender (Spout, reference)` (`spout_capture`) | 1920x1080 — the sender's `--canvas 1920x1080` base frame | none | right 960, bottom 540 → 960x540 | `(0,0)`–`(959,539)` | **yes** |
| `VDO.Ninja received (SBS alpha unpacked)` (`browser_source`) | 3840x1080 — the SBS packed wire frame | **`SBS Alpha Unpack`** (`shader_filter`, enabled) | right 2880, bottom 540 → 960x540 | `(960,0)`–`(1919,539)` | **yes** |

Both items are **1:1**: `scale` 1.0, `bounds_type` 0, no scale filter, and no filter on
either source except that one shader. **Nothing may be scaled or delayed.** The pattern
is a 32x18 grid of 30x30 px cells and the decoder rejects a block it cannot find at 1:1
on its fixed grid.

The pattern is drawn in the **left (colour) half** of the base frame, at its top-left
960x540 (`tools/latency-probe/latency_probe/protocol.py`, `publish_canvas`). That is why
the received item crops a 3840x1080 source by **2880** and not by 960: a shader filter
cannot change a source's dimensions, so the browser source stays at the packed width and
the crop takes the block out of it. Both crops leave the *same picture rectangle* at the
place the capture is told to look — `--reference 0,0 --received 960,0`.

### What it expects to be running

1. **The Python sender**, from a working directory **outside this workspace** (F165),
   named exactly `latency-probe`, publishing the 1920x1080 base frame:

   ```powershell
   cd C:\Users\<you>\Desktop\bin
   D:\Projects\quick-heisenberg\Pilot-Gamecapture\tools\latency-probe\.venv\Scripts\python.exe `
       -m latency_probe sender --name latency-probe --sink spout `
       --canvas 1920x1080 --seconds 600 --fps 240 --ramp-hz 240
   ```

   The Spout source matches the sender name by **exact, case-sensitive** string compare
   (`dev-resources/obs-spout2-plugin/source/win-spout-source.cpp:123`), so any other name
   renders nothing. **Without `--canvas 1920x1080`** the sender publishes only 960x540 and
   both crops in this collection are wrong.

2. **The application, capturing that sender instead of Warudo**, publishing to VDO.Ninja.
   Its room must be the one in the browser source's URL —
   `https://vdo.ninja/?view=NINJATEST2&room=PixiMeatTest&solo&password=PixiMeatTest`,
   copied from `sbs-alpha-unpack-test.json`. Edit it in the source properties for a
   different stream.

3. **OBS's virtual camera**, ON. That is the capture device the probe reads.

   ```powershell
   & .\.venv\Scripts\python.exe -m latency_probe capture --capture virtualcam `
       --device "OBS Virtual Camera" --seconds 20 --out cap.npz `
       --reference 0,0 --received 960,0
   ```

### Importing it

The same drop-in as the collection above — the filename is the collection's name:

```powershell
Copy-Item 'D:\Projects\quick-heisenberg\Pilot-Gamecapture\receiver\obs\sbs-latency-probe-scene.json' `
          "$env:APPDATA\obs-studio\basic\scenes\"
```

Then **Scene Collection → `sbs-latency-probe-scene`** (restart OBS and look again if the
entry is not in the menu yet). Remove it later by switching back to `Untitled` and
deleting that file. **Switching collections replaces your live scene set**, and this one
carries the same four global audio-device slots copied from the template.

### Where it came from, and what is not verified

Every block traces to an OBS-written artefact, per block, in the header of
`make-latency-probe-scene.ps1`: the scene skeleton, hotkeys, audio slots, browser source,
shader filter and the scene-item crop *shape* from `sbs-alpha-unpack-test.json`; the
`spout_capture` source block, key for key, from this machine's `Untitled.json` with only
`spoutsenders` substituted. `pos_rel` / `scale_rel` / `bounds_rel` are computed with
OBS's own arithmetic, fitted against every scene item in the scenes folder (131 items,
zero mismatches): `pos_rel = (pos − canvas/2) / (canvasH/2)`.

**It has not been imported into OBS.** OBS was not launched for it, no Spout sender was
started, and the shader composite remains unverified end to end — the same status as the
collection above. What *was* checked: the JSON parses; its uuids and scene-item ids are
unique with `id_counter` 2 equal to the highest id (the template's own two-item scene
shape); every source and filter block's key set and key order equal the artefact it came
from; and the geometry arithmetic — `1920−960 = 960` and `1080−540 = 540` for the
reference, `3840−2880 = 960` and `1080−540 = 540` for the received, both at `scale 1.0`.

## `setup-test-scene.lua` — build the receiving scene inside OBS

An OBS script for **full-screen avatar transmission testing**: somebody else's Game
Capture is sending their transparent avatar to you, and this builds the scene that shows
it so you can judge whether it arrives and whether its transparency survives. It is
deliberately **not** the latency-measurement scene — that one needs a decoded pattern
block at an exact position and 1:1 scale, and the measurement tool generates it later.

**To use it:** OBS → **Tools → Scripts → `+`** → pick `setup-test-scene.lua`, paste the
VDO.Ninja viewer URL from Game Capture into the URL field, press **Create the test
scene**. It reads the shader from the file sitting next to the script, so the two travel
together — no absolute path is baked in. The scene it makes:

- a browser source at **3840x1080** (for a 1920x1080 sender) and one at **2560x720** (for
  a 1280x720 sender), the second added hidden, both cropped to the **picture half** so
  the mask half is not on screen, both carrying the unpack shader at the publisher's
  contract (`limited_range` on, `unmultiply` off, `blank_right_half` on, gain 1.0, lift
  **0.5**). Lift is deliberately script-side: the shader's own default stays 0.0, so a
  filter added by hand begins there, while a source this script creates starts at 0.5 —
  a half lift that offsets the vibrancy loss the encode/pack/unpack round trip introduces;
- optionally your own local Spout source, if you want it there to compare;
- **nothing else.** No existing scene, source or filter is touched, and it refuses to
  use the name of a scene that already exists rather than overwrite one.

Two browser-source settings are set explicitly because OBS's defaults are wrong for
this: **`fps 60`** (the default is 30, so a 60 Hz sender would be shown at half its
update rate) and **`shutdown true`** (the default is off, and a browser source left
alive registers as a **peer** to any Game Capture still using the same room — the ghost
peers described in `receiver/README.md`).

**Requires the `obs-shaderfilter` plugin for the filter to exist at all.** The script checks
before it creates anything: `obs_source_get_display_name` tells it whether the `shader_filter`
type is registered, and `obs_get_module` / `obs_get_disabled_module` tell it whether the plugin
module is loaded or disabled. It then states one of four outcomes, in the log and — when the
plugin is not usable — at the top of the Scripts panel in OBS's red error style, with the
download page in a selectable field directly beneath it:

- **not installed** — install it, then restart OBS (the official page is logged and shown);
- **installed but this OBS cannot use it** (wrong or outdated version) — reinstall or update it;
- **disabled in OBS** — enable it, then restart OBS;
- **loaded** — said once, with the DLL path.

The wording is deliberately instruction-shaped rather than diagnostic: what is wrong, and the
one action that fixes it. Bold is not exposed by the scripting API; red is OBS's `ERROR` info
style, which is the only emphasis available. The URL field only exists while the warning does,
and it is a real text box rather than a label so it can be selected and copied. The script
deliberately does **not** open a browser for you: a script that can run shell commands is
exactly what makes people wary of scripts.

While the filter is unavailable the create button is disabled (`obs_property_set_enabled`), so
the panel cannot start a run that is known to leave transparency broken. Properties are rebuilt
whenever the dialog is opened and when scripts are reloaded, so installing the plugin and
reloading re-enables the button without editing the script.

**Status: it runs end to end in OBS 32.2.2.** The scene is created, both browser sources are
built, the unpack shader attaches and configures, and the fit lands fullscreen — on this
machine's 2560x1440 canvas the measured scales are 1.333 and 2.0. **On the standard 1920x1080
canvas the same rule gives 1.0 for the 1080p source, so it is native with no rescaling at all,
and 1.5 for the 720p source — arithmetic, not yet observed, because no run has happened on a
1080p canvas.**
Getting there took four failures, all found by running it rather than by reading it, and all
recorded in the script's own header so they are not reintroduced: an access violation from
`obs_enum_filter_types` (which no Lua-level error handling can catch), a wrong argument type
to `obs_source_filter_add` — it takes a filter *source*, not an id — a shader path joined with
the wrong separator, and a summary line that claimed success it had not achieved.

A fifth, found by the install-check tests: **`obs_source_create` returns a truthy userdata even
when creation fails** — OBS logs "Source ID … not found" and "Failed to create source", and the
script still sees a value, so `created == nil` can never be used as a detection method. That is
why the check asks OBS for the type by name and why the filter is only created once the type is
known to exist.

**Not covered by that run:** a second machine; a non-English OBS, where the filter lookup
falls back to the plugin's English default name; and the optional local Spout source.

---

## How to load it

OBS does not have a "load this `.json` into my collections" menu item. `Scene
Collection → Import Scene Collection` **does exist** in this build, but it is the
**third-party migration importer**, not a native-file loader: its dialog is titled
"Import Scene Collection", its help text reads *"Add files to this window to import
collections from OBS or other supported programs"*, it shows a **Detected
Application** column, and the importer list is *OBS Studio / OBS Classic / Streamlabs
/ XSplit Broadcaster* (verified in this install's
`C:\Program Files\obs-studio\data\obs-studio\locale\en-US.ini`, lines 883 and
1518–1533).

The mechanism that matches how OBS actually stores collections is a **drop-in**:

1. **Copy the file into the scenes folder.** The filename is the collection's name.

   ```powershell
   Copy-Item 'D:\Projects\quick-heisenberg\Pilot-Gamecapture\receiver\obs\sbs-alpha-unpack-test.json' `
             "$env:APPDATA\obs-studio\basic\scenes\"
   ```

   That lands it next to `Untitled.json` in
   `C:\Users\<you>\AppData\Roaming\obs-studio\basic\scenes\`. OBS records the active
   collection by filename in `%APPDATA%\obs-studio\user.ini`
   (`SceneCollectionFile=Untitled.json`), and this folder is that pool.

2. **Switch to it:** OBS → **Scene Collection** menu → click
   **`sbs-alpha-unpack-test`**. (The filename and the JSON's own `"name"` field are
   deliberately identical, so the menu label reads the same either way.)

3. If the new entry is not in the menu, **restart OBS** and look again. OBS builds
   that menu from the folder listing; whether it re-scans while running is something
   I could not check without launching OBS, so a restart is the safe move.

4. To remove it later: switch back to `Untitled`, then delete
   `%APPDATA%\obs-studio\basic\scenes\sbs-alpha-unpack-test.json`.

**Switching collections replaces your live scene set.** Do it from a known-good
state, and remember the collection also carries the four global audio-device slots
(Desktop Audio, FIREFOX RAW, MIC, STREAM IN) copied from `Untitled.json` — all muted,
as they are there. Change them under **Settings → Audio** if you do not want them.

### Honest limits of these instructions

* I did not launch OBS. Everything above is from this machine's OBS install files
  (locale strings, `user.ini`, the scene-collection folder) and its written
  collections — not from watching the menu appear.
* Whether the "OBS Studio" entry in the Import dialog would *also* accept a bare
  native OBS 32 `.json` is **unverified**. The drop-in route is unambiguous; that one
  is not, which is why it is not the recommended path.
* The stored shader path is absolute. Move or rename the repo and the filter will
  find no file; re-point **Shader text file** in the filter properties, or switch the
  filter to pasted-text mode (`from_file: false` + `shader_text`).

---

## What to check after switching to the collection

1. The scene `SBS ALPHA TEST` appears, with the two sources above. Give the VDO.Ninja
   page a few seconds to negotiate.
2. **Program output** shows the avatar composited over a bright background with **no
   dark fringe** and no bright halo at the soft edges.
3. Open the filter (**right-click the packed source → Filters**) and confirm it reads
   **User-defined shader**, *enabled*, with **Load shader text from file** ticked,
   **Use Effect File (.effect)** unticked, and **Shader text file** pointing at
   `receiver\sbs-alpha-unpack.shader`.
4. Confirm the uniform controls show the defaults listed above.
5. **Debug view → `Alpha mask only`**: the silhouette should be hard black and white
   with nothing behind it. Grey where it should be black means the range is
   compressed → turn on **Expand limited-range alpha**. An offset silhouette means
   the video is not exactly filling the browser source, so fix the VDO.Ninja
   clean-output parameters or nudge **Split point**.
6. **Debug view → `Colour half raw (as transmitted)`**: the colour half unmodified,
   with the right half repeating it. A seam at the split means the split point is off.
7. Set **Debug view** back to `Normal` when done.
8. Check **Help → Log Files → View Current Log** if the source renders nothing at all
   — OBS shows no on-screen error for a shader compile failure.

---

## The one manual step (and why it cannot be automated on this route)

**You must click the eye icon to swap which of the two browser sources is visible.**
On import the shader path is shown; one click in the **Sources** list (or a Stream
Deck / hotkey bound to scene-item visibility) hides it and shows the plain
`VDO.Ninja NORMAL (no shader)` source instead.

It is not the filter's enabled state — that is authored `true` and stays `true`. The
toggle is **scene-item visibility**, and it is needed because the two modes need
*different output geometry*:

* Packed mode needs the unpack shader **and** a crop to the left half, because a
  shader filter cannot change a source's dimensions.
* Normal mode must not be cropped and must not be unpacked.

There is no way to make that conditional from inside this route:

* A **browser source cannot configure a filter on itself.** `window.obsstudio` has no
  filter, source, scene-item or property functions; the permission system gates only
  scenes, transitions, the replay buffer, streaming, recording, the virtual camera and
  status.
* **OBS offers no JavaScript injection** into a browser source. Custom CSS is CSS.
* **A shader cannot see the incoming video's native resolution.** `uv_size` and
  `uv_pixel_interval` describe the browser source's configured size, so a
  packed-vs-unpacked test inside the shader cannot distinguish the two modes.
* **A scene-item crop is static**, so an always-on filter cannot un-crop itself for
  the normal case.

obs-websocket *could* do it (`SetSceneItemEnabled`, or `SetSourceFilterEnabled`), but
that route deliberately asks you to enable the WebSocket server and run a helper. This
route asks for one click instead. That trade is exactly why it is ranked as the
zero-software fallback.

---

## Validation status — read this before trusting the file

* **Nothing here was validated by loading it in OBS.** OBS was not launched. The
  collection has never been parsed by OBS, and the shader composite remains
  **unverified end to end**, as `receiver/README.md` already says.
* What *was* verified: the JSON parses (`ConvertFrom-Json`), and
  `verify-scene-collection.ps1` passes **69/69** assertions — top-level key set and
  order equal the reference's 25 keys; each source's key set equals a real reference
  source of the same `id`; both scene-item transforms are byte-equal to the reference
  items they were copied from (name/uuid/id/visible excepted); the four global audio
  blocks, `quick_transitions`, `virtual-camera`, `resolution` and the scene `notes` are
  deep-equal to the reference; the filter's kind id, key set and enabled flag match the
  reference `shader_filter`; and the filter's setting keys and values equal exactly the
  non-`info` uniforms the `.shader` file declares, at their declared defaults.
* Per `AGENTS.md`: this is not code, so no build or test gate applies. The
  PowerShell scripts above are sanity checks over text files, **not** a substitute for
  running OBS. **Testing has not been completed.**
