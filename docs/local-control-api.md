# Local Control API (Spout Put)

> **Compatibility note.** This API was introduced under the upstream Game Capture name. Every
> credential, environment variable and schema id is now documented with its Spout Put spelling;
> the pre-rename names (X-Game-Capture-Token, GAME_CAPTURE_LOCAL_CONTROL*, and responses from a
> build older than the rename) are still accepted and still work, so existing scripts keep running.
> New scripts should use the Spout Put names.

Spout Put can expose an opt-in loopback HTTP JSON API for same-user automation, local LLM agents, and issue collection tools.

The server is disabled by default. When enabled, it binds only to `127.0.0.1`, writes a discovery file, and requires a bearer token for every endpoint except `/health`.

Each connection handles one HTTP/1.0 or HTTP/1.1 request and closes afterward. Connections have a 10-second absolute deadline, including incomplete requests and slow readers; at most 32 are active. Requests are limited to 1 MiB including headers, with a separate 16 KiB header limit. `Transfer-Encoding` and duplicate framing/authentication headers (`Content-Length`, `Authorization`, `X-Spout-Put-Token` (legacy `X-Game-Capture-Token` is still accepted), `Host`) are rejected. Use a fixed `Content-Length` for JSON bodies, measured in UTF-8 bytes. Normal fragmented requests are supported.

## Enable

Command-line flags:

```powershell
spout-put.exe --local-control
spout-put.exe --local-control-port=47631 --local-control-token=my-token
spout-put.exe --local-control-discovery=C:\Temp\spout-put-control.json
```

Environment variables. `SPOUT_PUT_LOCAL_CONTROL*` are the names to use; the upstream `GAME_CAPTURE_LOCAL_CONTROL*` names are still read as compatibility aliases (the Spout Put name wins when both are set):

```powershell
$env:SPOUT_PUT_LOCAL_CONTROL = "1"
$env:SPOUT_PUT_LOCAL_CONTROL_PORT = "47631"
$env:SPOUT_PUT_LOCAL_CONTROL_TOKEN = "my-token"
$env:SPOUT_PUT_LOCAL_CONTROL_DISCOVERY = "C:\Temp\spout-put-control.json"
```

If no token is supplied, the app generates one. If no port is supplied, the OS chooses a free loopback port.

A valid `--local-control-port` overrides `SPOUT_PUT_LOCAL_CONTROL_PORT`, including `--local-control-port=0`, which explicitly requests an OS-assigned port.

Default discovery path:

```text
%LOCALAPPDATA%\SpoutPut\control.json
```

Default report path:

```text
%LOCALAPPDATA%\SpoutPut\reports
```

Crash reports:

```text
%LOCALAPPDATA%\SpoutPut\crashes
```

Crash reports are best-effort Windows artifacts written after hard crashes. They include a small `.json` summary and a `.dmp` minidump when dump writing succeeds.

## Discovery

If instances share a discovery path, the latest successful writer is discoverable. Closing an older instance preserves the newer instance's discovery file. Use a different `--local-control-discovery` path for each instance when automating multiple publishers. Closing the latest instance does not restore an older entry.

Each concurrently running publisher has its own log under `%LOCALAPPDATA%\SpoutPut\logs`. The first publisher uses `spout-put-debug.log`; additional publishers use a UUID suffix. Read the `path` returned by `/logs/recent` to locate that instance's log. Its issue reports and crash reports reference the same log. A launch rolls the previous log of that name aside to `spout-put-debug.1.log` (then `.2`, `.3`, `.4`), keeping the four most recent files of up to 512 MB each, so the log of an earlier run is still on disk.

Read the discovery file to find the current port, base URL, token, and supported endpoints:

```powershell
$control = Get-Content "$env:LOCALAPPDATA\SpoutPut\control.json" | ConvertFrom-Json
$headers = @{ "X-Spout-Put-Token" = $control.token }
Invoke-RestMethod "$($control.base_url)/health"
Invoke-RestMethod "$($control.base_url)/schema" -Headers $headers
```

## Endpoints

Unauthenticated:

- `GET /health`

Authenticated:

- `GET /schema`
- `GET /diagnostics`
- `GET /sources/windows`
- `GET /sources/cameras`
- `GET /sources/spout`
- `GET /sources/audio-inputs`
- `GET /logs/recent?lines=250`
- `GET /receive`
- `POST /commands`

