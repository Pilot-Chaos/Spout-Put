# Receiver setup: showing Spout Put's senders in OBS Studio or Streamlabs Desktop

The receiver publishes every incoming stream as its own Spout2 sender. This page covers the last
step: putting those senders on screen with transparency in **OBS Studio** or **Streamlabs Desktop**.

- **In-app Automatic Scene Setup (Settings tab) is the primary path.** It connects to **OBS Studio**
  (WebSocket) or **Streamlabs Desktop** (Third Party Connections), adds pinned `Spout2 Capture`
  sources to a dedicated scene, and is live-tested on both. Connections are loopback-only by
  default; turn on LAN access in Settings only when OBS or Streamlabs runs on another computer.
- **Manual setup** works on any OBS Studio or Streamlabs Desktop build that has a `Spout2 Capture`
  source.
- **Low-trust fallbacks** are for users who do not want Spout Put to control OBS or Streamlabs:
  the static OBS Lua script `receiver/obs/setup-receiver-spout.lua` (no network access) and the
  external `receiver/streamlabs-scene-helper.ps1` (Streamlabs only, loopback only, dry run by
  default).

Nothing in this page involves editing scene collection files. The in-app setup and the fallbacks
never switch your active scene or delete existing sources.

## 1. Before you start

1. Start Spout Put's receiver and let it publish at least one sender. A Spout sender only exists
   while its publisher runs; the source list in OBS and Streamlabs is built from senders that are
   already live.
2. Note the exact sender names. They are the names the receiver shows for each card or stream;
   the source stores the literal string you pick, so copy them rather than retyping them.
3. Put OBS Studio or Streamlabs Desktop and the receiver on the same GPU. A sender published on
   one GPU cannot be opened by a receiver running on another; the source stays black and the
   Spout2 Capture log says the shared texture could not be opened.
4. For Automatic Scene Setup, prepare the app connection: in **OBS Studio**, turn on
   **Tools → WebSocket Server Settings → Enable WebSocket Server**; in **Streamlabs Desktop**,
   open **Settings → Mobile → Third Party Connections** and turn on **Allow third party
   connections**. OBS also needs a Spout2 plugin that provides `Spout2 Capture`; Streamlabs
   includes it by default.

## 2. Automatic Scene Setup (primary, live-tested)

Configure the connection on Spout Put's **Settings** tab, then run setup from the **Receive** tab.
Both OBS WebSocket and Streamlabs Desktop are live-tested, including **Test OBS Connection** /
**Test Streamlabs Connection**, per-card **Setup in OBS** / **Setup in Streamlabs**, and **Setup all
in OBS** / **Setup all in Streamlabs**.

### Configure the connection

1. On **Settings**, set **Dedicated scene name** (default `Spout Put Receiver`) and **Source name
   prefix** (default `Spout Put Receiver`; creates `Spout Put Receiver 1`, `Spout Put Receiver 2`,
   and so on, numbered by Receive card slot).
2. **OBS Studio:** Check **Enable OBS Studio scene setup**. Keep **Auto-read port & password from
   OBS WebSocket config (`%APPDATA%`)** checked, or enter Host, Port (default `4455`) and password
   manually. Click **Test OBS Connection**.
3. **Streamlabs Desktop:** Check **Enable Streamlabs Desktop scene setup**. In Streamlabs, copy
   the API token from **Settings → Mobile → Third Party Connections** into Spout Put (the token is
   stored encrypted on your Windows account). Click **Test Streamlabs Connection**.
4. **Loopback by default:** Both connections use `127.0.0.1`. Leave that alone for a normal
   single-PC setup. If OBS or Streamlabs runs on another computer, tick **Allow non-loopback (LAN)
   connections to OBS/Streamlabs** in Settings first and point Host at that machine; without the
   opt-in, Spout Put does not connect to non-loopback hosts. LAN mode is not protected by loopback,
   and the Streamlabs API token is sent without TLS: use only a host you trust. The external helper
   in section 4 is always loopback-only.

### Run setup

On the **Receive** tab, click **Setup in OBS** / **Setup in Streamlabs** on one card, or
**Setup all in OBS** / **Setup all in Streamlabs** for every configured card. Each run asks for
confirmation first; tick **Skip confirmation and run immediately next time** in that dialog to skip
the prompt from then on (the choice is saved with the other scene-setup settings).

What it does:

- Creates the dedicated scene only when no scene with that exact name exists.
- Creates or updates one `Spout2 Capture` source per card inside that scene, named
  `<Source prefix> <n>`, pinned to the card's exact sender name (for example `SpoutPut: CoHost1`)
  and set to **Composite mode → Default**.
- Fits each newly added source to the canvas. OBS scales new sources to the canvas automatically.
  Streamlabs' fit-to-screen needs the receiver live so the source reports its size; if no frames
  have arrived, the source is left at `1:1`. Activate the card, run setup again, or press **Fit to
  Screen** in Streamlabs.
