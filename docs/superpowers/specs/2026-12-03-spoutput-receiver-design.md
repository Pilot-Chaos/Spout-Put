# Spout Put 0.3 Receiver — Design Spec

- Status: design approved; reconciled against shipped 0.3.0 (2026-12-15)
- Date: 2026-12-03
- Branch: `wt/0.3features`
- Research: private receiver research notes (not shipped)
- Deferred list: `docs/receiver-deferred-features.md`

## 1. Goal

Add a native VDO.Ninja receiver to Spout Put. It joins a stream as a viewer, decodes
H.264/HEVC/AV1 with hardware acceleration, unpacks Spout Put's side-by-side alpha format on the GPU,
and publishes the result as one Spout2 sender per stream. Streamlabs Desktop's built-in Spout2
Capture source consumes it with straight alpha, so no OBS shader plugin is required.

The receive path must not share a process with the send path. A receiver crash must not stop a
running send, and a send crash must not drop received streams.

## 2. Non-goals (0.3.0)

- No real-time compositing: no scaling, positioning, cropping, flipping, keying, or effects.
- No preview rendering inside Spout Put. Users see the source in Streamlabs/OBS.
- No mixdown or monitoring bus. One child per stream; Streamlabs selects audio per child.
- No VP9 receive. VP9 is software-encode only and does not ship.
- No strict ack gating on the publisher side; existing OBS Browser Source + shader users keep working.
- No CPU software decode in normal operation. Hardware decode (Media Foundation first, FFmpeg
  D3D11VA fallback) or a named failure; software decode is not a supported path.

## 3. User-facing behaviour

### 3.1 Navigation

The main window has **Send** tabs (up to 8, added with `+ New sender`), the **Receive** tab, and the
**Settings** tab. Each Send tab is its own worker-backed page; Receive and Settings are
`QScrollArea` pages. Widgets keep their object names so the existing UI tests continue to locate
them.

### 3.2 Receive cards

One card per configured stream, up to 16 cards. Each card contains:

- URL field (VDO.Ninja viewer/share URL or stream ID) and label.
- **Activate/Stop** button.
- One-line status: `Stopped`, `Starting`, `Live`, `Reconnecting`, `Failed: <reason>`.
- Optional **auto-start on launch** toggle, default off.
- Collapsible advanced section, reusing `CollapsibleSection` (persisted as `ui/sections/receiveCard<i>Open`), containing:
  - Spout sender name (default `SpoutPut: <label>`; label defaults to stream ID; editable).
  - Audio device, volume, mute.
  - Buffer size, split point, limited-range, alpha gain, alpha lift.
  - Codec, resolution, fps, bitrate, decode time, dropped frames, reconnect count. **Shipped card UI stats** are `FPS`, `bitrate`, and `restarts`; the active decoder and late drops are reported in diagnostics and Support Bundles (see §16).

No card activates automatically on launch unless its auto-start toggle is on. Activation is a
deliberate user action.

### 3.3 Shutdown and stop

On Stop, window close, or app exit:

1. Ramp audio gain to zero.
2. Publish one all-transparent BGRA frame (`0,0,0,0`) at the stream's display resolution.
3. Hold ~1000 ms. This beats Streamlabs' 100 ms default and 1000 ms slowest source poll while staying inside the 2 s stop grace.
4. `ReleaseSender()` and terminate the child.

This prevents a stale ghost frame in Streamlabs/OBS. A fully transparent clear frame is used, not
opaque black.

If a worker exits unexpectedly, the supervisor kills and reaps it and frees the sender name. A
parent-hosted clear sender is not used in 0.3.0: the child's shared texture dies with the process,
and the parent cannot publish into it. If the card restarts, the replacement worker publishes an
all-transparent frame before its first content frame; on terminal failure the supervisor logs the
stale frame and the user can hide or remove the source. This is the only clear that is physically
possible without a parent-hosted sender.

### 3.4 CLI and local control

Receive is a first-class CLI feature in 0.3.0, added with the first slice rather than wrapped on
later:

- `--receive <url>` (**one link, one card** - not repeatable in 0.3.0; see §16), `--receive-label`, `--receive-spout-name`,
  `--receive-audio-device`, `--receive-buffer-ms`; works with `--headless`.