`/logs/recent` defaults to the latest 250 lines. Only the `lines` query parameter changes that limit; unrelated query parameters are ignored. Numeric limits are clamped to 1–2000.

Audio-input source objects include `sampleRate`, `channels`, `bitsPerSample`, `validBitsPerSample`, `floatingPoint`, and `isDefault` alongside the device `id` and `name`.

Authentication header:

```text
X-Spout-Put-Token: <token>
```

`Authorization: Bearer <token>` is accepted as well for simple local clients. The pre-rename
`X-Game-Capture-Token` header and the old `game-capture-*-v1` schema identifiers still work.

Requests must use fixed-length bodies (`Content-Length`); transfer encoding is not supported. Invalid or duplicate lengths and requests exceeding 1 MiB including headers receive HTTP 400. Diagnostics exports return success only after the file has been committed; failed replacements preserve the previous report.

## Diagnostics Source Health and Pipeline Fields

`GET /diagnostics` top-level keys depend on the mode. A GUI session returns the sender diagnostics document plus `senders`; a headless sender (`--headless`) returns that sender document without `senders`; a headless `--receive` run returns only `ok`, `schema`, `hardware`, and `receive`. The sender document carries `schema`, `version`, `generated_steady_ms`, `hardware`, `receive`, and the `app`, `room_quality`, `source`, `signaling`, `peer_operation_executor`, `video`, `audio`, `metrics`, `system`, and `peer_counts` objects.

`source` provides quick capture-source checks:

- `mode`, `source_id`, `has_frame`, `bgra`, `width`, `height`
- `alpha_detected`, `green_background_likely`, `large_source`
- `transparent_ratio`, `translucent_ratio`, `opaque_ratio`, `green_ratio`, `color_content_ratio`
- `resize_count`, `sampled_frames`

Local tools should show these as plain status, for example: transparency detected, green background detected, large source may lower FPS, or sender resized during capture.

`metrics` also reports send pacing:

- `send_pacing_enabled` is the operator's request; `send_pacing_active` is whether any peer transport is really paced. They differ on VP9, which is never paced, so enabled-but-inactive is the expected reading there and not a fault.
- `pacer_queued_bytes` is the depth of the send queues at the moment of the snapshot, summed over the pacing peers and including both the video and the alpha queue.
- `pacer_overflow_packets` counts packets released unpaced because the queue reached its latency bound, and `pacer_send_failures` counts failed send attempts rather than failed send calls, so it is not comparable with `video_send_failures`. Unlike `pacer_queued_bytes`, which is a depth, these two are cumulative counters.
- `send_pacing_kbps` is the rate a pacer is actually running at, read from the pacer itself, summed over the live pacing peers; it is `0` when nothing is paced. It is deliberately not the configured rate: a change that stopped handing the configured rate to the pacers would leave the intent looking correct while paced traffic ran at another rate.
- `pacer_max_queue_ms` is the latency bound a pacer is actually running at, in milliseconds of the configured rate, read from the pacer itself and the largest in effect across the live pacing peers; `0` when nothing is paced. It is the operator's queue-bound setting as applied, and it is deliberately not the stored setting: the two can differ after a codec change, and only the pacer knows which bound it is trimming to. Raising it smooths bursts the default releases unpaced, and holds every packet longer by that much.
- The two cumulative pacer counters (`pacer_overflow_packets`, `pacer_send_failures`) are for one transport generation and reset when a peer renegotiates. They are also a sum over the peers that are live at the snapshot, so they fall when a peer leaves, not only when one renegotiates.

`video` includes SBS alpha packing, zero-copy/encoder status, FFmpeg probe, and legacy alpha fields:

