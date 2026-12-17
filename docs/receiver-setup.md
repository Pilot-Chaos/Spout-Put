# Receiver setup: showing Spout Put's senders in Streamlabs Desktop or OBS

The receiver publishes every incoming stream as its own Spout2 sender. This page covers the last
step: putting those senders on screen with transparency, either by hand or with the optional helper
script.

- **Manual setup** is the supported baseline. It works on any Streamlabs Desktop or OBS build that
  has a `Spout2 Capture` source.
- **`receiver/streamlabs-scene-helper.ps1`** is optional. It creates one scene and one pinned
  `Spout2 Capture` source per sender through Streamlabs Desktop's local API. It is a dry run unless
  you pass `-Apply`.

Nothing in this page involves editing scene collection files, and the helper never does either.

## 1. Before you start

1. Start the receiver and let it publish at least one sender. A Spout sender only exists while its
   publisher runs; the source list in Streamlabs is built from senders that are already live.
2. Note the exact sender names. They are the names the receiver shows for each card or stream; the
   source stores the literal string you pick, so copy them rather than retyping them.
3. Put Streamlabs Desktop and the receiver on the same GPU. A sender published on one GPU cannot be
   opened by a receiver running on another; the source stays black and the Spout2 Capture log says
   the shared texture could not be opened.

## 2. Manual setup in Streamlabs Desktop (1.22.5)

1. In the scene you want, click **Add Source** (the `+` in Sources) and choose **Spout2 Capture**.
2. In **Spout Senders**, pick the sender by its exact name.
   **Do not leave it on "Use first available sender".** With more than one sender publishing, the
   first available one is whatever Spout enumerates first, so two Spout2 Capture sources can end up
   showing the same stream and the wrong avatar appears on the wrong card.
3. Set **Composite mode** to **Default**. Default consumes straight alpha, which is what the
   receiver sends. `Opaque` throws transparency away; the two premultiplied modes will darken or
   lighten edges.
4. Position and scale the source as usual. Streamlabs saves the scene itself.
5. Repeat for each sender. Give each source a name you can recognise; the name is cosmetic, the
   `Spout Senders` value is the binding.

The same source can be added to more than one scene, but do not add two sources that point at the
same sender unless you deliberately want two copies.

### Check it worked

Open the source's properties again. `Spout Senders` shows the exact sender and `Composite mode`
shows `Default`. If the properties show the right sender but the picture is black, the sender is not
publishing, the receiver is not running, or the two processes are on different GPUs.

## 3. Manual setup in OBS Studio

1. **Sources → + → Spout2 Capture**, and choose the sender by its exact name — again, never "Use
   first available sender".
2. **Composite mode → Default**.
3. OBS stores the source as `{"compositemode":3,"spoutsenders":"<your sender>"}`. That is the same
   shape Streamlabs uses, so a scene copied between the two keeps working.

If your OBS build has no `Spout2 Capture`, install a Spout2 plugin that provides the `spout_capture`
source; without it the source kind does not exist and nothing on this page applies.

## 4. The helper script (optional)

`receiver/streamlabs-scene-helper.ps1` talks to Streamlabs Desktop's local JSON-RPC API over the
named pipe `\\.\pipe\slobs`. There is no automatic fallback: pass `-Tcp 127.0.0.1:28194` to use
loopback TCP instead, which is what a build without the named pipe needs. It reads the scene and
source lists, then either prints what it would do or does it.

```powershell
# Dry run: prints the exact calls, changes nothing.
powershell -NoProfile -ExecutionPolicy Bypass -File receiver\streamlabs-scene-helper.ps1 `
    -Senders "spout-put-1,spout-put-2"

# Create the scene and the sources.
powershell -NoProfile -ExecutionPolicy Bypass -File receiver\streamlabs-scene-helper.ps1 `
    -Senders "spout-put-1,spout-put-2" -Apply
```

Options that matter:

