---
description: "Host a 2–3 person VTuber talk show, interview, or podcast in OBS Studio and send the assembled clean show scenes back into your 1–2 co-hosts' OBS."
---

# Small Produced Collabs (Talk Shows & Podcasts)

You do not need a 20-person panel to benefit from a central producer workflow. If you are a VTuber hosting a **2–3 person talk show, interview, reaction podcast, or duo showcase**, having the **Host** assemble the show in OBS and send the finished scene back to the **1–2 guests** gives everyone broadcast-quality production with minimal setup on the guest side.

---

## How a Host-Produced 2–3 Person Collab Works

```mermaid
flowchart LR
  G1["Guest 1 (1080p SBS)"] -->|"1× Transparent Avatar"| H["Host OBS (Host Spout2 + Guests Unpacked + Set, Masks & Cuts)"]
  G2["Guest 2 (1080p SBS)"] -->|"1× Transparent Avatar"| H
  H -->|"Clean Program Return (16:9, Alpha Packing: Off)"| R1["Guest 1 OBS (1 Browser Source + Own Alerts)"]
  H -->|"Clean Program Return (16:9, Alpha Packing: Off)"| R2["Guest 2 OBS (1 Browser Source + Own Alerts)"]
```

### Why Host-Produced Shines for Talk Shows

* **Zero asset juggling for guests:** Co-hosts do not need to download talk-show backgrounds, foreground desks, lower-thirds, or stinger transitions—and nobody has to re-align avatars when you change camera framing.
* **Live directing & camera cuts:** The Host can switch seamlessly between *Wide Desk*, *Host Close-Up*, *Guest Spotlight*, and *Topic Video / Reaction* scenes while both or all three channels stay in lockstep.
* **Full `1080p` quality for every guest:** Because there are only 1–2 incoming guests, every guest can send full `1920×1080` SBS (`Balanced` `1080p30 @ 6,000 kbps` or `Full-screen collab` `1080p60`), keeping close-up spotlight cuts razor sharp.

{% hint style="tip" %}
**Clean-Feed Pro Tip (Keep Personal Alerts Separate):** Put your talk-show stage inside a dedicated clean scene (for example `TalkShow Clean`) and keep your own personal Twitch/YouTube sub alerts, chat box, and sponsor banners in a separate top-level scene (`Live Broadcast`) that nests `TalkShow Clean`. Send **`TalkShow Clean`**—not your personal alert overlay—back to your guests via an OBS Windowed/Scene Projector or OBS Spout2 Output so each co-host can layer their own stream alerts cleanly on top!
{% endhint %}

---

## Step-by-Step Setup

{% tabs %}
{% tab title="Host (Show Producer)" %}

{% stepper %}
{% step %}

### Receive your 1–2 guests (Built-in Spout Receiver recommended on Windows)

* **Windows (recommended):** Open Spout Put's **Receive** tab, paste each guest's viewer link into a Receive card, click **Activate**, and use **Setup all in OBS / Streamlabs** (or add `Spout2 Capture` manually with **Composite mode → `Default`**). Duplicating a guest's Spout source across *Wide Desk*, *Guest Spotlight*, and *2-Box* scenes reuses the same GPU texture for virtually zero extra CPU or RAM. See [Built-in Spout Receiver](../obs-receiver/built-in-receiver.md).
* **macOS / Linux / Browser Source fallback:**
  1. Load **`setup-spout-put.lua`** in OBS via **`Tools → Scripts`**.
  2. Paste each guest's Spout Put viewer URL (`GuestOne`, `GuestTwo`) to generate their transparent `<name>1080` sources inside the **`Spout-Put`** scene.
  3. Double-click each guest Browser Source and match **FPS** (`30` or `60`) to the guest's sender FPS.

{% endstep %}

{% step %}

### Assemble your talk-show scenes and masks in OBS

1. Add your own local avatar directly into OBS (via local **Spout2 Capture**) alongside your guests' unpacked `<name>1080` sources (**`+ → Browser → Add Existing`**).
2. Build your talk-show scenes inside a clean parent/nested scene (`TalkShow Clean`):
   * Layer set backgrounds behind the avatars and foreground elements (talk-show desk, armchairs, mugs, mic stands) *in front* of the avatars so everyone sits inside the set naturally.
   * Create extra scene variations (*Wide Couch*, *Guest Spotlight*, *2-Box + React Video*) so you can cut angles live during the show.