- SBS alpha & geometry: `alpha_packing`, `encode_width`, `packed_alpha_shoulder_clamp`, `packed_alpha_shoulder_clamp_effective`, `alpha_source_premultiplied` (`true`, `false`, or `null` until the first packed frame is classified)
- Configured vs active video settings: `configured_width`, `configured_height`, `configured_fps`, `configured_bitrate_kbps`, `bitrate_effective_kbps` (the post-1.5x packed auto-scale bitrate passed to the encoder), `configured_codec`, `active_codec`, `requested_encoder`, `active_encoder`, `active_encoder_category`, `encoder_fallback_reason`, `encoder_input_format`, `hardware_encoder`, `zero_copy_active`
- Bundled/override FFmpeg probe: `ffmpeg_resolved`, `ffmpeg_resolved_path`, `ffmpeg_configured_path`, `ffmpeg_version`, `ffmpeg_configuration`, `ffmpeg_has_libvpx_vp9`, `ffmpeg_is_bundled`, `ffmpeg_is_user_override`, `ffmpeg_gpl_enabled`, `ffmpeg_nonfree_enabled`, `ffmpeg_probe_error`
- Legacy VP9/chroma alpha & failure counters: `alpha_enabled`, `alpha_background_mode`, `alpha_background_color_rgb`, `encode_timeouts`, `encode_hard_failures`, `alpha_packets_sent`, `alpha_encode_failures`, `alpha_encode_timeouts`, `alpha_send_failures`, `alpha_frames_queued`, `alpha_frames_dropped`

FFmpeg metadata describes the last completed probe for the active configuration. Diagnostics never launch FFmpeg or wait for a running probe. If no completed result is available, `ffmpeg_probe_error` says so; capability flags in that state are unknown rather than evidence that an encoder is missing.

## Commands

Stop capture and streaming without closing the app:

```powershell
Invoke-RestMethod "$($control.base_url)/commands" -Headers $headers -Method Post `
  -ContentType "application/json" -Body '{"command":"stop"}'
```

Stop capture and streaming, then quit the app:

```powershell
Invoke-RestMethod "$($control.base_url)/commands" -Headers $headers -Method Post `
  -ContentType "application/json" -Body '{"command":"quit"}'
```

Export diagnostics:

```powershell
Invoke-RestMethod "$($control.base_url)/commands" -Headers $headers -Method Post `
  -ContentType "application/json" -Body '{"command":"export_diagnostics"}'
```

When omitting `path`, the server creates a timestamped `diagnostics-<timestamp>-<uuid>.json` file inside `%LOCALAPPDATA%\SpoutPut\reports`. You may also pass an explicit `"path":"my-report.json"`, which must be a plain `.json` filename with no path separators or `..` (invalid paths return HTTP 400). An explicit filename overwrites that file inside the reports directory.

Create an issue report with current diagnostics and recent log lines:

```powershell
Invoke-RestMethod "$($control.base_url)/commands" -Headers $headers -Method Post `
  -ContentType "application/json" -Body '{"command":"issue_report","notes":"Spout sender disappeared after resize"}'
```

Automatically named diagnostics exports and issue reports include a timestamp and UUID so rapid requests retain separate files. Use the returned `path` to locate each report.

Request a transport rebuild for active peers while retaining their logical sessions:

```powershell
Invoke-RestMethod "$($control.base_url)/commands" -Headers $headers -Method Post `
  -ContentType "application/json" -Body '{"command":"refresh_peer_transports"}'