- `spout-put-receiver.exe` is the internal worker launched per card; it is not a documented user entry point.
- Local control API: `GET /receive` returns per-card state; commands `receive_stop` and
  `receive_restart` act on the card launched with `--receive`. `receive_start` is removed because a
  running session cannot add a card. The command set stays closed and additive.
- CLI `--receive` runs a card built from CLI flags only: it does not read or write `ReceiveSettings`
  (the per-card `receive/card/<i>` storage) and is not restored on a later launch. GUI Receive cards
  use that per-card storage and are activated on launch only when their auto-start toggle is on.

### 3.5 Scene setup

In-app **Automatic Scene Setup** is the shipped primary path and is live-tested on OBS WebSocket
and Streamlabs Desktop (Test Connection, per-card Setup in, and Setup all; new sources are fit to
the canvas). Connections are loopback-only by default; the **Allow non-loopback (LAN) connections to
OBS/Streamlabs** opt-in in Settings permits a non-loopback Host, where traffic is not protected by
loopback and the Streamlabs API token is sent without TLS. The external helper remains loopback-only.

- The app connects to OBS Studio over WebSocket (default `127.0.0.1:4455`, optionally auto-reading
  `%APPDATA%` OBS config) and to Streamlabs Desktop over its Third Party Connections API (default
  `127.0.0.1:59650`; token stored DPAPI-encrypted).
- Auto setup only creates or updates Spout Put's own `Spout2 Capture` sources inside a dedicated
  scene; it never deletes scenes or sources, switches the active scene, or moves sources already
  positioned. It never edits scene collection files behind a running Streamlabs/OBS.
- Low-trust fallbacks for users who do not want OBS/Streamlabs externally controlled: the static
  OBS Lua script `receiver/obs/setup-receiver-spout.lua` (no network access) and the optional
  external `receiver/streamlabs-scene-helper.ps1` (dry-run default; loopback only) over Streamlabs'
  local JSON-RPC API (`\\.\pipe\slobs`, TCP 127.0.0.1:28194). The external helper is not required.
- The spec's earlier "Copy setup steps" action is **not shipped** in 0.3.0; setup steps live in the
  docs. Manual setup remains documented for any build with `Spout2 Capture`, and the steps must
  select the **exact sender name**, never the default "Use first available sender".

## 4. Architecture

```
Spout Put (Qt parent)
  ├─ supervisor: one QProcess per active card
  │    JSON lines over stdout/stdin; job object KILL_ON_JOB_CLOSE
  └─ settings: DPAPI-protected JSON per card at receive/card/<i>

spout-put-receiver.exe (Qt-free worker, one stream)
  VdoSignaling viewer: joinroom → listing → play → answer
  libdatachannel PeerConnection (RecvOnly video, optional audio)
    media handler: configurable reorder buffer, NACK/RTX normalize, PLI,
                   H.264/H.265 depacketizer, AV1 depacketizer (wired directly in receiver_worker; reorder/NACK pipeline deferred - §16)
    bounded frame queue
  decode thread: FFmpeg AVCodecContext, d3d11va, shared ID3D11Device
  present thread: sole immediate-context owner
    cs_5_0 unpack: NV12/P010/BGRA → straight BGRA B8G8R8A8_UNORM
    SpoutDX SendTexture(ID3D11Texture2D*, left W×H sub-rect)
  WASAPI render + 1×1 visible off-screen window
```

- One child per active stream. Windows audio sessions are per process, so this is required for
  per-card Streamlabs Application Audio Capture. It also isolates crashes to one card.
- Parent supervises on the GUI thread: start, stop, restart. On an unexpected exit it kills and
  reaps the worker, frees the sender name, restarts once, and reports `Failed` if the worker exits
  again within 60 s. A restarting worker publishes a clear frame before its first content frame.
