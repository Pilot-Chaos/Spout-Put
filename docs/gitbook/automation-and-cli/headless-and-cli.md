---
description: "Run Spout Put unattended from PowerShell or scripts using --headless (sender) or --receive (receiver), probe codecs with --codec-probe, configure external outputs, and automate via the Local Control JSON API."
---

# Headless & CLI Operations

Spout Put (`spout-put.exe`) can run completely unattended from PowerShell, batch scripts, Stream Deck actions, or local automation tools without opening the desktop UI. Use `--headless` to start a sender stream, `--receive` to run an out-of-process hardware Spout2 receiver, `--codec-probe` to query GPU encode/decode support as JSON, or `--local-control` to expose an authenticated loopback JSON API alongside GUI, headless, or receive mode.

---

## 1. Quick Start: Headless Recipes

All examples assume `spout-put.exe` is in your `PATH` or called via its full install path (for example `"C:\Program Files\Spout Put\spout-put.exe"`).

{% tabs %}
{% tab title="Transparent Avatar (SBS + AV1)" %}

Publishes a Spout2 avatar sender (`VTubeStudioSpout`) with Side-by-Side horizontal alpha packing over AV1 for 1 hour (`3600000` ms):

```powershell
& "C:\Program Files\Spout Put\spout-put.exe" `
  --headless `
  --source=spout `
  --spout-sender="VTubeStudioSpout" `
  --stream="MyUniqueAvatarID" `
  --password="MyCollabPassword" `
  --video-encoder=auto `
  --video-codec=av1 `
  --alpha-packing=side-by-side-horizontal `
  --resolution=1920x1080 `
  --fps=30 `
  --bitrate-kbps=6000 `
  --duration-ms=3600000
```

{% endtab %}

{% tab title="Window / Game Share" %}

Publishes an un-minimized drawing app or game window with isolated per-app audio and `Alpha Packing` turned off:

```powershell
& "C:\Program Files\Spout Put\spout-put.exe" `
  --headless `
  --source=window `
  --window="Clip Studio Paint" `
  --audio-source=selected-window `
  --stream="MyArtCanvasID" `
  --password="MyCollabPassword" `
  --video-encoder=auto `
  --video-codec=h264 `
  --alpha-packing=none `
  --resolution=1920x1080 `
  --fps=30 `
  --bitrate-kbps=4000 `
  --duration-ms=3600000
```

{% endtab %}

{% tab title="External Outputs (WHIP / SRT)" %}

External output protocols (`whip`, `srt`, `rtmp`, `rtsp`, `rtsp-udp`, `udp`, `rist`) require `--headless` when configured from the command line:

```powershell
# WHIP (H.264 + Opus)
& "C:\Program Files\Spout Put\spout-put.exe" `
  --headless --source=window --window="OBS" `
  --output=whip --output-url="https://server.example/live/whip" --output-token="TOKEN" `
  --resolution=1920x1080 --fps=60 --bitrate-kbps=6000 --duration-ms=3600000

# SRT Caller (H.264 + AAC in MPEG-TS)
& "C:\Program Files\Spout Put\spout-put.exe" `
  --headless --source=spout --spout-sender="Warudo Camera 1" `
  --alpha-packing=none `
  --output=srt --output-url="srt://server.example:8890" `
  --srt-stream-id="publish:my-stream" --srt-latency-ms=200 --aac-bitrate-kbps=192 `
  --duration-ms=3600000
```

{% endtab %}

{% tab title="Headless Receiver (--receive)" %}

Receives one VDO.Ninja viewer link into a named Spout2 sender (`SpoutPut: CoHost1`) with a 30 ms playout buffer and Local Control API enabled:

```powershell
& "C:\Program Files\Spout Put\spout-put.exe" `
  --receive="https://vdo.ninja/?view=MyUniqueAvatarID&password=MyCollabPassword" `
  --receive-label="CoHost1" `
  --receive-spout-name="SpoutPut: CoHost1" `
  --receive-buffer-ms=30 `
  --local-control
```

{% endtab %}

{% tab title="Multi-Instance + Local Control" %}

Run two concurrent instances (avatar + game window) with isolated discovery files so automation scripts can monitor each independently:

