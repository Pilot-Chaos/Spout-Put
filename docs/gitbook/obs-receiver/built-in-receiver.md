---
description: "Receive VDO.Ninja collab streams directly inside Spout Put on Windows, unpack transparency on your GPU, and send clean Spout2 feeds straight into OBS Studio or Streamlabs Desktop."
---

# Built-in Spout Receiver & Auto Scene Setup

Starting in **Spout Put v0.3**, Windows collab hosts no longer need to pack OBS full of Browser Sources (`obs-browser-page`) or attach `obs-shaderfilter` shaders by hand. Spout Put's **Receive** tab pulls your partners' VDO.Ninja streams directly, decodes and unpacks transparency on your GPU, isolates each partner's audio, and publishes every feed as a ready-to-use **Spout2** source for **OBS Studio** or **Streamlabs Desktop**.

{% hint style="info" %}
**Why switch from Browser Sources?** In the same 30-minute streaming load, the Built-in Spout Receiver cut per-stream ingest cost roughly in half compared with OBS Browser Sources, and duplicating a Spout source inside OBS is nearly free. The [December 7, 2026 Benchmark & 4-Hour Soak Report](https://github.com/Pilot-Chaos/Spout-Put/blob/main/docs/benchmarks/v0.3-2026-12-07/README.md) has the exact numbers, methodology, and raw CSVs.
{% endhint %}

{% hint style="info" %}
**On macOS or Linux?** Spout2 is Windows-only. Partners on macOS or Linux—or hosts who prefer not to install Spout2—should continue using the [OBS Browser Source & Shader Setup](shader-and-manual-setup.md).
{% endhint %}

---

## 1. Quick Start: Receiving Your First Collab Partner

![Spout Put Receive tab showing partner cards, Global buffer control, and Setup all in OBS button](../.gitbook/assets/15-receive-tab-overview.png)

{% stepper %}
{% step %}

### Check your Hardware Codec Compatibility (once)

Open the **Settings** tab in Spout Put and click **Run Compatibility Check**. Spout Put tests your GPU for hardware **H.264**, **HEVC (H.265)**, and **AV1** encode and decode support so you know ahead of time which codecs your PC handles cleanly.

{% endstep %}

{% step %}

### Paste your partner's link into a Receive card

Open the **Receive** tab. Each card represents one incoming partner stream (default **8 cards**, expandable up to **16**—each active card runs its own isolated `spout-put-receiver.exe` hardware decoder):

1. Paste your partner's **VDO.Ninja viewer link** (`?view=...` or full share link with password/room) into the card's URL field.
2. Give the card a clear **Label** (for example `CoHost1`)—this sets the default Spout sender name (`SpoutPut: CoHost1`).
3. Click **Activate**. The status badge moves from `Stopped` → `Starting` → `Live` (and `Reconnecting` if the partner drops), and shows live FPS, bitrate, and restarts. The active decoder and late drops are reported in diagnostics and Support Bundles.

{% hint style="tip" %}
**Connecting to older Game Capture (`0.2.68`) or Spout Put `0.2.82` senders?** Spout Put `0.3` senders automatically announce Side-by-Side (SBS) transparency. If a partner is still running an older sender that packs SBS without announcing it, expand the card and check **Sender packs SBS (2W x H)** before clicking **Activate**. Leave it **off** for normal webcams, screenshares, and `0.3` senders.
{% endhint %}

{% endstep %}

{% step %}

### Put the Spout2 feeds into OBS Studio or Streamlabs Desktop

Choose either **One-Click Automatic Scene Setup** (recommended) or **Manual Spout2 Capture**:

#### Option A: Automatic Scene Setup (Recommended)

This is the primary path for OBS Studio and Streamlabs Desktop. Both the OBS WebSocket and Streamlabs connections, **Test Connection**, per-card **Setup in**, and **Setup all** are live-tested.

1. Open the **Settings** tab in Spout Put:
   * Set **Dedicated scene name** (default `Spout Put Receiver`) and **Source name prefix** (default `Spout Put Receiver` → creates `Spout Put Receiver 1`, `Spout Put Receiver 2`, etc.).
   * **OBS Studio:** Check **Enable OBS Studio scene setup**. Keep **Auto-read port & password from OBS WebSocket config (`%APPDATA%`)** checked (or enter host/port `4455` and password manually), then click **Test OBS Connection**. *(Requires OBS **Tools → WebSocket Server Settings → Enable WebSocket Server**.)*
   * **Streamlabs Desktop:** Check **Enable Streamlabs Desktop scene setup**. In Streamlabs, open **Settings → Mobile → Third Party Connections**, turn on **Allow third party connections**, copy the API token into Spout Put *(stored encrypted locally on your Windows account)*, and click **Test Streamlabs Connection**.
   * **Loopback by default:** Spout Put connects to OBS and Streamlabs on this PC (`127.0.0.1`). Leave it that way unless OBS or Streamlabs runs on another computer; to do that, tick **Allow non-loopback (LAN) connections to OBS/Streamlabs** in Settings and enter that Host. LAN mode is not protected by loopback and sends the Streamlabs API token without TLS, so use only a host you trust.
2. On the **Receive** tab, click **Setup in OBS** / **Setup in Streamlabs** on an individual card, or **Setup all in OBS** / **Setup all in Streamlabs** at the top of the tab. Each run asks for confirmation first; tick **Skip confirmation and run immediately next time** in the dialog to skip that prompt from then on. New sources are scaled to fit the canvas automatically. OBS does this on every run; in Streamlabs the fit needs the receiver live so the source reports its size. If a Streamlabs source is left at `1:1`, activate the card, run setup again, or press **Fit to Screen** in Streamlabs.

{% hint style="info" %}
**Safe by design:** Automatic Scene Setup never deletes scenes or sources, never switches your active scene, and never moves or resizes sources you have already arranged. It only creates or updates Spout Put's own `Spout2 Capture` sources inside the dedicated scene.
{% endhint %}

![Spout Put Settings tab showing OBS Studio WebSocket / Streamlabs Desktop scene setup and Hardware Codec Compatibility table](../.gitbook/assets/16-settings-tab-scene-and-codecs.png)

#### Option B: Manual Setup in OBS Studio or Streamlabs Desktop

If you prefer not to let Spout Put control OBS or Streamlabs, use the low-trust fallbacks on the **Settings** tab (**Manual OBS Lua Script → Open Script Folder** for `setup-receiver-spout.lua` + **Copy Spout Sender Names**; for Streamlabs, the optional `receiver/streamlabs-scene-helper.ps1` described in [docs/receiver-setup.md](https://github.com/Pilot-Chaos/Spout-Put/blob/main/docs/receiver-setup.md)), or add sources manually:

1. In OBS or Streamlabs, click **Sources → + → Spout2 Capture** (requires the [Spout2 Plugin for OBS](https://obsproject.com/forum/resources/spout2-plugin-for-obs.1150/) in OBS; included by default in Streamlabs Desktop).
2. In **Spout Senders**, select the partner's exact sender name (for example `SpoutPut: CoHost1`). **Never leave it on "Use first available sender"**—with multiple streams running, two sources can grab the same avatar.
3. Set **Composite mode** to **`Default`**. (`Opaque` removes transparency; premultiplied modes cause dark or bright halos around edges.)
4. Repeat for each partner. You can copy/duplicate that Spout2 Capture source across as many OBS scenes as you want—OBS reuses the exact same GPU texture for virtually zero extra CPU or RAM.

![OBS Studio Spout2 Capture properties window showing exact SpoutPut sender selection and Composite mode set to Default](../.gitbook/assets/17-obs-spout2-capture-properties.png)

{% endstep %}

{% step %}

### Capture each partner's audio cleanly

Each active Receive card runs in its own worker process (`spout-put-receiver.exe`) and also exposes a per-card **Volume** slider, **Mute** button, and **Output audio device** picker inside the card:

* **Cleanest OBS/Streamlabs mixing (recommended):** Leave **Output audio device** on `System default` (or a muted virtual output if you don't want to hear it twice) and add an **Application Audio Capture (BETA)** source in OBS pointing to that card's `spout-put-receiver.exe` audio window—so every partner gets their own fader and noise gate in OBS.
* **Quick local monitoring:** Use the card's **Volume** (`0–100%`) and **Mute** directly inside Spout Put.

{% endstep %}
{% endstepper %}

---

## 2. Per-Card Settings & GPU Transparency Tuning

Expanding a Receive card reveals its live controls and stats (`FPS`, `bitrate`, `restarts`, `RTT`). The active decoder and late drops are reported in diagnostics and Support Bundles:

![Expanded Receive card showing Buffer override, Sender packs SBS checkbox, Alpha gain, Alpha lift (0.25), Split point, and live stats](../.gitbook/assets/18-receive-card-expanded.png)

| Control | Default | What It Does (In Plain English) |
| --- | --- | --- |
| **Start automatically on launch** | Off | Automatically activates this card whenever you open Spout Put. Leave off if you only run scheduled collabs. |
| **Spout sender name** | `SpoutPut: <label>` | The exact name shown in OBS / Streamlabs **Spout2 Capture**. |
| **Output audio device** | `System default` | Where this partner's decoded audio is played. |
| **Global buffer** *(page top)* | `30 ms` (`0–250 ms`) | Adds a short, smooth playback cushion so jittery internet connections still render steady 60 FPS video. |
| **Buffer override** *(per card)* | `Global` (`0` = follow Global; `1–250 ms` = override) | Set a higher buffer live (up to `250 ms`) only for one partner on Wi-Fi, high-jitter, or overseas/high-RTT links without delaying everyone else. |
| **Sender packs SBS (2W x H)** | Off | Force Side-by-Side transparency unpack for older `0.2.82` / `0.2.68` senders that do not send the `0.3` SBS metadata token. |
| **Expand limited-range alpha** | On | Expands standard TV/video range (`16–235`) back to full `0–255` opacity so black/transparent regions stay truly invisible. |
| **Alpha gain** | `1.00` (`0.00–4.00`) | Multiplies alpha opacity strength. Raise slightly if semi-transparent effects look too faint. |
| **Alpha lift** | `0.25` (`-1.00–1.00`) | Gentle edge/alpha boost tuned to preserve soft hair wisps, particle glows, and Warudo semi-transparent layers after video compression. |
| **Split point** | `0.500` (`0.400–0.600`) | Exact center line dividing color (left) and alpha (right). Leave at `0.500` unless diagnosing an offset external encoder. |

{% hint style="tip" %}
**Tuning buffers for overseas or high-RTT partners:** Keep **Global buffer** low (`30 ms` default, or `0–60 ms`) for local/regional partners. On high-RTT or VPN links (`≥ 100 ms` RTT), Spout Put automatically widens internal NACK packet recovery and shows an amber warning (`High RTT (<X> ms) — set buffer override to <Y> ms`) on that card. Setting that card's **Buffer override** (up to `250 ms`) applies **live without restarting** and clears the warning immediately. From any tab, the top bar's **`Receive:`** status chip tracks aggregate `LIVE` / `WARN` / `FAILED` counts—clicking it switches to **Receive** and scrolls straight to the first failed or warned card.
{% endhint %}

---

## 3. Disconnect Recovery & Support Bundles

* **Automatic Reconnect & Hold/Wipe:** If a collab partner crashes or restarts their stream, the card holds briefly, cleanly wipes the frozen Spout frame so a stuck pose isn't left on screen, shifts to `Reconnecting`, and automatically resumes when they come back online.
* **Per-Card Logs & Support Bundle:** Each receive card writes its own rotating log (with stream passwords/keys automatically redacted). If you ever need help debugging a collab issue, click **Help → Export Support Bundle...** in Spout Put to save one sanitized JSON bundle containing diagnostics and recent logs.

---

## 4. Important Rules to Avoid Black Screens

1. **Same GPU rule (laptops & multi-GPU PCs):** Spout2 shares textures directly on a single graphics card. Make sure **Spout Put**, **OBS Studio / Streamlabs Desktop**, and your **avatar app** are all assigned to the **same GPU** in Windows **Settings → System → Display → Graphics**.
2. **Do not duplicate the same Spout sender name:** If two active cards share the exact same **Spout sender name**, Spout appends `_1` to the second one. Give every card a unique **Label** or **Spout sender name**.
3. **Hardware decode required:** The built-in receiver uses your graphics card's hardware video decoder to keep CPU usage near zero. Check **Settings → Hardware Codec Compatibility** if a partner's stream fails to start on an older GPU, and ask them to switch to **H.264** or **HEVC**.