```

This command returns `accepted_peer_count` and `ok`. Recovery is asynchronous; inspect subsequent diagnostics and receiver playback. In a GUI session `accepted_peer_count` is the number of open Send tabs (the refresh is broadcast to running sender workers and no peer confirms it), so it can be non-zero with no active peer; in a headless sender run it is the number of active peers accepted for refresh. HTTP 409 (with `ok: false`) means that count is `0`.

## Receive control

Receive control is wired for the headless receive run only:

```powershell
spout-put.exe --receive "https://vdo.ninja/?view=abc123" --receive-label "Guest" --local-control
```

In that mode the same supervisor that runs the receiver answers the API, so a script can read the
card and stop or restart it without a window. The card itself is created at launch with `--receive`
(or in the GUI Receive tab); a running session does not add cards, so there is no `receive_start`
command. In a normal GUI session the receive providers are not installed, so `GET /receive` and the
`receive_*` commands return HTTP 503 (`Receive runtime is not available in this mode`). The
diagnostics `receive` array (see below) is present in both modes.

### `GET /receive`

```json
{
  "ok": true,
  "schema": "spout-put-receive-v1",
  "cards": [
    {
      "card": 0,
      "index": 0,
      "label": "Guest",
      "state": "live",
      "detail": "",
      "spout_name": "SpoutPut: Guest",
      "audio_device": "",
      "buffer_ms": 60,
      "auto_start": false,
      "redacted_url": "https://vdo.ninja/?view=abc123&password=***",
      "congestion": { "level": "clear", "reason": "", "advice": "" }
    }
  ]
}
```

- `state` is one of `stopped`, `starting`, `live`, `reconnecting`, `failed`; `detail` carries the
  failure reason a card would show (for example `salt/password mismatch`). The same states and the
  card field list (`card`, `index`, `label`, `state`, `detail`, `spout_name`, `audio_device`,
  `buffer_ms`, `redacted_url`, `auto_start`, `congestion`) are published as `receive_schema` in
  `/schema` and in the discovery file.
- `congestion.level` is one of `unknown`, `clear`, `decoder-slow`. `reason` and `advice` are
  human-readable and empty for `unknown` and `clear`. In 0.3.0 the judgement is drops-only: it uses
  the per-interval frame-drop percentage, reports `decoder-slow` when drops cross the threshold, and
  does not measure decode time or whole-GPU engine counters. A `clear` level is not a claim about
  other applications.
- `redacted_url` masks password-family parameters as `***` and drops any userinfo.
- The snapshot omits the stats. Per-card `reconnects`, `fps`, `bitrate_kbps`, `buffer_ms`,
  `log_path`, and `last_error` live in the diagnostics `receive` array (base keys; see Receiver
  diagnostics). In a headless `--receive` run the single `receive[]` object also carries the
  `/receive` snapshot fields plus the headless-only `frames_decoded`, `frames_dropped`, and
  `restarts` overlays; a GUI session has no `/receive` snapshot and its `receive[]` entries carry
  only the base keys.

### Receive commands

`receive_stop` and `receive_restart` act on the card the headless run already created. The card is
created when the process starts with `--receive`; there is no `receive_start` command, because a
running session cannot add a card. Send only `card`; no `url` is read for either command.

```powershell
# Stop the running card
Invoke-RestMethod "$($control.base_url)/commands" -Headers $headers -Method Post `
  -ContentType "application/json" -Body '{"command":"receive_stop"}'

# Restart the card with the link it already has
Invoke-RestMethod "$($control.base_url)/commands" -Headers $headers -Method Post `
  -ContentType "application/json" -Body '{"command":"receive_restart","card":0}'