```powershell
# Instance 1: Transparent Avatar
Start-Process "C:\Program Files\Spout Put\spout-put.exe" -ArgumentList @(
  "--headless", "--source=spout", "--spout-sender=VTubeStudioSpout",
  "--stream=Runner1Avatar", "--password=Secret",
  "--alpha-packing=sbs", "--video-codec=av1",
  "--resolution=1920x1080", "--fps=30", "--bitrate-kbps=6000",
  "--duration-ms=14400000",
  "--local-control", "--local-control-discovery=C:\Temp\spout-avatar.json"
)

# Instance 2: Game Window
Start-Process "C:\Program Files\Spout Put\spout-put.exe" -ArgumentList @(
  "--headless", "--source=window", "--window=SpeedrunGame",
  "--audio-source=selected-window",
  "--stream=Runner1Game", "--password=Secret",
  "--alpha-packing=none", "--video-codec=h264",
  "--resolution=1920x1080", "--fps=60", "--bitrate-kbps=6000",
  "--duration-ms=14400000",
  "--local-control", "--local-control-discovery=C:\Temp\spout-game.json"
)
```

{% endtab %}
{% endtabs %}

---

## 2. How `--headless` Mode Works & Exit Codes

When `--headless` is passed, Spout Put skips the GUI window, logs to both `%LOCALAPPDATA%\SpoutPut\logs\spout-put-debug.log` and `stdout`, waits 1 second for device enumeration, starts capture + streaming, and shuts down after `--duration-ms`.

{% hint style="warning" %}
**Mind `--duration-ms` and `--stream` defaults!**
* `--duration-ms` defaults to **`120000` (2 minutes)** if omitted—always pass a longer duration (e.g. `3600000` for 1 hour or `14400000` for 4 hours) for real broadcasts.
* `--stream` defaults to `steve123` if omitted—always set a unique `--stream=<yourID>` and `--password=<pw>`.
* If you pass no `--window`, `--camera`, or `--spout-sender` filter, headless mode auto-selects the **first** available source of that type. Always specify a filter in production scripts.
{% endhint %}

| Exit Code | Meaning | Common Causes |
| --- | --- | --- |
| **`0`** | Clean exit | `--duration-ms` timer completed or `/commands` `quit` succeeded. |
| **`2`** | Invalid CLI arguments or missing target source | Bad flag range, invalid protocol combo (e.g. PCM/RED/non-H.264 with external output), or no source matched `--window` / `--camera` / `--spout-sender`. |
| **`3`** | Runtime or startup failure | Capture failed to start, `goLive` failed, fatal runtime error, or external output (`WHIP` auth/negotiation) errored. |
| **`4`** | Headless `--receive` worker failure | The receive card reached `Failed` (for example salt/password mismatch, unsupported codec, or decoder init failed). |

---

## 3. Complete CLI Reference

### Core, Source & Room Flags

| Flag | Values / Default | Notes |
| --- | --- | --- |
| `--headless` | Flag *(off)* | Run without GUI, stream automatically, and log to stdout + file. |
| `--duration-ms=<ms>` | Integer ≥ `1000` *(default `120000`)* | Auto-exit timer for headless runs. |
| `--source=<mode>` | `window` \| `camera` \| `spout` *(default `window`)* | Aliases: `game`/`app`, `webcam`/`video-input`, `spout2`. |
| `--window=<filter>` | Substring / window match | Also reads `GAME_CAPTURE_WINDOW_FILTER` env var. |
| `--spout-sender=<filter>` | Substring / sender match | Also reads `GAME_CAPTURE_SPOUT_SENDER` env var. |
| `--camera=<filter>` | Substring / device match | Also reads `GAME_CAPTURE_CAMERA` env var. |
| `--camera-id=<id>` | Exact camera device ID | Selects a camera by exact device ID for headless capture and overrides `--camera`; no fallback to another camera (a missing ID exits `2`). |
| `--stream=<id>` | Stream ID *(default `steve123`)* | Unique VDO.Ninja stream ID. |
| `--password=<pw>` | Password string | Pass `false`, `0`, or `off` to disable stream password. |
| `--room=<name>` | Room name *(empty)* | Optional VDO.Ninja room name. |
| `--label=<text>` | Display label *(empty)* | Optional stream label shown in rooms. |
| `--max-viewers=<n>` | Integer ≥ `0` *(default `10`)* | Maximum concurrent VDO.Ninja viewers. |
| `--ice-mode=<mode>` | `all` \| `host-only` \| `relay` \| `stun-only` *(default `all`)* | Aliases: `host`, `turn`, `stun`. Use `host-only` for local LAN. |
| `--disable-room-lq` | Flag | Disable the `640x360` low-quality room stream. |
| `--server=<url>` | WebSocket URL *(default `wss://wss.vdo.ninja:443`)* | Custom VDO.Ninja signaling server. |
| `--salt=<text>` | String *(default `vdo.ninja`)* | Custom password hashing salt. |
| `--remote-control` / `--remote-token=<tok>` | Flag / token | Enable VDO.Ninja director remote control. |

