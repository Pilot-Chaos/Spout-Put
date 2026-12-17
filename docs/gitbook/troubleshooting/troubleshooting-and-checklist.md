---
description: "Symptom-based troubleshooting for transparency, webcams, screenshares, OBS versions, ghost peers, Spout2 stalls, and pre-collab checklists."
---

# Troubleshooting & Pre-Collab Checklist

Find your symptom below to fix issues quickly before a collab, or run through the 30-second Pre-Collab Checklist at the bottom.

## Built-in Spout Receiver & Scene Setup Issues

<details>
<summary>Spout2 Capture in OBS or Streamlabs shows a black screen</summary>

1. **Confirm the Receive card is `Live`:** A Spout2 sender only exists while its Receive card is active (`Live`).
2. **Pick the exact sender name:** Open `Spout2 Capture` properties and pick the partner's exact sender name (e.g. `SpoutPut: CoHost1`) instead of leaving it on **"Use first available sender"**.
3. **Same GPU rule (laptops & multi-GPU PCs):** Spout2 cannot share textures across different GPUs. Assign **Spout Put**, **spout-put-receiver.exe**, and **OBS / Streamlabs** to the same GPU in **Windows Settings → System → Display → Graphics**.
4. **Two cards using the same sender name:** Spout appends `_1` to duplicate names. Give every Receive card a unique **Label** / **Spout sender name**.

</details>

<details>
<summary>Partner avatar in Spout2 Capture has no transparency or has edge halos</summary>

1. **Check Composite mode in OBS / Streamlabs:** Open `Spout2 Capture` properties and set **Composite mode** to **`Default`** (`Opaque` throws transparency away; premultiplied modes create dark or bright halos).
2. **Partner on older `0.2.82` / `0.2.68` sender:** If the partner's avatar arrives side-by-side in Spout2 Capture, expand their Receive card, check **Sender packs SBS (2W x H)**, and click **Stop** → **Activate**.
3. **Faint hair/particles or grey background veil:** Confirm **Expand limited-range alpha** is checked and tune **Alpha lift** (defaults to `0.25`) and **Alpha gain** (`1.00`) right on the expanded Receive card.

</details>

<details>
<summary>Automatic Scene Setup cannot connect to OBS Studio or Streamlabs Desktop</summary>

* **OBS Studio:** Open OBS **Tools → WebSocket Server Settings**, check **Enable WebSocket Server**, and keep **Auto-read port & password from OBS WebSocket config (`%APPDATA%`)** checked in Spout Put's **Settings** tab (then click **Test OBS Connection**).
* **Streamlabs Desktop:** Open Streamlabs **Settings → Mobile → Third Party Connections**, enable **Allow third party connections**, copy the API token into Spout Put's **Settings** tab, and click **Test Streamlabs Connection**.
* **Prefer zero network API?** Leave both off and click **Open Script Folder** under **Manual OBS Lua Script** to load `setup-receiver-spout.lua` directly inside OBS.

</details>

<details>
<summary>Receive card stays in `Reconnecting` or fails to decode a partner's stream</summary>

1. **Check Hardware Codec Compatibility:** Open **Settings → Run Compatibility Check** to see if your GPU supports hardware decode for the incoming codec (`AV1`, `HEVC`, or `H.264`). Older GPUs without AV1 hardware decode need the partner to send `H.264` or `HEVC` (Spout Put `0.3` senders fall back automatically when a viewer rejects their codec).
2. **Jittery / stuttering remote partner:** Increase **Global buffer** (default `30 ms`) or set a higher per-card **Buffer override** (`50–250 ms`) inside the expanded card—both apply live without restarting. Overseas or VPN links (`≥ 100 ms` RTT) automatically display an amber status warning with a recommended **Buffer override** when the current buffer is too low.
3. **Partner restarted their sender:** Wait a few seconds—the card holds briefly, clears the frozen Spout frame, and reconnects automatically once the partner returns.

</details>

---

## Transparency & OBS Shader Issues (Browser Source Fallback)

<details>
<summary>Avatar shows side-by-side color + a black &amp; white silhouette</summary>

