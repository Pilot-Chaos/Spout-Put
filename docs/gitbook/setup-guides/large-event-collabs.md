---
description: "Run large multi-streamer panels, game shows, and tournaments with a Central Broadcaster who composites incoming Spout Put feeds, mixes audio, and rebroadcasts one unified Browser Source back to every participant."
---

# Large Event & Hub-and-Spoke Collabs

In a standard peer-to-peer collab, every streamer sends to—and receives from—every other streamer (`full mesh`). That works great for 2–4 friends, but breaks down quickly for **6, 10, or 20+ person events** such as panels, podcasts, game shows, tournaments, concerts, and charity marathons.

Using **Spout Put** in a **hub-and-spoke (Central Broadcaster)** layout solves this cleanly: every participant sends **just one stream** to a dedicated Central Broadcaster, who assembles the entire show in OBS Studio and sends **one unified program stream** back to everyone as an ordinary OBS Browser Source.

---

## Why Hub-and-Spoke Beats Full-Mesh for Large Events

```mermaid
flowchart LR
  G1["Participant 1 (Spout2 + Mic)"] -->|"1× SBS Stream"| CB["Central Broadcaster OBS (Assets, Masks, Mixing, Transitions)"]
  G2["Participant 2 (Spout2 + Mic)"] -->|"1× SBS Stream"| CB
  G3["Participant N (Spout2 + Mic)"] -->|"1× SBS Stream"| CB
  CB -->|"Spout Put Program Return (16:9, Alpha Packing: Off)"| R1["Participant 1 OBS (1 Browser Source)"]
  CB -->|"1 Unified Program Stream"| R2["Participant 2 OBS (1 Browser Source)"]
  CB -->|"1 Unified Program Stream"| R3["Participant N OBS (1 Browser Source)"]
```