| Option | Meaning |
| --- | --- |
| `-Senders` | Exact sender names, **comma separated**. A name may contain spaces (`-Senders "stream one,stream two"` is two names); surrounding whitespace is trimmed and a name cannot contain a comma. An empty entry such as `a,,b` stops the run with exit 64 rather than silently dropping a stream. Required. |
| `-Apply` | Actually create. Without it the script is read-only. With it, every exact JSON-RPC call is printed immediately before it is sent. |
| `-Scene` | Scene to use or create. Default `Spout Put`. |
| `-Reuse` | When a sender is already captured in another scene, add that existing source instead of creating a second capture source. |
| `-Tcp` | Use loopback TCP instead of the pipe: `-Tcp 127.0.0.1:28194`, `-Tcp localhost:28194`, `-Tcp [::1]:28194`, or just `-Tcp 28194`. A non-loopback address is refused with exit 64 — Streamlabs' API listens on loopback only. |
| `-Json` | Print one JSON object instead of prose: `{mode, scene, actions, errors}`, where each action is `{sender, action, sourceId, reason}`. |

What it does, exactly:

- Preflight: confirms this Streamlabs build has `Spout2 Capture`, lists scenes, and reads every
  existing `spout_capture` source's settings.
- Creates the scene only when no scene with that exact name exists.
- For each sender, creates one source with
  `{"spoutsenders":"<exact sender>","compositemode":3}` — the same as picking the sender and Default
  by hand.
- Skips a sender that is already captured in that scene, even if the existing source has a different
  display name or a different stored composite mode. It reports the latter and leaves it alone.
- Re-reads the scene afterwards to verify the sources are present and pinned to the right sender.

What it never does:

- It never edits `%APPDATA%\slobs-client\SceneCollections\` or `%APPDATA%\obs-studio`. Scene state is
  written by Streamlabs itself; hand-editing a collection while the app runs loses the edit or
  breaks the collection.
- It never deletes, renames or reconfigures an existing source, scene, filter or audio device.
- It never switches the scene collection or the active scene.
- It never enables Streamlabs' websocket server and never reads or uses the API token.

### When it refuses

| Exit | Meaning | What to do |
| --- | --- | --- |
| `0` | Done, or nothing to do. | — |
| `2` | Cannot reach Streamlabs. | Start Streamlabs Desktop; in Settings → Developer make sure **Named Pipe** is enabled (that page may need `--adv-settings`). |
| `3` | Unsupported build or feature. | The build lacks `Spout2 Capture`, or the API no longer has a method the helper needs. Use manual setup. |
| `4` | Ambiguous state. | Two scenes share the name, or one differs only by case. Rename or delete one, then re-run. |
| `5` | The app rejected a call or verification failed. | Read the printed message; nothing is retried blindly. |
| `64` | Usage error. | Check `-Senders` (comma separated; no empty entries) and the option names; `-Tcp` must be loopback. |

`-SelfTest` runs the helper's mock scenario suite without Streamlabs and exits 0 when the harness is
healthy. It is meant for development and CI, not for setup.

The helper speaks an API Streamlabs does not version publicly. If a future Streamlabs release changes
it, the helper exits 3 and manual setup in §2 still works. That is why the helper is a separate
script rather than a button inside the app.

## 5. Troubleshooting

| Symptom | Likely cause | Fix |
| --- | --- | --- |
| Source is black | Sender is not publishing, receiver stopped, or different GPUs | Start the sender first; check the source's `Spout Senders` value; put both processes on one GPU. |
| Two sources show the same stream | Both are on "Use first available sender", or a sender name was mistyped | Pin each source to its exact sender. |
| No transparency, hard rectangular edges | Composite mode is `Opaque` | Set it to `Default`. |
| Edge halo or washed-out colours | Composite mode is one of the premultiplied modes | Set it to `Default`. |
| Sender missing from the list | Sender not running, or the properties dialog was opened before it started | Start the sender, close and reopen the source properties. |
| Two senders with the same name | Spout auto-suffixes a duplicate registration (`name_1`) | Rename one publisher, or pin the suffixed name. |
| Renamed sender stops updating | The source is pinned to the old literal name | Reopen properties and pick the new name. |
| Helper exits 2 while Streamlabs is running | Named pipe disabled or renamed in Settings → Developer | Enable the pipe, or pass `-Tcp 127.0.0.1:28194`. |

## 6. Related

- `docs/local-control-api.md` — the app's own local control API (a different surface from the
  Streamlabs pipe; do not confuse the two ports).
- `receiver/obs/setup-spout-put.lua` — the older Browser Source + shader path for watching a
  VDO.Ninja viewer URL directly in OBS. It is not part of the receiver path described here.
- `.research/0.3-receiver/scene-injection.md` (gitignored local research, present only in a working
copy) — the evidence behind the Streamlabs API calls, the
  kind string and the composite-mode values.