- IPC is JSON lines over stdio for control and status. No video or audio frames cross IPC.
- A Windows job object with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` guarantees worker termination
  because the app's force-exit path returns before `core.shutdown()`.

## 5. Signalling and wire contract

- Viewer joins with the existing password/salt hash rules; listing `streamID`s carry a 6-hex salt
  suffix that must be stripped before `play`. Wrong salt/password connects silently and never
  receives an offer; a first-frame watchdog reports it.
- The publisher sends the offer; the viewer answers. ICE is batched viewer→publisher as
  `type:"remote"` and arrives publisher→viewer as `type:"local"`. ICE policy reuses
  `ice_config.h`.
- AES-256-CBC with a per-message `vector`; decryption failures are dropped, never accepted as
  plaintext. `password=false|0|off` disables encryption.
- Keepalive: answer pings, send a ping after 3 s idle.
- Reconnect: WSS 1 s doubling to 30 s; view retry 15 s → 45 s → 180 s; minimum 1500 ms between
  `play` requests; listing reconciliation with a 10 s grace before teardown; terminal alerts
  (`already in use`, `duplicate`, `not approved`, `rejected`) suppress reconnect.

### 5.1 Packed alpha handshake

Spout Put emits its own token, `spoutput-alpha-layer-v1`; VDO.Ninja's `packed-sbs-v1` spelling is
accepted on receive only for compatibility and is never emitted:

- Receiver capability hello, once per data channel:
  `{"alpha_hello":"spoutput-alpha-layer-v1"}`.
- Publisher gate: Spout Put's publisher announces only to a peer that sent that hello, once per
  connection after the data channel opens and only while Side-by-Side horizontal packing is the
  active layout: `{"alpha_send":"spoutput-alpha-layer-v1","alpha_mid":"<negotiated video MID>","alpha_meta":{...}}`.
- Receiver acknowledgement: `{"alpha_receive":"<same token as the announcement>","alpha_mid":"<same MID>"}`
  (plus `alpha_gen` when a positive generation was accepted). The receiver accepts either
  `spoutput-alpha-layer-v1` or `packed-sbs-v1` on receive and echoes whichever token arrived.
- Withdrawal/failure: `{"alpha_receive":"","alpha_mid":"<same MID>"}`.
- Acceptance requires exact token equality with the accepted token and `alpha_mid == current videoMid()`.

The hello gate means a VDO.Ninja browser peer and an older receiver are never told to prepare an
alpha renderer. Spout Put's publisher **continues sending packed frames whether or not a receiver
acknowledged**; the hello gate controls only the announcement. This preserves existing OBS Browser
Source + shader compatibility. The receiver acknowledges a valid announcement so it also works with
upstream senders that gate on the ack.

Optional metadata goes in a sibling object only, never in the token value. The normative shape is
**flat**, exactly the member list in `native-qt/include/versus/receiver/packed_alpha_protocol.h`:

```json
"alpha_meta": {
  "v": 1,
  "layout": "sbs-h",
  "mask": "lum",
  "alpha": "straight",
  "zero": "black",
  "carrier": "2w",
  "displayW": 1920,
  "displayH": 1080,
  "packedW": 3840,
  "packedH": 1080,
  "fps": 60,
  "codec": "h264",
  "srcApp": "Spout Put",
  "srcVersion": "0.2.81",
  "bufferHintMs": 60,
  "gen": 1
}
```

Spout Put's `alpha_meta` always includes `v` and `gen`; every other member is omitted when unset,
so an absent member — never a zero or an empty string — is the single spelling of "not stated".
Legacy announcements (such as Game Capture 0.2.68's bare `alpha_send`) may omit `alpha_meta` and
therefore `gen` entirely. The value tokens carry the meaning: `mask: "lum"` is the neutral
grayscale copy of alpha described in 5.2, `zero: "black"` is the `A==0`-means-black convention, and
`carrier: "2w"` is the doubled coded width. No nested objects are part of the contract.

Unknown top-level fields are inert. Unknown `alpha_meta` fields are ignored. Fields are hints for
configuration, not authority: the receiver validates them against the SDP and the decoded frames.

**What a receiver may assume.** `gen` identifies one announcement, not one configuration. Positive
generations are enforced per connection: a receiver accepts a positive `gen` only when it is
strictly greater than the last positive generation accepted on that connection; a duplicate or
lower positive generation is ignored (no metadata replacement, no acknowledgement). A new
connection or peer offer resets the expectation. A missing/zero `gen` is the legacy form and is
accepted without generation filtering so older senders remain compatible; once a positive
generation has been accepted, a zero-generation message is treated as a stale downgrade and
ignored. Legacy zero-generation announcements are acknowledged with the original two-field
`alpha_receive`. Positive-generation announcements are acknowledged with the accepted generation
echoed as top-level `alpha_gen`; publishers must accept acknowledgements with or without
`alpha_gen` and still send packed frames without waiting for an acknowledgement, which keeps OBS
Browser Source and legacy receivers working.

The publisher does **not** re-announce when only the encoder geometry or the effective dimensions
change inside a live transport: `alpha_meta` describes the configuration at the moment of the
announcement and may be stale later in the same connection. A receiver therefore takes the
authoritative size and codec from the SDP and from decoded frames, and treats `alpha_meta` as a
hint for early configuration only. A receiver that ignores `alpha_meta` entirely is correct.

### 5.2 Packed frame layout

- Encoded frame is `2W × H`.
- Left half: straight colour; pixels with `A==0` are forced black.
- Right half: `R=G=B=alpha`, `A=255`.
- Both halves are opaque; aspect padding is opaque black colour with a transparent mask.
- Logical size is at most 1920×1080; dimensions are even.
- Mask is BT.601 limited-range luma: `Y = ((220·m+128)>>8)+16`; 256 alphas occupy 220 codes in
  `[16,235]`, so ±1 code is the arithmetic floor. Never invert the sender shoulder clamp.
- Receiver output is the left `W × H` at straight alpha.
- The Spout sender's active resolution equals the sender client's selected display `W × H` (the left half), not the packed width. For opaque video (SBS off) the received frame is `W × H` and the Spout output is `W × H`; the receiver never doubles height.

## 6. Decode and unpack

- Codecs: H.264, HEVC, AV1. No VP9.
- H.264 first; AV1 second (new dependency-descriptor depacketizer); HEVC third. All three ship in
  0.3.0 unless a major wall is hit.
- libdatachannel provides H.264/H.265 depacketizers and `onTrack`; AV1 uses an in-tree depacketizer (wired directly in `receiver_worker.cpp`; reorder/NACK integration into `ReceiveMediaPipeline` is deferred - §16)
  reader and aggregation-header handling. A NACK/RTX/reorder handler sits in front of the
  depacketizer because the built-in one emits at the marker bit with no gap wait and truncates
  fragmented frames on loss.
- Decode follows the send-side auto pattern: Media Foundation hardware decoder first where a
  **synchronous D3D11-aware** MFT exists (zero-copy into the app's `ID3D11Device`), then FFmpeg
  `d3d11va` on the same device, producing an NV12/P010 array texture. Built-in D3D11-aware MFTs
  that only expose the asynchronous interface are **not driven in 0.3.0** (no async event pump yet),
  so FFmpeg D3D11VA is the practical fallback and is the verified live path. The async MF pump is a
  post-0.3 item. There is no CPU software decode path; if neither hardware backend initializes,
  the card fails with a named error. MF HEVC/AV1 decoders may require Store codec packages; the
  FFmpeg path covers their absence. AV1 hardware decode is available through FFmpeg D3D11VA even
  when the AV1 Video Extension is not installed; the extension only adds the MF AV1 MFT. Only
  D3D11-aware hardware MFTs are accepted; a software MFT is rejected with a named reason. The
  send-side AV1 encoder MFT is a different transform and does not imply an AV1 decoder MFT.
- The receiver stages the FFmpeg headers at build time and loads the DLLs at runtime with
  `LoadLibraryEx` from `<bin>/ffmpeg/bin` (with a `<bin>` fallback), never from `PATH`; it links
  **no** FFmpeg import libraries. `VERSUS_HAS_FFMPEG` is the send-side encoder link, not the
  receiver's (see §16).
- Unpack is one `cs_5_0` dispatch (16×8 groups) into a UAV `B8G8R8A8_UNORM` Spout texture; no
  readback. Input shapes: NV12, P010, BGRA.
- Controls:
  - Split point: default 0.500, range 0.40–0.60.
  - Limited-range expansion: default **ON** (native reads raw limited-range luma; the OBS shader
    defaults OFF because the browser already expanded it).
  - Alpha gain: default 1.0, range 0.0–4.0.
  - Alpha lift: default 0.25, coverage-weighted, range -1.0–1.0.
- No un-premultiply control; output is straight. A compile-time fallback may premultiply if a
  Streamlabs mode requires it, but it is not exposed in 0.3.0.

### 6.1 Receive buffer

- A jitter/reorder buffer absorbs network spikes before depacketize/decode. It is the receive-side
  inverse of send pacing: the sender paces outgoing frames, the receiver waits just long enough to
  avoid late drops without adding avoidable latency.
- Effective value = the per-card override when it is greater than 0, otherwise the global buffer
  setting (`0` in the per-card control means follow Global). The default global floor is 30 ms,
  matching the audio renderer's 30 ms playout cushion by choice; the two settings are independent and
  neither derives from the other.
- Per-card slider plus a global setting; range 0–250 ms. Changing it sends `SetBuffer` to that card's running worker; the worker is not restarted (see §16).
- The minimum stable value is codec and fps dependent and must be measured for H.264, HEVC and AV1
  at 30 and 60 fps, not guessed. 30 ms is the default starting point (matched to the audio cushion),
  and the measured late-drop rate is the signal to raise it; do not add buffer for smoothness beyond
  that. The advanced section shows the configured value; the card line shows `FPS`, `bitrate`, and
  `restarts`, and the active decoder and measured late-drop rate are reported in diagnostics and
  Support Bundles.

## 7. Spout output

- Enable `SPOUT_BUILD_SPOUTDX` from the pinned Spout2 SDK (2.007.017); keep SpoutLibrary for the
  existing capture path.
- `spoutDX::SendTexture(ID3D11Texture2D*, x, y, w, h)` sends the left `W × H` half of the packed
  decode directly.
- Format `B8G8R8A8_UNORM`, never `_SRGB`. Alpha is straight. Spout has no premultiplication field;
  Streamlabs composite mode `Default` consumes straight alpha. Streamlabs 1.22.5 inserts a new
  Spout2 Capture source in `Default` mode (confirmed by the user and by P0-A, which composited the
  SpoutDX probe with transparency and no tuning), so no setup step is needed.
- Sender name `SpoutPut: <label>`, unique per card, stable across reconnect and restart. Release the
  sender on stop; never leave a stale registration.
- Registry writes need medium integrity. Workers must run from a path outside the restricted source
  tree in development; the installed app runs from Program Files.
- Streamlabs sources must pin the explicit sender name; the plugin's "first available sender"
  default is unsafe because enumeration is alphabetical and collisions auto-suffix `_1`. A new
  Spout source starts on "Use first available sender", so manual docs and the helper must always
  pin the name or duplicate sources can bind the same sender.

## 8. Audio

- Per-card WASAPI render: shared mode, event-driven, 48 kHz float stereo with
  `AUTOCONVERTPCM|SRC_DEFAULT_QUALITY`.
- Device is user-selectable per card; default `System default`, persisted per card after choice.
- Volume and mute are implemented as gain in the child. Never use `ISimpleAudioVolume` mute: an OS
  or session mute silences Streamlabs process-loopback capture too.
- Each child owns a visible 1×1 off-screen window (`WS_VISIBLE`, position `-32000,-32000`, no
  `WS_EX_TOOLWINDOW`, no `WS_CHILD`) with a unique class `SpoutPutReceiverAudio_<card>` and a stable
  title. Streamlabs Application Audio Capture lists visible windows; a hidden worker cannot be
  targeted.
- Capture is endpoint-independent, so render to a virtual endpoint for silent monitoring.
- Sync: one QPC clock shared with video timestamps, existing resampler, target absolute A/V offset
  ≤ 40 ms, measured offset exposed in diagnostics.
- Windows process loopback requires build 20348. On older builds, per-stream device routing still
  works; Application Audio Capture is documented as unavailable rather than blocking the feature.

## 9. Capacity and congestion

- Default maximum concurrently active cards: **8**.
- A setting can raise it to **16**; raising it shows a warning. Exceeding measured capacity is the
  user's informed choice.
- Recommended 30 fps sending for large groups.
- One NVDEC measured roughly 8–9 packed 3840×1080p60 AV1 streams and 14–16 H.264; 30 fps raises
  these. Guidance is measured, not contractual.
- Congestion detection **in 0.3.0 is drops-only**: per-interval frame-drop percentage drives the
  `unknown` / `clear` / `decoder-slow` levels and a per-card warning; decode time is not used by
  CongestionMonitor and whole-GPU engine counters are not sampled (see §16). The spec target is Windows GPU engine counters
  (VideoDecode/VideoEncode) plus per-stream decode time and drop rate. Show a per-card and aggregate
  warning; do not block activation. Outside encoder sessions (other apps, Streamlabs itself) reduce
  headroom, so the warning must account for whole-GPU usage, not only our children.

## 10. Error handling and diagnostics

Named failures, surfaced in the card status and log:

- `salt/password mismatch` (no offer within timeout)
- `unsupported codec` (offer lists no H.264/HEVC/AV1)
- `decoder init failed` (Media Foundation and FFmpeg D3D11VA both unavailable)
- `TURN unavailable` (ICE failed, relay required)
- `sender name collision`
- `worker exited unexpectedly` (restart count)
- `audio device lost` (device change)

Diagnostics JSON gains a `receive` array with per-card state, URL (password redacted), codec,
resolution, fps, bitrate, decoder backend (`Media Foundation` or `FFmpeg D3D11VA`), buffer ms, late drops, decode ms,
reconnects, A/V offset, and sender name. `decode_ms` and `av_offset_ms` are JSON `null` until
measured; `reconnects` combines worker-process restarts with in-process viewer reconnect attempts.
The local control API exposes that array plus `receive_stop` and `receive_restart` (`receive_start`
removed).

### 10.1 Logging

Follow the existing spdlog conventions, do not invent a second format.

- The parent keeps `%LOCALAPPDATA%\SpoutPut\logs\spout-put-debug.log` with its rotating sink and
  records worker start, stop, crash and restart with card, pid and log path.
- Each worker writes `%LOCALAPPDATA%\SpoutPut\logs\receiver\card-<i>-<uuid>.log` with the same
  logger level and format, a 4×16 MB rotating sink, and a flush on error.
- Event codes: `receiver.start`, `receiver.signalling.join`, `receiver.offer`, `receiver.track`,
  `receiver.decode.init`, `receiver.first_frame`, `receiver.keyframe_request`,
  `receiver.reconnect`, `receiver.buffer`, `receiver.audio`, `receiver.stop`, `receiver.crash`.
- Every event carries card, redacted URL/stream, codec, decoder backend, resolution, fps, buffer ms,
  error code and sender name where applicable.
- Passwords, TURN credentials and raw full URLs never enter a log. Reuse the existing
  `passwordLogValue` convention and add URL redaction.

### 10.2 Hardware and remote support

- `GET /diagnostics` adds a `hardware` object: GPU vendor/device/driver from DXGI, OS build,
  Media Foundation decoder availability per codec, and FFmpeg decoder availability. A probe failure
  is a named field, not a fatal error.
- `issue_report` and `export_diagnostics` return one JSON containing receive state plus bounded log
  tails (parent and each worker, about 500 lines each). Community testers should only need to send
  that file.
- Local development has NVIDIA hardware only. AMD/Intel validation is remote and log-driven, so the
  backend name, GPU vendor/driver and capability report must be present even when capture never
  starts.
- Document the privacy trade-off: logs contain GPU/driver and network state, not passwords.

## 11. Build and packaging

- New Qt-free target `spout-put-receiver.exe` (receiver + decoder + unpack + SpoutDX + WASAPI).
- SpoutDX enabled; the existing SpoutLibrary target remains.
- FFmpeg link repair: staged headers plus runtime DLL load from
  `<bin>/ffmpeg`.
- Installer: add the worker exe, keep the current installer flow, add a firewall rule for the
  worker if the publisher path needs one.
- Settings under `receive/card/<i>`, DPAPI-protected.

## 12. Testing and acceptance

- P0 spikes, run before product code:
  1. SpoutDX fixture with straight alpha → Streamlabs 1.22.5, record the fresh source's composite
     mode before touching it, verify transparency, verify both straight and premultiplied modes.
  2. In-process FFmpeg D3D11VA decode of one H.264 file via the repaired link.
  3. Real viewer handshake against a packed publisher: ack, receive, withdraw ack, confirm video
     stops.
  4. Media Foundation hardware decode of one H.264, HEVC and AV1 file into a shared D3D11 texture,
     plus the FFmpeg D3D11VA fallback path.
  5. Scene/source auto-configuration: OBS WebSocket and Streamlabs 1.22.5's Third Party Connections
     API are the supported paths; manual setup and the static Lua/external helper remain fallbacks.
- Unit tests: URL parsing (including `+` in passwords), salt suffix stripping, signal parsing and
  decryption, packed frame layout, shader parity vectors (≤1 code colour, 0 alpha), per-card
  override buffer resolution, settings persistence.
- Logging and remote support: worker log path/rotation, URL and credential redaction, diagnostics
  shape, `issue_report` includes worker log tails, hardware probe failure fallback.
- Remote hardware: AMD/Intel testers run the packaged app and return one `issue_report`; verify it
  names the GPU vendor/device/driver and the decoder backend actually chosen.
- Fresh-eyes review: a reviewer who did not implement the feature reviews the whole branch before
  release. Focus is core design, repository conventions and readability; comments must stay simple
  and explain why. Findings are plain language with file:line and a required fix.
- Lint: clang-tidy from the installed Visual Studio LLVM runs on new receiver sources through
  `native-qt/qa/lint-receiver.ps1`. Do not add a repo-wide `.clang-format` or reformat untouched
  files.
- Integration: one card end-to-end with real straight alpha; stop produces no ghost frame;
  killing the worker leaves the parent and other cards alive; auto-restart then `Failed`.
- Audio: `--test-tone`, Streamlabs Application Audio Capture on one child window, two-child
  isolation, 10 s `ffmpeg astats`; mute is in-child.
- Soak: 8 active cards at 1080p30/60, then the 16 setting; record CPU, GPU, VRAM, decode time,
  late drops, A/V drift, and measure the minimum stable buffer per codec at 30/60 fps.
- Packaged end-to-end per `AGENTS.md`: installer build, Streamlabs 1.22.5, real VDO.Ninja stream.
  Lint/unit/smoke alone are not "testing".

## 13. Phases

- **P0** — five spikes above: SpoutDX fixture, FFmpeg decode, viewer handshake, Media Foundation
  decode, scene auto-configuration.
- **P1** — smallest slice: one card, H.264, packed alpha, one Spout sender, Streamlabs, clear-frame
  teardown, kill-worker isolation, plus CLI/local-control receive plumbing.
- **P2** — shader parity, the four alpha controls, buffer tuning and measurement.
- **P3** — per-card audio and sync.
- **P4** — supervisor, settings, diagnostics, logging/hardware report, UI polish; scene
  auto-configuration if P0 supports it.
- **P5** — AV1 depacketizer + hardware decode, HEVC, capacity/congestion measurement.
- **P6** — fresh-eyes code review and lint gate. Blockers become repair tasks and are re-reviewed
  before release.

## 14. Known risks

1. Media Foundation decode may be unavailable or require Store codec packages; FFmpeg D3D11VA is
   the fallback. No CPU decode is offered.
2. Scene/source auto-configuration depends on OBS WebSocket and Streamlabs' Third Party Connections
   API; a different build may reject a call, in which case manual setup and the static Lua/external
   helper remain available.
3. SpoutDX runtime is confirmed by P0-A; build/link integration remains new and may expose issues.
   Fallback is SpoutLibrary readback at a performance cost.
4. FFmpeg in-process linking may hit DLL-loading problems; fallback is an out-of-process decode
   helper, a larger change.
5. AV1 descriptor depacketization is new protocol code; it is the last phase and can slip without
   holding the release.
6. Buffer tuning may expose codec-specific minima; a too-small default means late drops, a
   too-large one means avoidable latency.
7. Windows 20348 floor for Application Audio Capture; virtual-cable fallback documented.
8. Silent signalling failures need a first-frame watchdog and clear status text.
9. Peak capacity is hardware-dependent; guidance must be measured, not promised.

## 15. Deferred

See `docs/receiver-deferred-features.md`: mixdown/monitor bus, preview, premultiplied output, strict
ack gating and `alpha_meta` version negotiation, dual-track/general VP9 alpha, per-stream
transforms, software decode fallback, multi-GPU selection, and adaptive buffer auto-tuning.

## 16. Status against shipped 0.3.0 (reconciled 2026-12-15)

The design above is the target. This table records where the shipped code differs, so a reader does
not act on a capability that is not in the binary. Every row cites the code that decides it.

| Spec claim | Shipped 0.3.0 | Evidence |
| --- | --- | --- |
| In-app scene setup: "No in-app one-click scene mutation in 0.3.0" (§3.5) | Shipped in-app **Automatic Scene Setup** for OBS Studio (WebSocket) and Streamlabs Desktop (Third Party Connections); loopback-only by default with an explicit **Allow non-loopback (LAN) connections to OBS/Streamlabs** opt-in (LAN traffic is unencrypted and the Streamlabs token is sent without TLS); live-tested including Test Connection, Setup in, Setup all, and fit-to-screen (Streamlabs fit requires the receiver live). Low-trust fallbacks are `receiver/obs/setup-receiver-spout.lua` and `receiver/streamlabs-scene-helper.ps1` (loopback only, default scene `Spout Put Receiver`). | `native-qt/src/receiver/scene_setup_client.cpp`; `native-qt/src/ui/settings_tab.cpp`; `receiver/obs/setup-receiver-spout.lua` |
| Alpha lift default 0.0 (§6) | Default is 0.25 (range -1.0–1.0), coverage-weighted, to compensate for Warudo default/encoding alpha loss. | `native-qt/include/versus/receiver/receive_settings.h` (`kDefaultAlphaLift = 0.25`) |
| `--receive <url>` repeatable (§ "CLI", line 78) | One link, one card. A second `--receive` is rejected with an error and exit code 2. | `native-qt/src/main.cpp`; `--receive-label`, `--receive-spout-name`, `--receive-audio-device`, `--receive-buffer-ms` are single-valued too |
| Local control `receive_start` (§3.4) | Removed: a running receive session cannot add a card. The card is created by launching with `--receive` or in the GUI Receive tab; `receive_stop` and `receive_restart` act on it. | `docs/local-control-api.md`; `native-qt/src/control/local_control_server.cpp` |
| Receive tab offers "Copy setup steps" (line 92) | Not shipped. The tab has no such action; setup steps live only in the docs. | no match for a "Copy setup steps" action in `native-qt/src/ui` |
| Global buffer slider; changing it restarts that card's media handler (lines 250-252) | Per-card slider and global setting exist; effective value is the per-card override when greater than 0, otherwise the global setting (`0` in the per-card control means follow Global), clamped to 0-250 ms; a change is sent to the running worker as `SetBuffer`, the worker is not restarted. | `native-qt/src/receiver/receive_settings.cpp` (`effectiveBufferMs`); `native-qt/include/versus/receiver/receive_settings.h:21-23,63-70` |
| FFmpeg link repair: import libs and `VERSUS_HAS_FFMPEG` for the receiver (lines 232-233, 357-358) | The receiver links **no** FFmpeg import libraries: it stages the headers at build time and loads the DLLs at runtime with `LoadLibraryEx` from `<bin>/ffmpeg/bin`. `VERSUS_HAS_FFMPEG` is the *send-side* encoder link, not the receiver's. | `native-qt/cmake/receiver/decoder.cmake:1-28`; `native-qt/src/video/video_encoder.cpp:37` |
| AV1 descriptor depacketizer inside the worker pipeline (lines 111, 217-218) | `Av1Depacketizer` is wired directly into `receiver_worker.cpp` (`Av1AccessUnitSource`) for 0.3.0; only routing AV1 through `ReceiveMediaPipeline`'s reorder/NACK buffer remains deferred. | `native-qt/cmake/receiver/av1.cmake`; `native-qt/src/receiver/receiver_worker.cpp` (`Av1AccessUnitSource`); `native-qt/src/receiver/receive_media_pipeline.cpp` (`codecSupported`) |
| CongestionMonitor uses Windows GPU engine counters and drives a per-card plus aggregate UI warning (lines 302-305) | Drops-only: per-interval frame-drop percentage drives `congestion.level` (`unknown` / `clear` / `decoder-slow`), `reason`, and `advice`; the judgement does not use decode time, whole-GPU engine counters are not sampled, and there is no aggregate warning. | `native-qt/src/main.cpp`; `native-qt/src/receiver/congestion_monitor.cpp` |
| Card stats beyond `decode_ms` (line 49) | Shipped `WorkerStats` carries `fps`, `bitrate_kbps`, `frames_decoded`, `frames_dropped`, `audio_level_rms`, `buffer_ms`, `decode_ms`, and `av_offset_ms`; the supervisor adds `reconnects`, `log_path`, and `last_error`. `decode_ms` is the measured time inside the decoder's `decode()`/`take()` calls for the most recently processed access unit; `av_offset_ms` is the audio renderer's measured A/V offset (media position minus played position and stream latency; positive means audio is late). Both are JSON `null` until measured and preserve a measured `0`. `reconnects` counts worker-process restarts plus in-process viewer-session reconnect attempts, accumulated across worker processes and saturating at `INT_MAX`. | `native-qt/include/versus/receiver/worker_protocol.h`; `native-qt/include/versus/receiver/receiver_diagnostics.h`; `native-qt/src/receiver/receiver_supervisor.cpp`; `native-qt/src/receiver/receiver_diagnostics.cpp`; `docs/local-control-api.md` |

Unshipped rows are tracked with the other not-in-0.3.0 items in
`docs/receiver-deferred-features.md`; when one lands, delete its row here.