| Aspect | Full-Mesh P2P (`Everyone ↔ Everyone`) | Hub-and-Spoke (`Central Broadcaster`) |
| --- | --- | --- |
| **Uploads per participant** | `N − 1` streams (a 10-person collab forces every guest to upload 9× streams) | **1 stream** to the Central Broadcaster only |
| **OBS Browser Sources per guest** | `N − 1` separate unpacked sources to position and maintain | **1 single `16:9` Browser Source** (no shader or Lua script needed on guests' receivers) |
| **Overlays, stingers & assets** | Every streamer must download, update, and trigger matching assets manually | **100% centralized**—only the producer holds the stage art, masks, stingers, and scoreboards |
| **Scene cuts & transitions** | Virtually impossible to synchronize cuts across 8+ channels | **Instant, synchronized cuts**—one producer switches cameras, spotlights speakers, or triggers reveals |
| **Audio balance** | Every guest hears/mixes everyone differently on their own stream | **Broadcast-grade mix**—producer balances, EQs, gates, and ducks every participant once |
| **Viewer experience across channels** | Every streamer's broadcast looks slightly different or out of sync | **Identical main broadcast** across every participating channel |

---

## What a Central Broadcaster Unlocks

Because every participant's transparent Spout2 feed arrives in the Central Broadcaster's OBS as an independent transparent layer, the producer has full television-style broadcast control:

* **Layered stages & desk masking:** Place PNG/video foreground elements (podcast desks, game-show podiums, arcade cabinets, concert stages) *in front of* participants' avatars so guests sit convincingly inside the set—with zero green-screen spill.
* **Dynamic spotlights & picture-in-picture:** Cut seamlessly between full-panel grid scenes, 1v1 debate layouts, gameplay + corner-avatar views, or winner spotlights without guests touching a single hotkey.
* **Unified lower-thirds, scoreboards & timers:** Run live trivia graphics, charity donation tickers, or tournament brackets in one place so nobody has outdated assets.
* **Centralized audio mastering:** Guests can send their microphone directly through Spout Put alongside their avatar, letting the producer apply per-guest **EQ, compression, noise suppression, and loudness normalization** inside OBS—and mute coughs or background noise cleanly before the program goes out.

---

## Step-by-Step Setup

{% tabs %}
{% tab title="Participants (Guests)" %}

Participants only need to send **one** transparent feed to the producer and drop **one** Browser Source into their own OBS scene.

{% stepper %}
{% step %}

### Send 1 transparent avatar feed to the producer

1. Open Spout Put, choose **`Spout2 (avatar apps)`**, and select your active avatar sender (`VTubeStudioSpout`, `Warudo`, `VSeeFace`, `VNyan`).
2. Keep **Alpha** unchecked and **Alpha Packing** set to **`Side-by-side horizontal (2x width, unpack at receiver)`**.
3. Pick the resolution your producer requested:
   * **`Avatar overlay` (`1280×720` @ `30 fps`, `2,500–4,000 kbps`)** — recommended for **6+ person panels** where each avatar occupies part of the stage; uses less than half the decoder load of 1080p SBS.
   * **`Balanced` (`1920×1080` @ `30 fps`, `6,000 kbps`)** — best for featured hosts or full-screen spotlights.
4. Enter a unique **`Stream / URL`** and **`Password`**, click **`Copy Link`**, DM that link **only to the Central Broadcaster**, and click **`GO LIVE`**.

{% endstep %}

{% step %}

### Send your microphone via Spout Put (if producer mixes audio)

If the Central Broadcaster is mixing event audio inside OBS:

* Select your mic under **`Microphone / Input`** (leaving **`Audio → Audio Source`** on `No audio` unless you are also sharing game/app sound).
* Keep the **`Mute`** button handy if you need to cough or step away, and verify your mic levels in Spout Put's audio meter.

{% endstep %}

{% step %}

### Add the Central Broadcaster's single Program Return source in OBS

1. In OBS **Sources**, click **`+` → `Browser`**, name it `EventMainFeed`, and paste the single `https://vdo.ninja/?view=...` URL from the producer.
2. **Do NOT use `setup-spout-put.lua` or `sbs-alpha-unpack.shader`**—the assembled program stream is an ordinary non-transparent `16:9` feed.
3. Set **Width** to `1920`, **Height** to `1080` (or `1280 × 720`), match **Use custom frame rate** to the producer's FPS (`30` or `60`), and check **`Shutdown source when not visible`**.
4. Leave the Browser Source's OBS Audio Monitoring set to **`Monitor Off`** (see the audio echo warning below), and optionally layer your own personal Twitch/YouTube chat or sub alerts on top.

{% endstep %}
{% endstepper %}

{% endtab %}

{% tab title="Central Broadcaster (Producer)" %}

The Central Broadcaster ingests every guest's transparent avatar, composes and mixes the show in OBS, and rebroadcasts the finished program back to every guest via a second Spout Put instance (or dedicated production PC).

{% stepper %}
{% step %}

### Ingest every participant (Built-in Spout Receiver or Browser Sources)

* **Windows Producers (recommended for 2–16 guests):** Paste guests' links into Spout Put's **Receive** tab (expandable up to **16 cards**; each active card runs a dedicated hardware decoder and publishes a Spout2 sender), then click **Setup all in OBS / Streamlabs**. The [December 2026 benchmark report](https://github.com/Pilot-Chaos/Spout-Put/blob/main/docs/benchmarks/v0.3-2026-12-07/README.md) compares 5 live Spout Receiver feeds with 4 OBS Browser Sources, and duplicating guest Spout sources across stage scenes is nearly free.
* **OBS Browser Source fallback (or macOS/Linux & 16+ guest grids):**
  1. Load **[`setup-spout-put.lua`](https://github.com/Pilot-Chaos/Spout-Put/blob/main/receiver/obs/setup-spout-put.lua)** in OBS via **`Tools → Scripts`**.
  2. Paste each guest's Spout Put link and give each a clear **Input name** (`GuestOne`, `GuestTwo`, etc.) inside the dedicated **`Spout-Put`** scene.
  3. Double-click each Browser Source in OBS to **match its FPS (`30` or `60`) to the guest's sender FPS** and check **`Control audio via OBS`** if guests are sending audio through Spout Put.

{% endstep %}

{% step %}

### Build your stage scenes, masks, and audio mix

1. Add each guest's unpacked Browser Source (`<name>1080` or `<name>720`—remember the suffix matches *your* OBS canvas) into your stage scenes via **`+ → Browser → Add Existing`** (or Copy → Paste Reference).
2. Layer foreground desk/frame graphics *above* the guest sources to mask lower bodies naturally, and configure stinger transitions, lower-thirds, and overlays.
3. In the OBS **Audio Mixer**, balance each guest's fader and add per-guest filters (Noise Suppression, Compressor, Limiter, EQ) so everyone sits at a consistent broadcast volume.

{% endstep %}

{% step %}

### Rebroadcast the assembled OBS program via Spout Put

Send the finished OBS **Program** output back out using Spout Put:

1. **Capture OBS Program:** Either enable the OBS **Spout2 Output** plugin (and pick it under **`Type: Spout2 (avatar apps)`**) **or** right-click the OBS Program preview → **Windowed Projector (Program)** and capture it with **`Type: Window`** (keep the projector un-minimized on a monitor or behind another window).
2. **Audio:** Under **`Audio → Audio Source`**, route your mixed OBS program audio (for example via a dedicated virtual audio cable or OBS monitor device) so all guests receive the balanced show audio without capturing raw Discord echo.
3. **Encoding settings (Normal `16:9`):**
   * Set **`Alpha Packing`** to **`Off`** and leave **`Alpha`** unchecked.
   * Set **`Resolution`** to `1920x1080` at **`30 fps` (`4,000–4,500 kbps`)** or **`60 fps` (`6,000 kbps`)** using **AV1** or **H.264**.

{% endstep %}

{% step %}

### Share one return URL and go live

1. Enter a unique **`Stream / URL`** and **`Password`** for the event return feed, click **`Copy Link`**, and distribute that single URL to every participating streamer.
2. Click **`GO LIVE`**. Every participant's OBS Browser Source pulls the identical assembled show (`File → Copy Share Link` copies it again anytime while live).

{% endstep %}
{% endstepper %}

{% endtab %}
{% endtabs %}

---

## Audio Routing & Echo Prevention

{% hint style="warning" %}
**Preventing delayed voice echo on live events:**
1. **Keep real-time banter in a voice room (Discord / TeamSpeak):** Video encoding and WebRTC transport add slight latency compared to voice chat. Participants should talk to each other in Discord for snappy timing, **not** by listening to the rebroadcast Browser Source.
2. **Set `EventMainFeed` to `Monitor Off` in OBS:** Guests should keep **Audio Monitoring** set to **`Monitor Off`** on the incoming program Browser Source so the mixed audio goes cleanly to their Twitch/YouTube stream output without playing back into their headphones a beat later.
3. **Avoid double voices on guest streams:** If a guest's Twitch/YouTube stream plays the producer's mixed audio from `EventMainFeed`, that guest **must mute Discord's output inside their own OBS Audio Mixer**—otherwise their viewers will hear every partner twice.
{% endhint %}

---

## Multi-Tab Guest Feeds (Speedruns, Art Battles & Multi-POV)

Because Spout Put's zero-copy Window capture pipeline keeps CPU/RAM overhead low and **Multistream Sender Tabs** isolate each stream in its own worker process, competitors and panelists can click **`+ New sender`** inside **one Spout Put window**—sending both their transparent avatar **and** a live game or creative program straight into the Central Broadcaster's OBS for live scene integration.

| Send Tab | Source Type | Alpha Packing | Stream ID Example | How the Central Broadcaster Receives It |
| --- | --- | --- | --- | --- |
| **Tab 1 (Avatar)** | `Spout2 (avatar apps)` | `Side-by-side horizontal` *(legacy `Alpha` OFF)* | `Runner1Avatar` | Receive card (auto-unpacked Spout2) or `setup-spout-put.lua` (`<name>1080`) |
| **Tab 2 (Program / Game)** | `Window` | **`Off`** *(legacy `Alpha` OFF)* | `Runner1Game` or `Artist1Canvas` | Receive card (SBS **off**) or **Manual OBS Browser Source** (`1920×1080` or `1280×720`) |

### Event Recipes: Speedruns vs. Art Battles

* **Speedrun Competitions & Multi-POV Races:**
  * Each runner sends their game window at **`1920×1080` @ `60 fps` (`6,000 kbps`)**—or **`1280×720` @ `60 fps` (`3,500–4,000 kbps`)** for 4–8+ runner split-screen grids—with **`Audio → Audio Source`** set to **`Selected window/app audio`**.
  * The Central Broadcaster places every runner's game feed into a shared race layout alongside LiveSplit timers, overlays each runner's transparent avatar in the corner of their viewport, and **solos whichever runner's game audio is currently spotlighted** without any Discord voice bleed.
* **Art Battles & Co-Working Drawing Shows:**
  * Each artist sends their drawing program (Clip Studio Paint, Photoshop, Blender) at **`1920×1080` @ `30 fps` (`3,000–4,000 kbps`)** with **`Audio Source`** set to **`No audio`** so thin linework and UI text stay crisp.
  * The Central Broadcaster uses **`Alt`-drag cropping** in OBS to strip out each artist's menus/sidebars, framing pure drawing canvases side by side with transparent artist avatars reacting beside them.

{% hint style="info" %}
**Multi-instance tips for guests & producers:**
* **Keep the captured program un-minimized** on Windows (behind another window or on a second monitor works fine) and save Instance 1 and Instance 2 in separate **`Presets`** slots so nobody accidentally overwrites an ID.
* **Producer capacity math:** Every multi-instance guest adds **2 OBS Browser Sources** (`1` SBS avatar + `1` normal `16:9` program feed = `~1.5×` the decode load of an avatar alone, plus `~200–300 MB` VRAM per extra Browser Source). For example, an **8-runner speedrun race with avatars = 16 Browser Sources total**—well inside a flagship RTX 5080/5090 producer's capacity. Each runner still uploads **1× per instance** (`~8–12 Mbps` combined).
* See [Program & Window Screenshare](program-screenshare.md) for detailed Window-capture settings.
{% endhint %}

---

## Capacity & Bandwidth Planning for Large Events (Top-End Producer Rig)

When the **Central Broadcaster** runs flagship production hardware (such as an **RTX 5080 / RTX 5090** with `16–32 GB` VRAM and **dual NVDEC** engines, or an **RTX 4090** with `24 GB` VRAM) on high-speed symmetrical fiber, a single OBS machine can ingest and composite an entire multi-streamer broadcast without forcing guests down to low-res feeds.

### 1. Inbound Guest Capacity on Flagship GPUs

| Incoming Guest Format | Codec | Practical OBS Browser Sources *(RTX 5080 / 5090)* | Production Takeaway |
| --- | --- | --- | --- |
| **`3840×1080` (1080p SBS) @ `30 fps`** | **AV1** / **HEVC** / **H.264** | **~24–28** *(AV1)* · **~28–32** *(HEVC/H.264)* | Every guest in a 10–20+ person show can send full `1080p` alpha so anyone can be cut to full-screen spotlight without losing sharpness. |
| **`3840×1080` (1080p SBS) @ `60 fps`** | **AV1** / **HEVC** / **H.264** | **~14–16** *(AV1)* · **~16–18** *(HEVC/H.264)* | Keeps full `1080p60` motion for mid-sized panels, concerts, or dance/3D showcases. |
| **`2560×720` (720p SBS) @ `30 fps`** | **AV1** / **HEVC** / **H.264** | **~40+** | Massive ensemble panels and tournament brackets where avatars stay in grid cells. |
| **`2560×720` (720p SBS) @ `60 fps`** | **AV1** / **HEVC** / **H.264** | **~24–28** | High-guest-count shows that still want `60 fps` motion. |

* **Where the real limit sits on flagship hardware:** With `16–32 GB` of VRAM and dual video decoders, neither VRAM nor video decode silicon is the first wall—**OBS Browser Source overhead (`obs-browser-page`)** is the primary bottleneck once you pass ~20–30 simultaneous Browser Sources. Using Spout Put's **Built-in Spout Receiver** for up to 16 incoming streams eliminates `obs-browser-page` overhead inside OBS completely.
* **Keep a 20+ guest show silky smooth:**
  * Match every Browser Source's **FPS** property strictly to the guest's sender FPS (`30` vs `60`) to avoid extra unnecessary frame copies.
  * Keep **`Shutdown source when not visible`** checked so backstage or eliminated contestants drop off the render thread and video decoder until brought onto stage.
  * See the full per-GPU breakdown in [GPU Capacity Matrix & Calculators](../encoding-and-planning/hardware-capacity-and-calculators.md), or model your lobby directly in the [Simple Bandwidth Calculator](https://pilot-chaos.github.io/Spout-Put/bandwidth-calculator.html) and [Advanced Collab Planner](https://pilot-chaos.github.io/Spout-Put/collab-planner.html).

### 2. Outbound Program Return Bandwidth (Symmetrical Fiber)

Because the Central Broadcaster's outgoing program rebroadcast uses **`Alpha Packing: Off`**, it sends a standard non-transparent `16:9` stream (`4,500–6,000 kbps`) rather than double-wide SBS. On a `500 Mbps–1 Gbps` symmetrical fiber connection, direct P2P fan-out scales easily:

* **10 guests @ `1080p60` (`6,000 kbps`):** **`60 Mbps`** total upload
* **20 guests @ `1080p60` (`6,000 kbps`):** **`120 Mbps`** total upload
* **30 guests @ `1080p30` (`4,500 kbps`):** **`135 Mbps`** total upload

{% hint style="tip" %}
**Scaling to 30–50+ re-streamers (or non-fiber venues):** Use Spout Put's **`Advanced → Output`** (`WHIP`, `SRT`, or `RTMP`) to push the assembled program **once** (`~6 Mbps`) to a relay/media server so guests pull from the relay instead of the producer's upload pipe. For international guests on direct P2P, enable **`Live Tweaks → Pace outgoing`** and set **`Send buffer length`** starting at `50 ms` (up to `250 ms`) to smooth long-haul bursts.
{% endhint %}