### Video, SBS Alpha & FFmpeg Flags

| Flag | Values / Default | Notes |
| --- | --- | --- |
| `--video-encoder=<enc>` | `auto` \| `nvenc` \| `qsv` \| `amf` \| `software` \| `ffmpeg` | `amf` runs the FFmpeg AMF child encoder (works without a native AMD MFT) and fails visibly if it cannot start; `ffmpeg` forces experimental external FFmpeg NVENC; prefer `nvenc`, `amf`, or `auto`. |
| `--video-codec=<codec>` | `av1` \| `h264` \| `h265` (legacy `vp9`) | `avc` is accepted as an alias for `h264`, and `hevc` for `h265` (requires OBS 33+ receivers). `vp9` is a legacy software-encode value; keep it off. |
| `--resolution=<WxH>` | Even `160–3840` × `90–2160` | Or pass `--width=<W>` and `--height=<H>` separately. |
| `--fps=<n>` | `1–120` | Frame rate and 1-second GOP keyframe interval. |
| `--bitrate-kbps=<kbps>` | `250–100000` | Video target/ceiling bitrate in kbps. |
| `--alpha-packing=<mode>` | `side-by-side-horizontal` \| `none` | Aliases `side-by-side`, `sbs`. Enabling packing automatically clears legacy `--alpha-workflow` and background fill regardless of flag order. |
| `--alpha-background=<mode>` | `none` \| `chroma` \| `opaque` | Aliases `green`, `greenscreen`, `solid`, `background`. |
| `--alpha-background-color=<#RRGGBB>` | Hex RGB *(default `#00FF00`)* | Sets background fill color for chroma/opaque mode. |
| `--ffmpeg-path=<path>` | Path to `ffmpeg.exe` | Overrides the bundled LGPL FFmpeg binary. |
| `--ffmpeg-options=<args>` | Raw FFmpeg option string | Advanced encoder/muxer overrides. |

### Audio Flags

| Flag | Values / Default | Notes |
| --- | --- | --- |
| `--audio-source=<mode>` | `selected-window` \| `default-output` \| `communications-output` \| `default-microphone` \| `none` | `window` defaults to `selected-window`; `spout` and `camera` default to `none`. Aliases: `app`, `system`, `voip`, `mic`, `off`. |
| `--include-microphone` / `--include-mic` | Flag | Mixes a microphone alongside the primary audio source. |
| `--microphone-device=<id>` / `--mic-device=<id>` | Device ID | Selects a specific microphone and enables mic mixing. |
| `--audio-codec=<codec>` | `opus` \| `pcm` *(default `opus`)* | PCM is experimental (Chrome VDO.Ninja only). |
| `--audio-bitrate-kbps=<kbps>` | `6–510` *(default `128`)* | Total Opus bitrate across channels. |
| `--audio-channels=<ch>` | `mono` \| `stereo` \| `1` \| `2` \| `6` *(default `2`)* | `6` channels requires Opus and cannot use `--audio-red`. |
| `--audio-red` / `--no-audio-red` | Flag | Opus RED is enabled automatically on VDO.Ninja stereo/mono Opus; rejected with PCM, 6-channel audio, or external outputs. |

### Headless Receiver & Codec Probe Flags

| Flag | Values / Default | Notes |
| --- | --- | --- |
| `--receive=<url>` | VDO.Ninja viewer URL | Runs one headless receiver card per process (via `spout-put-receiver.exe`). Passing `--receive` twice in the same process exits `2`—launch separate processes for multiple headless receivers, or use the GUI **Receive** tab for up to 16 cards. |
| `--receive-label=<text>` | Non-empty label | Sets the card display label and default `SpoutPut: <label>` sender name. |
| `--receive-spout-name=<name>` | `1–255` chars | Overrides the exact Spout2 sender name (capped at 255 chars to avoid SpoutDX truncation collisions). |
| `--receive-audio-device=<id>` | Audio endpoint ID | Selects a specific Windows playback device (omit for system default). |
| `--receive-buffer-ms=<ms>` | `0–250` ms *(default `0`)* | Playout buffer floor in milliseconds (`0` = minimum latency). The GUI **Global buffer** setting defaults to `30` ms. |
| `--codec-probe` | Flag | Probes hardware encode and decode support (`H.264`, `HEVC`, `AV1`) out of process and exits with JSON results. |

### External Output Flags (Headless Only)

For GUI setup, protocol details, and `ffplay` receiver examples, see [External Outputs](../setup-guides/external-outputs.md).