- Never deletes scenes or sources, never switches your active scene, and never moves or resizes
  sources you have already arranged.
- Re-reads the scene afterwards to verify each source is present and pinned to the right sender.

### Check the connection

If **Test OBS Connection** fails, make sure OBS is running, **WebSocket Server** is enabled, and
the port and password match (leave auto-read on to use OBS's own config). If **Test Streamlabs
Connection** fails, re-copy the token and confirm **Allow third party connections** is still on;
toggling it off and back on refreshes the token. If you turned on LAN access, confirm Host names
the other machine and that its firewall allows the connection.

## 3. Manual setup in Streamlabs Desktop or OBS Studio

Use this when you prefer not to connect the apps, or on a build where Automatic Scene Setup is
unavailable.

### Manual setup in Streamlabs Desktop (1.22.5)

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

### Manual setup in OBS Studio

1. **Sources → + → Spout2 Capture**, and choose the sender by its exact name — again, never "Use
   first available sender".
2. **Composite mode → Default**.
3. OBS stores the source as `{"compositemode":3,"spoutsenders":"<your sender>"}`. That is the same
   shape Streamlabs uses, so a scene copied between the two keeps working.

If your OBS build has no `Spout2 Capture`, install a Spout2 plugin that provides the `spout_capture`
source; without it the source kind does not exist and nothing on this page applies.

### Check it worked

Open the source's properties again. `Spout Senders` shows the exact sender and `Composite mode`
shows `Default`. If the properties show the right sender but the picture is black, the sender is
not publishing, the receiver is not running, or the two processes are on different GPUs.

## 4. Low-trust fallback helpers

These are for users who do not want Spout Put to control OBS or Streamlabs through their APIs.
Both stay separate from the primary path above.

### OBS Lua script (`receiver/obs/setup-receiver-spout.lua`)

A static OBS Lua script with zero network access. On Spout Put's **Settings** tab, use **Manual OBS
Lua Script → Open Script Folder** and **Copy Spout Sender Names**; then in OBS open
**Tools → Scripts**, add `setup-receiver-spout.lua`, paste the sender names, and run it. The script
creates or updates `Spout2 Capture` sources inside OBS without enabling WebSocket control.

### Streamlabs helper script (`receiver/streamlabs-scene-helper.ps1`)

`receiver/streamlabs-scene-helper.ps1` talks to Streamlabs Desktop's local JSON-RPC API over the
named pipe `\\.\pipe\slobs`. There is no automatic fallback: pass `-Tcp 127.0.0.1:28194` to use
loopback TCP instead, which is what a build without the named pipe needs. It only connects to
loopback; a non-loopback address is refused with exit 64. The helper reads the scene and source
lists, then either prints what it would do or does it.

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
| `-Scene` | Scene to use or create. Default `Spout Put Receiver`. |
| `-Reuse` | When a sender is already captured in another scene, add that existing source instead of creating a second capture source. |
| `-Tcp` | Use loopback TCP instead of the pipe: `-Tcp 127.0.0.1:28194`, `-Tcp localhost:28194`, `-Tcp [::1]:28194`, or just `-Tcp 28194`. A non-loopback address is refused with exit 64 — the helper only connects to loopback. |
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

### When the helper refuses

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

The helper speaks an API Streamlabs does not version publicly. If a future Streamlabs release
changes it, the helper exits 3 and Automatic Scene Setup or manual setup in section 3 still works.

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
| **Test OBS Connection** fails | OBS not running, WebSocket Server disabled, or wrong port/password | Start OBS; enable **Tools → WebSocket Server Settings → Enable WebSocket Server**; keep auto-read or set port `4455` and password. |
| **Test Streamlabs Connection** fails | Third Party Connections off, or token stale | Turn **Allow third party connections** off and back on, copy the fresh token, and test again. |
| New Streamlabs source is at `1:1` | The receiver was not live, so the source reported no size | Activate the card, run setup again, or press **Fit to Screen** in Streamlabs. |
| Helper exits 2 while Streamlabs is running | Named pipe disabled or renamed in Settings → Developer | Enable the pipe, or pass `-Tcp 127.0.0.1:28194`. |

## 6. Related

- `docs/local-control-api.md` — the app's own local control API (a different surface from the
  Streamlabs API; do not confuse the two ports).
- `receiver/obs/setup-receiver-spout.lua` — static low-trust OBS fallback for creating or updating
  `Spout2 Capture` sources without WebSocket access.
- `receiver/streamlabs-scene-helper.ps1` — low-trust Streamlabs fallback, loopback only.
- `receiver/obs/setup-spout-put.lua` — the older Browser Source + shader path for watching a
  VDO.Ninja viewer URL directly in OBS (macOS/Linux/fallback). It is not part of the built-in
  Spout receiver path described here.
