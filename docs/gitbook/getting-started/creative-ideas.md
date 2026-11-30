---
description: "Creative ways to use Spout Put—produced talk shows and tournaments, multi-instance sharing, VTuber + face-cam collabs, matching OBS filter looks, and trusted-friend pop-ins."
---

# Creative Ideas & Collab Showcase

Because **Spout Put** sends lightweight, transparent GPU-packed video straight into standard OBS Browser Sources, you are not limited to basic side-by-side avatar calls. Here are practical, creative ways VTubers and streamers put Spout Put to work on stream.

---

## 1. Host-Produced Collabs (Small Talk Shows to Full-Scale Events)

Instead of making every guest download overlays, sync transitions, or decode `N − 1` streams:

- **2–3 Person Talk Shows & Podcasts:** A Host captures their own avatar locally, receives 1–2 transparent co-hosts in full `1080p`, assembles a clean stage scene with foreground desks, masks, topic clips, and camera cuts, and returns the assembled show back to each co-host as a single Browser Source—leaving everyone free to layer their own sub alerts on top. See [Small Produced Collabs (Talk Shows & Podcasts)](../setup-guides/small-produced-collabs.md).
- **6–30+ Person Panels, Game Shows & Tournaments:** One Central Broadcaster pulls every guest's transparent avatar onto a shared stage, mixes all audio in OBS, and rebroadcasts one synchronized main stream back to every channel. See [Large Event & Hub-and-Spoke Collabs](../setup-guides/large-event-collabs.md).

---

## 2. Share More Than Just an Avatar (Multi-Instance Spout Put)

Because Spout Put's zero-copy Window capture keeps CPU/RAM overhead low and typically uses under **3% 3D GPU engine** on tested hardware, you can open **multiple Spout Put windows at the same time** on one PC—each with its own `Stream / URL`:

- **Art Battles & Co-Working Drawing Streams:** Send your transparent VTuber avatar in Window 1 (`Spout2`, SBS packing) and Clip Studio Paint / Photoshop / Blender in Window 2 (`Window`, `Alpha Packing: Off`). Hosts or partners can `Alt`-crop your toolbars away so viewers see clean drawing canvases beside reacting avatars.
- **Head-to-Head Speedrun Races & Multi-POV Gameplay:** Send both your transparent avatar and your live game feed (`Selected window/app audio`), letting a race producer frame split-screen gameplay alongside LiveSplit timers and solo whichever runner's game audio is spotlighted.
- **Multi-Angle 3D Studio Cuts (Warudo / VNyan):** Publish two different Spout2 cameras from one 3D scene (_Bust Cam_ + _Full-Body / Hand Cam_) through two Spout Put instances so a producer can cut camera angles live.

See [Program & Window Screenshare](../setup-guides/program-screenshare.md) for Window-capture tips.

---

## 3. Seamless VTuber + Face-Cam Streamer Collabs

Spout Put makes mixed **VTuber + IRL / face-cam** collabs effortless without green screens in either room:

- **VTuber senders** use `Spout2 (avatar apps)` with **`Alpha Packing: Side-by-side horizontal`** + `setup-spout-put.lua` so their avatar drops cleanly into the face-cam partner's room or gameplay scene.
- **Face-cam / IRL partners** use `Camera / Webcam` with **`Alpha Packing: Off`** and are added manually as a normal OBS Browser Source—perching a tiny transparent VTuber right on the face-cam streamer's desk, or framing both side by side in a shared studio overlay.

See [Webcam Setup (Non-Transparent)](../setup-guides/webcam.md) for camera settings.

---

## 4. Keep a Consistent Visual Look Across Guests (Copy & Paste OBS Filters)

Every unpacked Spout Put partner source in OBS behaves just like your own local avatar source—meaning you can copy your signature visual styling across everyone in the scene:

1. Right-click your own local avatar source (or another styled partner source) in OBS → **`Copy Filters`**.
2. Right-click the incoming unpacked partner Browser Source (`<name>1080` or `<name>720`) → **`Paste Filters`**.
3. Now everyone shares identical **outline shaders, drop shadows, color grading / LUTs, glow effects, retro CRT/VHS shaders, or audio-reactive bounce filters**—making a group of avatars from different apps look like they belong in the same cohesive world.

{% hint style="warning" %}
**Check your OBS filter stack order!** Keep **`SBS Alpha Unpack`** at the **top** of the filter list (above outline shaders, drop shadows, LUTs, or crop filters). If a stylistic shader sits _above_ `SBS Alpha Unpack`, it will run on the raw double-wide `32:9` packed frame instead of the cleanly unpacked transparent avatar.
{% endhint %}

---

## 5. Trusted-Friend "Pop-Ins", Cameos & Jump Scares (Persistent Sources + Presets)

Because an active OBS Browser Source stays completely transparent until a sender actually starts streaming, you can set up a **persistent cameo channel** for close, trusted friends:

1. **Leave the source active in your live scene:** Add a trusted friend's unpacked Browser Source (`<friend>1080`) into your main OBS scene and keep it visible (`Control audio via OBS` enabled if you want surprise audio/voice/SFX). While your friend is offline, nothing shows on screen and zero video bandwidth is used.
2. **Save a one-click Connection Preset on their end:** Your friend saves your pop-in `Stream / URL`, `Password`, and encoding settings into one of their **`Spout Put Live`** slots (`Save preset...`, up to **24 DPAPI-encrypted slots**, recalled instantly with **`Ctrl+1`–`Ctrl+9`**).
3. **Instant live cameos:** Whenever the moment is right—a bit-redeem interruption, birthday ambush, backseat-gaming cameo, or full-volume jump scare—your friend presses their hotkey, clicks **`GO LIVE`**, pops straight onto your broadcast with full transparency and audio, and disappears cleanly as soon as they stop streaming.

{% hint style="info" %}
**Pop-in safety & cleanup tips:**

- Only leave persistent pop-in sources open for **trusted friends** who already have your stream password and know your stream rules.
- Still keep **`Shutdown source when not visible`** checked on the Browser Source so the WebRTC peer connection closes automatically whenever you switch to BRB, Starting Soon, or offline scenes.
  {% endhint %}

---

## 6. More Ideas to Try

- **Live Animated Reactive Overlays (Discord-Fuji Upgrade):** Use Spout Put's **`Avatar overlay`** preset (`1280×720 @ 30 fps`, `2,500 kbps`) to keep friends' live, fully tracked VTuber models reacting in the corner during casual gaming hangouts—replacing static PNG reactive icons with real-time facial tracking and physics.
- **Dual-PC Transparent Avatar Offloading (`Host Only (LAN)`):** Run VTube Studio or Warudo on your gaming/tracking PC and send your transparent Spout2 avatar over local gigabit Ethernet to a dedicated OBS streaming PC—switching **Room settings → ICE Mode** to **`Host Only (LAN)`** so frames stay strictly on your home network with zero capture-card green screen.
- **Watch-Along "Cinema / Couch" Sets:** Place 2–4 unpacked transparent avatars behind a foreground couch, theater seats, or campfire PNG overlay so everyone sits inside one cozy watch-along room.