**Cause:** Either `obs-shaderfilter` was missing/disabled when you clicked `Add sources`, or `sbs-alpha-unpack.shader` was not in the same folder as `setup-spout-put.lua` (or the folder was moved/deleted after loading).

**Fix:**
1. Keep `setup-spout-put.lua` and `sbs-alpha-unpack.shader` in the same permanent folder (never `Downloads`).
2. Install or enable [obs-shaderfilter](https://obsproject.com/forum/resources/obs-shaderfilter.1736/) and restart OBS.
3. Delete the broken `<name>1080` / `<name>720` sources in OBS and click **`Add sources`** again.

</details>

<details>
<summary>Transparent background looks like a faint grey veil instead of clear</summary>

**Cause:** The packed mask arrived in OBS compressed as BT.601 limited-range luma (`16–235`) instead of being expanded to full-range (`0–255`), so 0% alpha reads as ~6% opacity.

**Fix:** Open the source's **`SBS Alpha Unpack`** filter properties in OBS and enable **`Expand limited-range alpha`**.

</details>

<details>
<summary>Avatar edges have dark/muddy fringes or bright glowing halos</summary>

* **Dark, muddy edges:** Enable **`Un-premultiply colour`** in the `SBS Alpha Unpack` filter (only needed for legacy pre-normalization streams).
* **Bright glowing halos:** **`Un-premultiply colour`** was accidentally turned ON for a normal straight-alpha Spout Put stream. Turn it **OFF**.
* **Soft particle effects over an opaque body look slightly dimmed:** The sender can toggle **`Mask Shoulder: Repair packed mask shoulder dimming (single particle layer)`** live under **Live Tweaks** (remembering it forces translucent values ≥ 188 such as glasses/sheer fabric opaque).

</details>

<details>
<summary>The `SBS Alpha Unpack` filter makes the entire source disappear (empty/invisible)</summary>

**Cause:** OBS gives no popup when a shader fails to compile—it simply renders nothing. Usually **`Use Effect File (.effect)`** was accidentally checked, or the `.shader` file path is missing.

**Fix:**
1. Open the filter's properties and make sure **`Use Effect File (.effect)`** is **unchecked**.
2. Verify **Load shader text from file** points to a valid `sbs-alpha-unpack.shader` (click **Reload effect**).
3. Check **`Help → Log Files → View Current Log`** in OBS for shader compiler messages if it still fails.

</details>

---

## Webcam & Screenshare Issues

<details>
<summary>Webcam or program window is cut in half or partly see-through in OBS</summary>

**Cause:** The receiver pasted a non-transparent webcam or screenshare URL into `setup-spout-put.lua`, which slices 50% off the right side for side-by-side VTuber avatars.

**Fix:** Delete the `<name>1080` / `<name>720` script sources in OBS and add a regular Browser Source manually via **`Sources → + → Browser`**.

</details>

<details>
<summary>OBS shows the webcam or app on the left half + a solid white box on the right half</summary>

**Cause:** The sender left **Alpha Packing** on `Side-by-side horizontal` instead of turning it **`Off`** in Spout Put.

**Fix:** Stop the stream in Spout Put, expand **Encoding**, set **Alpha Packing** to **`Off`**, keep **Alpha** unchecked, and click **`GO LIVE`** again.

</details>

<details>
<summary>Window screenshare stays frozen, blank, or won't update frames</summary>

* **Un-minimize the shared program:** Windows stops painting frames for minimized windows. Keep the app open (behind another window or on a second monitor works fine).
* **Admin privileges mismatch:** Run Spout Put as a normal user unless the target game itself runs as Administrator.
* **OBS version check:** If sending HEVC, receivers must be on **OBS 33+** (or switch to AV1/H.264).

</details>

<details>
<summary>Webcam or screenshare is stuck in a small 800×600 box, blurry, or choppy at 30 fps</summary>

* **Fix size & FPS:** OBS defaults new Browser Sources to `800 × 600` with custom frame rate off (`30 fps`). Open Browser Source Properties, set **Width / Height** to **`1920 × 1080`** (or `1280 × 720`), and check **Use custom frame rate** to match the sender (`30` or `60`).
* **Crisper UI & art linework:** Send at **`30 fps`** (`1080p30 @ 3,000–4,000 kbps`) so every frame gets twice as many bits.
* **Camera locked by another app:** Close the webcam inside OBS, Discord camera preview, or browser tabs, click **Refresh** in Spout Put, and restart the stream.

</details>

<details>
<summary>Partners hear Discord voice echo through my screenshare</summary>

**Fix:** In `Window` mode, confirm **Audio → Audio Source** is set to **`Selected window/app audio`** (never `Default output mix`), or switch it to **`No audio`** for silent art/co-working shares. Keep **Microphone / Input** on **`No microphone`** if using Discord.

</details>

---

## Connection, Peers & Spout2 Hardware Issues

<details>
<summary>Partner is live in Spout Put, but OBS shows an empty or black box</summary>

1. **Check OBS version vs. codec:** If the sender is using **HEVC (H.265)** and the receiver is on **OBS 32 or older**, Browser Source cannot decode HEVC. Update to **OBS 33+** or have the sender switch to **AV1** or **H.264**.
2. **Confirm Spout2 sender & GO LIVE:** Verify Spout2 output is enabled inside the avatar app and **GO LIVE** is active in Spout Put.
3. **Black Spout2 preview on multi-GPU laptops/PCs:** Windows requires Spout Put and the avatar app (VTube Studio / Warudo / etc.) to run on the **same GPU**. Open **Windows Settings → System → Display → Graphics** and assign both apps to the same High Performance GPU.

</details>

<details>
<summary>Partner changed their password or URL — re-running `Add sources` did nothing</summary>

**Why:** `setup-spout-put.lua` intentionally never overwrites existing sources so you never lose custom crops, filters, or scene placement.

**Fix:** Either double-click the existing `<name>1080` Browser Source in OBS and paste the new URL directly, **or** delete `<name>1080` and `<name>720` first and then click **`Add sources`** again.

</details>

<details>
<summary>Spout Put shows more connected `Peers` than expected (wasting upload/GPU)</summary>

**Cause:** An old OBS Browser Source or a leftover **`SELFTEST`** source is still open in the background, forcing Spout Put to keep encoding and uploading a stream nobody is watching.

**Fix:**
1. Delete or hide (eye icon **OFF**) any **`SELFTEST`** source in OBS.
2. Verify **`Shutdown source when not visible`** is checked on every partner Browser Source.

</details>

<details>
<summary>Spout2 stream ended automatically ("stopped responding" / locked sender)</summary>

If your avatar app locks its Spout2 access mutex or stops producing frames, Spout Put holds the last frame briefly and then cleanly stops the stream so partners do not stay stuck on a frozen image:

* **Locked sender (~10s grace):** The log records `Sender '<name>' is not readable (access mutex held); holding the last frame`, followed by `Spout2 sender stopped responding (locked)`. Stop and restart Spout output inside the avatar app (or restart the avatar app) before clicking `GO LIVE` again.
* **No new frames (~30s grace):** Happens if a model load, paused game, or hung avatar app stops producing fresh frames for ~30 seconds.
* **Normal FPS drops do not trigger a timeout:** A sender dropping from `60 fps` to `5 fps` still delivers a fresh frame every 200 ms, which resets the stall timer.

</details>

<details>
<summary>Cross-country / overseas partner sees micro-stuttering despite good speeds</summary>

1. Under **Live Tweaks**, turn ON **`Pace outgoing`** (`Smooth bursts on long-haul links`) and adjust **`Send buffer length`** starting at **`50 ms`** (increase up to `150–250 ms` if needed).
2. Double-check that total P2P upload (`bitrate × watching partners` plus your Twitch/YouTube stream) is not saturating your upload connection using the [Simple Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) or [Advanced Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html).
3. If direct P2P UDP is blocked by a strict firewall or symmetric NAT, confirm **Room settings → ICE Mode** is set to **`Auto with TURN fallback (Recommended)`**.
4. If running a **portable** copy (rather than the installer), allow Spout Put through Windows Defender Firewall when prompted.

</details>

---

## Reading the Connection Health Footer

Spout Put's footer displays `Drops/encode/video/audio send: <Drops> (<rate>/s, <N> of them stalled) / <encode> / <video send> / <audio send> | Last disconnect: <reason>` (and appends `| Pacer: ...` when **Live Tweaks → Pace outgoing** is active):

| Counter | Meaning |
| --- | --- |
| **`Drops` (`rate/s`)** | Total dropped video frames and recent drop rate. |
| **`N of them stalled`** | Subset of dropped frames discarded because their scheduled output slot expired while waiting (e.g., during a lock or reconfiguration) rather than encoding late. |
| **`encode`** | Video encode failures plus encode timeouts. |
| **`video send`** | Outgoing WebRTC/network video send failures. |
| **`audio send`** | Outgoing WebRTC/network audio send failures. |
| **`Pacer`** *(when active)* | Currently queued pacer bytes, unpaced overflow packets, and any pacer send failures. |

---

## Collecting Logs, Support Bundles & Crash Reports

Open logs anytime via **`Help → Open Log Folder`** in Spout Put, or click **`Help → Export Support Bundle...`** to export one sanitized JSON file containing diagnostics and recent logs (passwords and viewer tokens are automatically redacted):

* **Runtime logs:** `%LOCALAPPDATA%\SpoutPut\logs\spout-put-debug.log` (automatically rolls `.1.log`, `.2.log`, `.3.log` on launch, plus per-card receiver logs).
* **Hard crash reports:** `%LOCALAPPDATA%\SpoutPut\crashes` (contains a `.json` summary and `.dmp` minidump).

{% hint style="warning" %}
**Before sharing raw logs publicly:** Using **`Help → Export Support Bundle...`** automatically strips passwords and tokens; if pasting raw log text manually, always verify no private stream keys or full `vdo.ninja/?view=...` URLs remain.
{% endhint %}

---

## Master 30-Second Pre-Collab Checklist

{% tabs %}
{% tab title="Transparent Avatar" %}
1. **Sender (`Spout Put`):** `Spout2 (avatar apps)` selected · unique `Stream / URL` + `Password` · group Codec/FPS/Bitrate set · **`Alpha` OFF** · **`Alpha Packing` on `Side-by-side horizontal`**.
2. **Share & Go Live:** `Copy Link` sent to partners · `GO LIVE` active (use `File → Copy Share Link` if needed while live).
3. **Receiver (Windows Built-in Spout Receiver):** Card `Live` · `Spout2 Capture` pinned to exact sender name · **Composite mode** set to **`Default`** · `spout-put-receiver.exe` and OBS on same GPU. *(If using Browser Source fallback: `obs-shaderfilter` loaded · `SELFTEST` hidden/deleted.)*
4. **Peer Hygiene:** Footer `Peers` count matches actual watching partners.
{% endtab %}

{% tab title="Webcam" %}
1. **Sender (`Camera / Webcam`):** Camera selected · Resolution & Frame Rate matched · `No microphone` selected if using Discord.
2. **Encoding:** `3000–4000 kbps` (`6000 kbps` max for 1080p60) · **`Alpha` OFF** · **`Alpha Packing` set to `Off`**.
3. **Share & Go Live:** `Copy Link` sent · `GO LIVE` active.
4. **Receiver:** Receive card (`Sender packs SBS` **OFF**) + `Spout2 Capture`, **or** manual OBS Browser Source (`1920×1080` / `1280×720`, FPS matched, `Shutdown source when not visible` checked).
{% endtab %}

{% tab title="Program Screenshare" %}
1. **Sender (`Window`):** Program selected and **un-minimized** · unique `Stream / URL` (use `+ New sender` for a second Send tab) · `Audio Source` on `Selected window/app audio` (or `No audio`).
2. **Encoding:** `3000–4000 kbps` at `1080p30` for art/UI (or `6000 kbps` max at `1080p60`) · **`Alpha` OFF** · **`Alpha Packing` set to `Off`**.
3. **Share & Go Live:** `Copy Link` sent · `GO LIVE` active.
4. **Receiver:** Receive card (`Sender packs SBS` **OFF**) + `Spout2 Capture`, **or** manual OBS Browser Source (`1920×1080` / `1280×720`, FPS matched, `Shutdown source when not visible` checked).
{% endtab %}
{% endtabs %}