3. Keep your own Twitch/YouTube sub alerts and personal overlays in a separate scene that wraps `TalkShow Clean` so guests receive a clean feed.

{% endstep %}

{% step %}

### Pick your audio routing for the return feed

Choose whichever workflow fits your group best:

* **Option A — Video-Only Return (Simplest when using Discord):** Keep Spout Put's **`Audio → Audio Source`** on **`No audio`**. Everyone talks in Discord and mixes Discord + mic normally in their own OBS, while guests receive the Host's assembled visuals. *(Guests should check `Control audio via OBS` on the return Browser Source and mute its fader.)*
* **Option B — Full Producer Audio Mix (Best when Host plays video clips/SFX):** Route your clean show audio (everyone's voices + topic clips/music/SFX, excluding your own alert sounds) into Spout Put's **`Audio → Audio Source`** via a virtual audio cable or OBS monitor output so guests broadcast the exact same video and sound mix.

{% endstep %}

{% step %}

### Rebroadcast the clean show back to your 1–2 guests

1. Click **`+ New sender`** in Spout Put to open a new isolated Send tab (or use a second window) and capture **`TalkShow Clean`**:
   * **Via OBS Windowed Projector:** Right-click **`TalkShow Clean`** in OBS Scenes → **Windowed Projector (Scene)** (keep it open, not minimized) and pick it under **`Type: Window`** in Spout Put.
   * **Or via OBS Spout2 Output:** If using an OBS Spout2 output plugin, pick it under **`Type: Spout2 (avatar apps)`**.
2. Set **`Alpha Packing`** to **`Off`** and leave **`Alpha`** unchecked (the assembled show is a normal `16:9` frame).
3. Set **`Resolution`** to `1920x1080` at **`30 fps` (`4,000–4,500 kbps`)** or **`60 fps` (`6,000 kbps`)** using **AV1** or **H.264**.
4. Enter a unique **`Stream / URL`** and **`Password`** (save it as a **`Presets`** slot for future episodes!), click **`Copy Link`**, send that link to your 1–2 guests, and press **`GO LIVE`**.

{% endstep %}
{% endstepper %}

{% endtab %}

{% tab title="Guests (1–2 Co-Hosts)" %}

{% stepper %}
{% step %}

### Send 1 transparent avatar feed to the Host

1. Open Spout Put and select **`Spout2 (avatar apps)`** → your active avatar sender (`VTubeStudioSpout`, `Warudo`, `VSeeFace`, `VNyan`).
2. Leave **`Alpha`** unchecked and keep **`Alpha Packing`** on **`Side-by-side horizontal (2x width, unpack at receiver)`**.
3. Pick **`Balanced` (`1920×1080` @ `30 fps`, `6,000 kbps`)** or **`Full-screen collab` (`1920×1080` @ `60 fps`)** as agreed with the Host.
4. Set a unique **`Stream / URL`** and **`Password`**, click **`Copy Link`**, send it to the Host, and press **`GO LIVE`**.

{% endstep %}

{% step %}

### Add the Host's assembled scene as a manual Browser Source

1. In OBS **Sources**, click **`+` → `Browser`**, name it `TalkShowFeed`, and paste the Host's return `https://vdo.ninja/?view=...` URL.
2. **Do NOT run `setup-spout-put.lua` or attach `sbs-alpha-unpack.shader`**—the Host's return feed is already composited as a normal `16:9` stream.
3. Set **Width** to `1920`, **Height** to `1080`, match **Use custom frame rate** to the Host's FPS (`30` or `60`), and check **`Shutdown source when not visible`**.

{% endstep %}

{% step %}

### Set audio and layer your personal alerts

* **Layer your own overlays:** Put your personal sub alerts, chat box, or channel branding above `TalkShowFeed` in your OBS scene.
* **Match your Host's audio option:**
  * *If Option A (Video-only return):* Check **`Control audio via OBS`** on `TalkShowFeed` and mute its mixer fader; broadcast Discord + your mic normally.
  * *If Option B (Full Producer Mix):* Keep `TalkShowFeed` Audio Monitoring set to **`Monitor Off`** (so you don't hear delayed echo while talking in Discord) and **mute Discord** in your OBS Audio Mixer so your viewers don't hear double voices.

{% endstep %}
{% endstepper %}

{% endtab %}
{% endtabs %}

---

## Sending Guest Games or Art Apps (Multistream Sender Tabs)

A co-host in a 2–3 person talk show, art interview, or duo speedrun showcase can also share a live application window (such as Clip Studio Paint, Photoshop, or a game) alongside their transparent avatar right inside **one Spout Put window** using **`+ New sender`** (each tab runs independently):

1. **Tab 1 (Avatar):** Keep your first Send tab on **`Spout2 (avatar apps)`** with **`Alpha Packing: Side-by-side horizontal`** (`Stream / URL` e.g. `GuestAvatar`).
2. **Tab 2 (Program / Game):** Click **`+ New sender`**, set **`Type`** to **`Window`**, pick the un-minimized drawing app or game, set **`Alpha Packing`** to **`Off`** (legacy **`Alpha`** unchecked), and give it a separate **`Stream / URL`** (e.g. `GuestCanvas` or `GuestGame`).
   * Use **`1920×1080` @ `30 fps` (`3,000–4,000 kbps`)** + **`Audio Source: No audio`** for sharp art/UI shares, or **`1080p` @ `60 fps` (`6,000 kbps`)** + **`Selected window/app audio`** for gameplay.
3. **Host OBS integration:** On Windows, receive the second link in a Receive card (with **Sender packs SBS** **off**) and add its Spout2 source, or add it as a **manual OBS Browser Source** (`Sources → + → Browser`, `1920×1080`, matched FPS, **`Shutdown source when not visible`** checked). Crop out art toolbars with **`Alt`-drag**, control game audio cleanly in OBS's Audio Mixer, and include the canvas/game inside your **`TalkShow Clean`** scene.
4. **Lightweight footprint:** An extra normal (non-transparent) `16:9` Window share keeps CPU/RAM overhead low and adds just one worker stream on the guest (`3–6 Mbps` upload) and one lightweight feed on the Host—still well within everyday `8 GB` consumer hardware.

See [Program & Window Screenshare](program-screenshare.md) for Window-capture details, or [Large Event & Hub-and-Spoke Collabs](large-event-collabs.md) for multi-runner speedrun races and large art battles.

---

## Hardware & Bandwidth Budget (Mid-Range PC Friendly)

Unlike 10–30 person events, a Host-produced 2–3 person talk show needs **no flagship GPU or gigabit fiber**:

| Role | Inbound OBS Decode | Outbound Spout Put Upload | Fits Comfortably On |
| --- | --- | --- | --- |
| **Host (1 guest / 2-person show)** | `1×` `3840×1080` SBS (`~200–300 MB` VRAM) | `1×` `16:9` return (`4.5–6 Mbps`) + Twitch (`6–8 Mbps`) ≈ **`11–14 Mbps`** | Mid-range `8 GB` GPU (RTX 3060/4060/5060 or RX 7600+) & standard `20+ Mbps` upload |
| **Host (2 guests / 3-person show)** | `2×` `3840×1080` SBS (`~400–600 MB` VRAM) | `2×` `16:9` return (`9–12 Mbps`) + Twitch (`6–8 Mbps`) ≈ **`15–20 Mbps`** | Mid-range `8 GB` GPU & `25–35+ Mbps` upload |
| **Guest (1–2 co-hosts)** | `1×` normal `16:9` Browser Source (`~200–300 MB` VRAM, no shader) | `1×` `1080p` SBS (`6–12 Mbps`) + Twitch (`6–8 Mbps`) ≈ **`12–20 Mbps`** | Mid-range `8 GB` GPU & `20–30+ Mbps` upload |

{% hint style="info" %}
**Recurring weekly show tip:** Save a dedicated **`Presets`** slot (`Ctrl+1`–`Ctrl+9`) for the talk show so the Host and returning co-hosts load the exact stream ID, password, and encoding settings in one click every episode.
{% endhint %}

* Check your exact Host/Guest upload and GPU headroom before the show with the [Simple Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) or [Advanced Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html).
* Scaling up to **6–30+ guests**? See [Large Event & Hub-and-Spoke Collabs](large-event-collabs.md) and the [GPU Capacity Matrix & Calculators](../encoding-and-planning/hardware-capacity-and-calculators.md).
