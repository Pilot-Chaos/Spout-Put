# Local Control API

Spout Put can expose an opt-in loopback HTTP JSON API for same-user automation, local LLM agents, and issue collection tools.

The server is disabled by default. When enabled, it binds only to `127.0.0.1`, writes a discovery file, and requires a bearer token for every endpoint except `/health`.

Each connection handles one HTTP/1.0 or HTTP/1.1 request and closes afterward. Connections have a 10-second absolute deadline, including incomplete requests and slow readers; at most 32 are active. Requests are limited to 1 MiB including headers, with a separate 16 KiB header limit. `Transfer-Encoding` and duplicate framing/authentication headers (`Content-Length`, `Authorization`, `X-Game-Capture-Token`, `Host`) are rejected. Use a fixed `Content-Length` for JSON bodies, measured in UTF-8 bytes. Normal fragmented requests are supported.

## Enable

Command-line flags:

```powershell
spout-put.exe --local-control
spout-put.exe --local-control-port=47631 --local-control-token=my-token
spout-put.exe --local-control-discovery=C:\Temp\spout-put-control.json
```

Environment variables (upstream `GAME_CAPTURE_*` names are retained for compatibility):

```powershell
$env:GAME_CAPTURE_LOCAL_CONTROL = "1"
$env:GAME_CAPTURE_LOCAL_CONTROL_PORT = "47631"
$env:GAME_CAPTURE_LOCAL_CONTROL_TOKEN = "my-token"
$env:GAME_CAPTURE_LOCAL_CONTROL_DISCOVERY = "C:\Temp\spout-put-control.json"
```

If no token is supplied, the app generates one. If no port is supplied, the OS chooses a free loopback port.

A valid `--local-control-port` overrides `GAME_CAPTURE_LOCAL_CONTROL_PORT`, including `--local-control-port=0`, which explicitly requests an OS-assigned port.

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
$headers = @{ Authorization = "Bearer $($control.token)" }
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
- `POST /commands`

`/logs/recent` defaults to the latest 250 lines. Only the `lines` query parameter changes that limit; unrelated query parameters are ignored. Numeric limits are clamped to 1–2000.

Audio-input source objects include `sampleRate`, `channels`, `bitsPerSample`, `validBitsPerSample`, `floatingPoint`, and `isDefault` alongside the device `id` and `name`.

Authentication header:

```text
Authorization: Bearer <token>
```

`X-Game-Capture-Token: <token>` is also accepted for simple local clients (retained for compatibility alongside the `game-capture-local-control-v1`, `game-capture-diagnostics-v1`, `game-capture-issue-report-v1`, and `game-capture-crash-report-v1` JSON schema identifiers).

Requests must use fixed-length bodies (`Content-Length`); transfer encoding is not supported. Invalid or duplicate lengths and requests exceeding 1 MiB including headers receive HTTP 400. Diagnostics exports return success only after the file has been committed; failed replacements preserve the previous report.

## Diagnostics Source Health and Pipeline Fields

`GET /diagnostics` returns top-level `app`, `room_quality`, `source`, `signaling`, `peer_operation_executor`, `video`, `audio`, and `metrics` objects (plus `schema`, `version`, and `generated_steady_ms`).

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

This command returns `accepted_peer_count`. Recovery is asynchronous; inspect subsequent diagnostics and receiver playback. HTTP 409 means no active peers were accepted for refresh.

## Local LLM Usage

A local agent should:

1. Launch the compiled app with `--local-control` or check for the discovery file.
2. Read `control.json`.
3. Call `/schema` to learn the supported contract.
4. Call `/diagnostics`, `/logs/recent`, and source endpoints before deciding what to do.
5. Use `issue_report` when asking a user or developer for help, because it captures app state and recent logs in one file.
6. Use `stop` or `quit` only when the user explicitly asks or the workflow clearly owns the app process.

This HTTP API intentionally does not start or reconfigure a live stream. The optional [MCP bridge](ai-control.md) supplies structured launch settings through the existing command-line startup workflow, plus status, monitoring, source discovery, reports, and lifecycle controls. To change launch settings, quit the bridge-owned instance and launch again.