```

Success returns the command and the card it applied to:

```json
{ "ok": true, "command": "receive_restart", "card": 0 }
```

`card` is optional and defaults to `0`, the only card a headless run creates. It must be a JSON
number; a non-number is refused rather than read as `0`.

### Receive errors

| Status | Body `error` | Cause |
| --- | --- | --- |
| 401 | `Missing or invalid local control token` | Missing or wrong `X-Spout-Put-Token` / `Authorization: Bearer` |
| 400 | `Expected JSON object command body` | Body is not a JSON object |
| 400 | `receive card must be a number` | `card` was present but not a JSON number |
| 400 | `receive card must be zero or greater` | Negative, or not an integer |
| 400 | `receive card <n> does not exist` | `receive_stop`/`receive_restart` for a card this run does not have |
| 400 | `Unknown command` | A `POST /commands` action not in the schema (for example the removed `receive_start`) |
| 503 | `Receive runtime is not available in this mode` | GUI session, or a headless run without `--receive` |

Stopping the card in headless mode ends the process with exit code `0` once the supervisor reports
`stopped`; a worker that reports `failed` exits with code `4` instead, so a script can tell a
requested stop from a failed one.

## Local LLM Usage

A local agent should:

1. Launch the compiled app with `--local-control` or check for the discovery file.
2. Read `control.json`.
3. Call `/schema` to learn the supported contract.
4. Call `/diagnostics`, `/logs/recent`, and source endpoints before deciding what to do.
5. Use `issue_report` when asking a user or developer for help, because it captures app state and recent logs in one file.
6. Use `stop` or `quit` only when the user explicitly asks or the workflow clearly owns the app process.

This HTTP API intentionally does not start or reconfigure a live stream. The optional [MCP bridge](ai-control.md) supplies structured launch settings through the existing command-line startup workflow, plus status, monitoring, source discovery, reports, and lifecycle controls. To change launch settings, quit the bridge-owned instance and launch again.

## Receiver diagnostics

The diagnostics document now carries two additive receiver blocks; the schema identifier stays
`spout-put-diagnostics-v1`.

`hardware` is always present:

- `gpu.vendor`, `gpu.device`, `gpu.driver` — the first DXGI adapter and the driver version its
  user-mode driver reports.
- `os.version`, `os.build` — the runtime OS version, not the compatibility-shimmed one.
- `mf_decoders.h264|hevc|av1` — how many Media Foundation decoder MFTs this machine can instantiate
  for that codec. `0` means the codec package is not installed; `-1` means the probe did not answer.
- `mf_decoder_kinds.h264|hevc|av1` — `{hardware, software}` counts of those Media Foundation decoder
  MFTs: D3D11-aware MFTs are `hardware`, the rest are `software`. Each is `-1` when the probe did not
  answer.
- `ffmpeg.present` and `ffmpeg.h264|hevc|av1` — whether the bundled FFmpeg DLLs are next to the
  executable. This is a file check, not a decode test, hence `ffmpeg.source: "dll-presence"`.
- `error` — empty when the probe completed, otherwise the named failure. A probe failure never
  removes the block or fails the request.

`receive` is an array with one object per configured card, in any state (`stopped`, `starting`,
`live`, `reconnecting`, `failed`): the 20 base keys are `card`, `state`, `pid`, `log_path`, `url`
(redacted), `sender_name`, `codec`, `decoder_backend`, `coded_width`, `coded_height`,
`display_width`, `display_height`, `fps`, `bitrate_kbps`, `buffer_ms`, `late_drops`, `decode_ms`,
`av_offset_ms`, `reconnects`, and `last_error`. Every base key is always present; unknown values
are zero or empty, except `decode_ms` and `av_offset_ms`, which are JSON `null` until measured.
`decoder_backend` is `Media Foundation` or `FFmpeg D3D11VA`. A headless `--receive` run adds
headless-only overlays to its single card object: the `/receive` snapshot fields (`card`, `index`,
`label`, `state`, `detail`, `spout_name`, `audio_device`, `buffer_ms`, `auto_start`, `redacted_url`,
`congestion`) plus `restarts`, `frames_decoded`, and `frames_dropped`. The `congestion`,
`frames_decoded`, `frames_dropped`, and `restarts` keys do not appear in a GUI session's `receive[]`.
`decode_ms` is the measured time spent in the decoder's `decode()`/`take()` calls for the most
recently processed access unit, in milliseconds; a measured `0.0` is preserved. `av_offset_ms` is the
audio renderer's measured A/V offset in milliseconds, computed as media position minus the played
position and stream latency; positive means audio is late. It is `null` when no renderer clock has
measured an offset, and a measured `0` is preserved. `reconnects` counts worker-process restarts plus
in-process viewer-session reconnect attempts for the card, accumulated across worker processes since
the run began, and saturates at `INT_MAX` (2147483647). `url` is the redacted form: password-family
parameters are `***` and any userinfo is dropped.

`export_diagnostics` writes the support bundle: the diagnostics document itself plus a `logs` object
with `parent_path`, `parent` (bounded tail of the parent log, default 500 lines), `receivers` (one
`{card, path, lines}` entry per card named in `receive[].log_path`), and `senders` (one
`{slot, path, lines}` entry per sender log named in the diagnostics `senders` array). One file is
enough for a remote tester to send back. A log that cannot be read yields an empty tail and an
`error` string on that entry; the rest of the bundle is unaffected. Tails are split on `\n` with the
Windows carriage return removed, so a JSON line never ends in `\r`.

`issue_report` writes `spout-put-issue-report-v1` with the same content, split so nothing is
duplicated:

- `log_path`, `log_tail` — the parent log and its bounded tail.
- `diagnostics` — the diagnostics document, called at most once (the provider is invoked only when one
  is installed, and its bytes serve both fields).
- `receiver_logs` — the per-card `{card, path, lines}` entries only; the parent tail is not repeated
  here.
- `sender_logs` — the per-sender `{slot, path, lines}` entries from the bundle's `logs.senders`, kept
  so a receive-issue report still carries send-side logs.

There is no `support` key: an earlier build nested the whole bundle under it and repeated both the
diagnostics document and the parent tail.

Per-worker logs live under `%LOCALAPPDATA%\SpoutPut\logs\receiver\card-<i>-<uuid>.log`, rotating
4 x 16 MB, with the same event codes the parent records: `receiver.start`, `receiver.signalling.join`,
`receiver.offer`, `receiver.track`, `receiver.decode.init`, `receiver.first_frame`,
`receiver.keyframe_request`, `receiver.reconnect`, `receiver.buffer`, `receiver.audio`,
`receiver.stop`, `receiver.crash`.
