---
description: "Stream from Spout Put to WHIP, SRT, RTMP/RTMPS, RTSP (TCP/UDP), RIST, or LAN UDP MPEG-TS endpoints via the GUI or headless CLI."
---

# External Outputs (WHIP, SRT, RTMP, RTSP, UDP, RIST)

Beyond peer-to-peer **VDO.Ninja**, Spout Put can publish directly to media servers, ingest relays, or local network receivers over **WHIP**, **SRT**, **RTMP / RTMPS**, **RTSP (TCP or UDP)**, **RIST**, and **UDP / MPEG-TS (LAN)**.

---

## 1. Enabling an External Output in the GUI

1. Expand **Advanced** in Spout Put and select your destination under **Output** (`VDO.Ninja` remains the default).
2. Protocol-specific fields appear only when that protocol is selected, and the active external destination stays visible even after collapsing **Advanced**.
3. Each protocol remembers its own URL and credentials independently. On Windows, saved output profiles (including URLs, stream keys, bearer tokens, and SRT passphrases) are encrypted using per-user **Windows DPAPI**.

{% hint style="info" %}
**External outputs use H.264 without alpha.** Selecting an external protocol switches encoding to **H.264** with no alpha track or SBS packing. Switching back to **VDO.Ninja** restores your saved codec and alpha settings.
{% endhint %}

---

## 2. Supported Protocols

| Output | Destination Format | Media & Transport | Notes |
| --- | --- | --- | --- |
| **VDO.Ninja** | Stream ID / Room | AV1, H.264, HEVC, or legacy VP9 + Opus (with RED) or experimental PCM | Default peer-to-peer mode with SBS alpha support. |
| **WHIP** | Complete `http://` or `https://` endpoint + optional bearer token | H.264 + 48 kHz Opus (mono or stereo) | Native WebRTC ingest; supports HTTP 307/308 redirects, endpoint ICE servers, and **ICE Mode** (`Auto` or `Relay Only`). |
| **SRT** | `srt://host:port` + optional stream ID & passphrase | H.264 + 48 kHz AAC in MPEG-TS (`1,316`-byte payload) | Caller mode; latency `20–8,000 ms` (default `200 ms`); optional passphrase (`10–79` bytes); stream ID up to `512` bytes. |
| **RTMP / RTMPS** | `rtmp://` or `rtmps://host/app` + optional stream key | H.264 + 48 kHz AAC in FLV | Server URL must include an application path. Windows Schannel TLS verification remains enabled for `rtmps://`. |
| **UDP / MPEG-TS (LAN)** | `udp://receiver:5000` | H.264 + 48 kHz AAC in MPEG-TS (`1,316`-byte payload) | Direct LAN send with no server required and no packet-loss retransmission. |
| **RIST** | `rist://receiver:8194` | H.264 + 48 kHz AAC in MPEG-TS (`1,316`-byte payload) | Main profile with `20–8,000 ms` recovery buffer (default `200 ms`). Unencrypted — use a trusted LAN/VPN or SRT with a passphrase. |
| **RTSP (TCP)** / **RTSP (UDP)** | `rtsp://host:port/path` (TCP also accepts `rtspt://`) | H.264 + 48 kHz AAC over RTP (`1,200`-byte muxer packets) | Requires a port and stream path; put any credentials in the URL. Uses TCP by default unless `RTSP (UDP)` is selected. |

---

## 3. Audio, Reconnects & WHIP Behavior

* **Audio encoding:** Expand **Audio → Audio encoding** to adjust **AAC bitrate** (`32–320 kbps`, default **`128 kbps`**) for SRT, RTMP, RTSP, UDP, and RIST, or **Opus bitrate** (`6–510 kbps`, default **`128 kbps`**) for WHIP, along with mono/stereo channels. External outputs do not use PCM or Opus RED.
* **FFmpeg worker & reconnects:** SRT, RTMP/RTMPS, RTSP, UDP, and RIST use Spout Put's bundled LGPL FFmpeg worker (`ffmpeg\bin\ffmpeg.exe`), preserving capture timestamps and automatically retrying lost connections with fresh media and a keyframe. Changing encoded dimensions restarts an external output session.
* **WHIP redirects, ICE & recovery:**
  * WHIP withholds bearer tokens when redirected to a different origin and refuses `https://` → `http://` downgrades.
  * **ICE Mode → `Relay Only`** requires the WHIP endpoint to advertise a TURN server and prevents direct non-relayed connections; leave **ICE Mode** on **`Auto`** for ordinary use.
  * Stopping a WHIP stream sends an HTTP `DELETE` to tear down the session resource.
  * WHIP monitors authenticated RTCP receiver feedback when available (a learned `15–60 s` timeout) and falls back to normal ICE failure detection otherwise, so recovery from abrupt outages can take tens of seconds.

---

## 4. Direct Receiver & OBS Playback Examples

For **UDP** or **RIST**, start the listening receiver before going live:

```powershell
# UDP / MPEG-TS receiver (sender URL: udp://RECEIVER-IP:5000)
ffplay -i "udp://0.0.0.0:5000?fifo_size=8192&overrun_nonfatal=1"

# RIST receiver (sender URL: rist://RECEIVER-IP:8194; match the 200 ms buffer)
ffplay -buffer_size 200 -i "rist://@0.0.0.0:8194"
```

* **OBS Studio playback:** You can receive **UDP MPEG-TS** directly in an OBS **Media Source** (or VLC), or pull an **RTSP** relay server's playback URL into a native OBS **Media Source**.
* **Headless CLI usage:** All external output protocols can also be launched unattended using `--headless --output=<proto> --output-url=...`. See [Headless & CLI Operations](../automation-and-cli/headless-and-cli.md) for the full flag reference.