| Flag | Values / Default | Notes |
| --- | --- | --- |
| `--output=<proto>` | `whip` \| `srt` \| `rtmp` \| `rtmps` \| `rtsp` \| `rtspt` \| `rtsp-udp` \| `udp` \| `rist` | Requires `--headless`; rejects non-H.264, PCM, RED, and alpha workflow. |
| `--output-url=<url>` | Full publishing URL | Required for external outputs. |
| `--output-token=<token>` | Bearer token | Used by `whip`. |
| `--output-key=<key>` | Stream key | Optional stream key for `rtmp` / `rtmps`. |
| `--srt-stream-id=<id>` | SRT stream ID | Optional Stream ID for `srt`. |
| `--srt-passphrase=<pw>` | `10–79` byte passphrase | Optional encryption passphrase for `srt`. |
| `--srt-latency-ms=<ms>` | `20–8000` *(default `200`)* | SRT recovery buffer in milliseconds. |
| `--aac-bitrate-kbps=<kbps>` | `32–320` *(default `128`)* | AAC bitrate for SRT, RTMP, RTSP, UDP, and RIST. |

{% hint style="info" %}
**Credential visibility note:** Command-line tokens, passwords, and SRT passphrases passed as CLI arguments can be seen by local process inspection tools. In GUI mode, Spout Put stores saved Connection Preset passwords and output credentials encrypted via Windows DPAPI.
{% endhint %}

---

## 4. Local Control API, Diagnostics & MCP Automation

You can enable Spout Put's opt-in loopback (`127.0.0.1`) HTTP JSON API in **either GUI or headless mode** for automated health checks, source discovery, and clean shutdowns:

| Flag | Environment Variable | Purpose |
| --- | --- | --- |
| `--local-control` | `SPOUT_PUT_LOCAL_CONTROL=1` | Enables the `127.0.0.1` HTTP API. |
| `--local-control-port=<port>` | `SPOUT_PUT_LOCAL_CONTROL_PORT` | Pin a loopback port (`0` = OS-assigned). |
| `--local-control-token=<token>` | `SPOUT_PUT_LOCAL_CONTROL_TOKEN` | Pin bearer token (auto-generated if omitted). |
| `--local-control-discovery=<path>` | `SPOUT_PUT_LOCAL_CONTROL_DISCOVERY` | Discovery JSON path (default `%LOCALAPPDATA%\SpoutPut\control.json`). |
| `--diagnostics-out=<path>` | — | Writes JSON diagnostics every 5 s in headless mode and on exit/error. |
| — | `GAME_CAPTURE_RTC_LOG=1` \| `verbose` | Adds detailed libdatachannel WebRTC logs to the log file. |

### Querying the API from PowerShell

Every endpoint except `GET /health` requires `Authorization: Bearer <token>` (or `X-Spout-Put-Token: <token>`). The pre-rename `X-Game-Capture-Token` header and `GAME_CAPTURE_LOCAL_CONTROL*` environment variables are still accepted for compatibility, but new scripts should use the Spout Put names:

```powershell
$ctrl = Get-Content "$env:LOCALAPPDATA\SpoutPut\control.json" | ConvertFrom-Json
$headers = @{ Authorization = "Bearer $($ctrl.token)" }

# Unauthenticated health check & authenticated diagnostics
Invoke-RestMethod "$($ctrl.base_url)/health"
Invoke-RestMethod "$($ctrl.base_url)/diagnostics" -Headers $headers

# Discover sources or fetch recent logs
Invoke-RestMethod "$($ctrl.base_url)/sources/spout" -Headers $headers
Invoke-RestMethod "$($ctrl.base_url)/logs/recent?lines=100" -Headers $headers

# Cleanly stop stream or quit app
Invoke-RestMethod "$($ctrl.base_url)/commands" -Headers $headers -Method Post `
  -ContentType "application/json" -Body '{"command":"stop"}'
Invoke-RestMethod "$($ctrl.base_url)/commands" -Headers $headers -Method Post `
  -ContentType "application/json" -Body '{"command":"quit"}'
```

Supported `POST /commands` actions: `stop`, `quit`, `export_diagnostics`, `issue_report`, `refresh_peer_transports`, plus `receive_stop` and `receive_restart` (and `GET /receive` for per-card receiver status). A headless receive card is created by launching with `--receive`; there is no `receive_start` command.

* **AI / MCP Bridge & HTTP Reference:** The repository includes a standalone Node.js MCP stdio server (`native-qt/tools/mcp/server.mjs`) that wraps CLI launch and the Local Control API for AI assistants (`docs/local-control-api.md` and `docs/ai-control.md` in the repository).
