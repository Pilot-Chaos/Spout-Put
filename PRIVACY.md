# Privacy Policy

Spout Put is a free, open-source Windows application maintained by an independent developer ([Pilot-Chaos](https://github.com/Pilot-Chaos/Spout-Put)). This policy explains what network requests the application makes and what data it stores locally.

## No Telemetry, Analytics, or Accounts

- Spout Put does **not** collect telemetry, usage analytics, crash uploads, or advertising/tracking identifiers.
- Spout Put does **not** require or create user accounts.
- The developer does **not** operate any backend server that receives user data.

## Automatic Update Checks (GitHub)

To notify you of new releases, the desktop app automatically checks for updates on startup (5 seconds after launch) and then once every 24 hours via an HTTPS `GET` request to:

`https://api.github.com/repos/Pilot-Chaos/Spout-Put/releases/latest`

- **Data sent:** Your IP address (inherent to HTTPS), installed app version, and the `User-Agent: game-capture/<version>` header. No cookies, authentication tokens, or personal identifiers are sent, and redirects are not followed.
- **Local cache:** The last check timestamp and latest release tag are cached locally in `%LOCALAPPDATA%\SpoutPut\update-check.ini`.
- **Third-party policy:** GitHub processes this request under the [GitHub Privacy Statement](https://docs.github.com/en/site-policy/privacy-policies/github-general-privacy-statement).
- **Opting out:** There is currently no in-app toggle to disable automatic update checks. Update checks do not run in `--headless` mode, and you can block outbound connections to `api.github.com` for `spout-put.exe` in Windows Firewall if you prefer not to check for updates.

## Streaming via VDO.Ninja and WebRTC

When you start or receive a stream using the default VDO.Ninja backend:

- **Signaling and STUN/TURN:** Spout Put connects to `wss://wss.vdo.ninja:443` and, by default (`Auto with TURN fallback`), may use VDO.Ninja-provided STUN/TURN servers to establish connections across firewalls/NAT. This necessarily processes room/stream IDs, salted viewer IDs, SDP/ICE candidates, IP addresses, and connection metadata.
- **Peer-to-peer WebRTC:** Establishing a WebRTC media session inherently exposes your IP address and transmits your audio/video stream to connected peers (and through any TURN relay used).
- **Third-party policy:** VDO.Ninja's infrastructure is governed by the [VDO.Ninja Privacy Policy](https://docs.vdo.ninja/help/privacy-and-security-details/vdo.ninja-privacy-policy).

## User-Configured Endpoints

If you configure external outputs (such as WHIP, SRT, RTMP/RTMPS, RTSP, UDP/MPEG-TS, or RIST) or point Spout Put at a custom OBS, signaling, or self-hosted server, your stream and connection metadata are sent directly to the server you specify, under that server operator's privacy practices.

## Local Data and Loopback Control

All application state, logs, and diagnostics stay on your computer unless you explicitly choose to share them:

- **Settings and presets:** Stored in the Windows Registry under `HKEY_CURRENT_USER\Software\Spout Put\Spout Put` (sensitive preset credentials are encrypted locally with Windows DPAPI), or in a user-chosen folder if launched with `--settings-dir`.
- **Update-check cache:** `%LOCALAPPDATA%\SpoutPut\update-check.ini`.
- **Runtime logs:** `%LOCALAPPDATA%\SpoutPut\logs\` (e.g., `spout-put-debug.log` and rolled logs).
- **Crash reports:** `%LOCALAPPDATA%\SpoutPut\crashes\` (`.json` summary and `.dmp` minidump).
- **Diagnostics and support bundles:** Generated locally only when explicitly requested; never uploaded automatically.
- **Local Control API:** Optional HTTP control interface bound to loopback (`127.0.0.1`) only.

## Retention and Control

- **Local files:** You can delete all locally stored data at any time by uninstalling Spout Put and deleting `%LOCALAPPDATA%\SpoutPut` and the `HKEY_CURRENT_USER\Software\Spout Put` registry key.
- **Server-side data:** Spout Put has no user accounts and no developer-operated servers, so there is no server-side account or developer-held data to request or delete.

## Contact

For privacy questions, open an issue at [github.com/Pilot-Chaos/Spout-Put/issues](https://github.com/Pilot-Chaos/Spout-Put/issues).
