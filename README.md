# Game Capture

A free, open-source app for streaming games, app windows, and webcams to **VDO.Ninja and OBS**. Native Qt, hardware encoding, window audio capture, and shareable viewer links.

**Windows is stable. macOS is available as an experimental Apple Silicon beta.**

## Downloads

| Platform | Download | Status |
| --- | --- | --- |
| **Windows 64-bit** | [Installer](https://github.com/steveseguin/game-capture/releases/latest/download/game-capture-setup.exe) · [Portable](https://github.com/steveseguin/game-capture/releases/latest/download/game-capture-portable.exe) · [ZIP](https://github.com/steveseguin/game-capture/releases/latest/download/game-capture-win64.zip) | Stable / production |
| **macOS — Apple Silicon** | [Download Mac ZIP](https://github.com/steveseguin/game-capture/releases/download/macos-v0.2.64-beta.2/game-capture-macos-arm64-0.2.64-beta.2.zip) | **0.2.64 Beta 2 — Experimental** |

[Windows release notes](https://github.com/steveseguin/game-capture/releases/latest) · [Mac release notes, source & checksums](https://github.com/steveseguin/game-capture/releases/tag/macos-v0.2.64-beta.2)

[![Game Capture on macOS with a demo window selected and Go Live controls](docs/macos-app-screenshot.png)](https://steveseguin.github.io/game-capture/macos-guide.html)

*macOS experimental beta shown.*

## Quick start

1. Download the version for your computer. On Mac, extract the ZIP and move **Game Capture.app** to Applications.
2. Open the app, select a window or camera, and choose audio if needed. Grant capture permissions when prompted.
3. Enter a stream ID or paste a VDO.Ninja URL, then click **Go Live**.
4. Share the generated viewer link or open it in OBS.

### Windows

The production version supports Windows hardware encoders, Spout2 sources, optional OBS transparency, and additional output destinations including WHIP, SRT, and RTMP. See the [Windows guide](docs/windows-guide.md) for audio, output settings, and troubleshooting.

### Logs and crash reports

- Runtime logs are written to `%LOCALAPPDATA%\GameCapture\logs\game-capture-debug.log`. Each launch rolls the previous log aside to `game-capture-debug.1.log` (then `.2`, `.3`, and so on) rather than overwriting it, and the four most recent files, 512 MB each, are kept.
- On Windows, hard crashes write best-effort reports to `%LOCALAPPDATA%\GameCapture\crashes`.
- A crash report includes a small `.json` summary and a `.dmp` minidump. If startup or Go Live fails, attach the latest log and crash report when filing an issue.

### macOS beta

Apple Silicon (M-series) only, built for **macOS 14.2+**. Uses **Apple VideoToolbox** hardware H.264 or **x264** software H.264. The app is Developer ID signed and notarized. See the [Mac setup guide](https://steveseguin.github.io/game-capture/macos-guide.html) for installation, permissions, audio, and troubleshooting.

This is an early port with incomplete feature parity. Minimum-OS and clean-machine compatibility remain unverified; packaged workflows were tested on an M1 running macOS 26.4.1. See the [Mac testing status and open findings](docs/macos-beta2-validation-2026-10-17.md) before using it. [Unreleased candidate results](docs/macos-independent-receiver-2026-10-17.md) track ongoing improvements.

### Side-by-side (SBS) alpha packing

`Alpha Packing` is the third transparency mode, and the only one that needs **no VDO.Ninja receiver
plugin** — it carries alpha through an ordinary decoder, so any viewer can receive it. It needs no
`ffmpeg.exe` and no dual-track VP9. Unpacking is done at the receiving end by an OBS shader filter,
`receiver/sbs-alpha-unpack.shader`, which requires the third-party `obs-shaderfilter` plugin in the
receiving OBS; `receiver/README.md` has the wire convention and the OBS setup steps.

- **It is a global publish mode, not a per-viewer setting.** One encoded frame is fanned out to
  every HQ viewer, so each of them receives the packed frame — a 1920x1080 source is encoded as
  **3840x1080** (32:9), left half colour, right half a greyscale alpha mask. An HQ viewer that does
  not unpack it sees the mask beside the colour, and the LQ/room viewer keeps its normal 16:9
  opaque frame. Because the setting is global, it cannot be enabled for one viewer only.
- **Where to set it.** In the app, `Alpha Packing` in the advanced settings, stored under
  `video/alphaPacking`; from the command line, `--alpha-packing=<none|side-by-side-horizontal>`
  (`side-by-side` and `sbs` are accepted as aliases, and any other value means do not pack). Packing
  and the dual-track VP9 alpha workflow are mutually exclusive: enabling packing clears the alpha
  workflow regardless of argument order.
- **The colour half is straight (unassociated) alpha, normalised by the publisher.** The publisher
  decides per sender whether the source is premultiplied and un-premultiplies only when it is, then
  forces fully transparent pixels to black; the shader does no colour maths for a current stream.
  Premultiplication is a property of the individual sender, not a Spout convention.
- **Codec.** AV1 is the recommended default and is confirmed working in OBS Browser Source 32+;
  H.264 NVENC is the universal fallback. The ranking is content-dependent, so it is measured per
  capture rather than fixed: AV1 gave the best alpha fidelity of the three on the measured hard-edged
  capture, H.264 held the lowest worst-pixel alpha error on the soft-particle capture, and HEVC won
  the quality axes on the full-screen semi-transparency capture, where H.264 was worst on the alpha
  tail. Throughput is deliberately not summarised either — HEVC led all four arms where all three
  codecs were compared at 12000 kbps — so read the per-arm figures in
  `docs/sbs-alpha-full-transparency-validation-2026-10-08.md:316-341` rather than a ranking. Check
  which metric a recommendation rests on. H.264
  NVENC accepts at most **4096**
  pixels of width (`kMaxH264NvencWidth` in `native-qt/include/versus/video/encoder_output_config.h`),
  and packing doubles the width, so any base wider than 2048 cannot use H.264 NVENC at all — a
  2560-wide Warudo sender packs to 5120. With a **strict** encoder selection and **H.264 NVENC**
  chosen, Game Capture refuses that combination before starting the encoder instead of letting it
  fail as "No capable devices found". That is the only combination the guard rejects —
  `packedWidthFitsEncoder` returns false for **H.264 + NVENC above 4096** alone, so QuickSync, AMF
  and Software are not refused at that width. With the default **Auto** selection it
  does not refuse: it warns that the packed width exceeds the preferred encoder's limit and then
  falls back through the other hardware encoders to software H.264, which has no 4096-wide limit but
  is unlikely to hold real time at that width. HEVC and AV1 have no such limit.
  (Dated note 2026-10-08: this bullet's cited range and its throughput clause were both corrected
  without their own dated marker. The range read `:195-220` and is now `:316-341`; the clause
  previously said "no codec was fastest across the measured arms", which the per-arm table
  contradicts because HEVC led all four 12000 kbps arms. The guard enumeration immediately above was
  corrected in the same round: it previously implied that an explicit NVENC, QuickSync, AMF or
  Software selection refuses a packed width above 4096, when `packedWidthFitsEncoder` refuses
  **H.264 + NVENC** above that width alone.)
- **Straight-alpha contract and why horizontal.** Packing stacks the halves horizontally rather than
  vertically because it keeps the packed width at 3840 for a 1080p base, inside both a 4096-wide
  H.264 NVENC limit and the decoder's width budget, and puts the seam on a CTU column boundary
  (30 columns in a 1920-wide half, 60 across the packed frame). The two layouts were measured as
  quality-equivalent, so the choice is structural, not visual.
- **Bitrate.** Cost depends on the content, not just on how much soft alpha it contains: a hard-edged
  silhouette cutout costs almost nothing, soft particles and glows are the expensive case, and
  full-screen semi-transparency measured worse still — on that capture the alpha half was still not
  clean at 20000 kbps while VMAF reported 99.6 full-frame on the same encode. What drives the cost is
  how much of the frame is covered by intermediate alpha levels and how those levels are distributed;
  the share of partly-transparent pixels alone did not order the results. Treat those VMAF figures as
  relative only: the capture that produced them came from a recorder that silently lost about 43% of
  its frames, so no absolute VMAF number from it describes real-time 60 fps delivery — the per-pixel
  alpha measurements are unaffected. `Packed Bitrate` can auto-scale the
  selected bitrate by 1.5x for the roughly doubled pixel count. Measure your own content; the numbers
  behind this guidance are in
  [the validation reports](docs/sbs-alpha-packing-research-2026-10-08.md).
- **Frame rate: at a constrained bitrate, choose 30 fps — the earlier "keep 60 fps" guidance was
  wrong.** Corrected 2026-10-08 against the re-promoted full-transparency report's central finding,
  and marked here so the reversal is visible from the README alone.
  At a fixed bitrate 60 fps splits the same budget across twice as many frames, and every frame of a
  packed-alpha composite is a claim on that budget — the mask occupies half of every packed frame, so
  alpha fidelity and colour fidelity compete for the same bits. Measured on 1080p AV1 at matched
  bitrate, pixels off by 200+ alpha levels at 60 fps → 30 fps: 3000 kbps 92,361 → 7,891; 6000 kbps
  10,751 → 534; 12000 kbps 574 → 1; 20000 kbps 24 → 0. Pixels off by 100+: 1,230,642 → 242,577;
  390,836 → 29,037; 39,378 → 879; 3,403 → 4. The trade is therefore decisive at a low bitrate and
  inconsequential at a high one. A VMAF delta must **not** be used either to support or to attack
  this choice: VMAF, PSNR and SSIM are per-frame spatial metrics, structurally blind to judder and
  motion smoothness, which are the only things the extra frames buy — VMAF's 30-fps "win" is an
  arithmetic consequence of the fixed bitrate (twice the bits per frame), not an argument. What is
  genuinely traded away is temporal smoothness, an operator decision; the alpha-error figures above
  are measured directly. This is one host, one GPU and one avatar, so treat it as evidence for this
  content class rather than a universal law. Full working is in
  [the validation report](docs/sbs-alpha-full-transparency-validation-2026-10-08.md) and
  [the research notes](docs/sbs-alpha-packing-research-2026-10-08.md).

### Recording a real Spout sender

`spout_record` records a live transparent Spout sender — Warudo, VSeeFace, VTube Studio — to a
lossless, alpha-preserving file, so quality work can be measured on real content instead of a
synthetic fixture. Its source is `native-qt/tests/spout_record.cpp` and CMake builds it as the
`spout_record` target, which takes `--sender=<name>` (default `Warudo`), `--out=<file.mov>`,
`--fps=N`, `--seconds=N`, `--raw=<file.raw>`, `--ffmpeg=<path>` and `--list`. It links only
`SpoutLibrary_static`, so it needs neither Qt nor `Spout.dll` on `PATH`, and it uses the same
receive call as the shipped capture path. Two operating notes from the reviewed host: discover the
sender with a throwaway probe instance and release it before receiving, because probing on the
receiving instance stops `IsUpdated()` from reporting the first attach and the recording then times
out; and do not expect a true 60 fps recording, since a 12 s request at 60 fps produced 620 frames —
10.33 s of container timing, but recorded at about 51.7 fps effective, so the file plays roughly 14%
fast. Request `--fps=45` when elapsed time must match playback.
`spout_test_sender` is the synthetic sender used by the packaged workflows; `spout_record` is the
recorder for a real one.

### Codec compatibility and performance

The OBS plugin v1.1.68 native receiver supports H.264 and VP9. HEVC/AV1 encoding availability does not imply that this receiver can play them. Hardware codec support depends on the GPU and driver; check the selected encoder and runtime log instead of assuming a hardware path is active.

Explicit NVENC/QSV can fall below 30 FPS at 4K on the reviewed host. Auto/H.264 passed 4K30 there, but that result is not a guarantee for other hardware. See the [encoder/settings review](docs/obs-encoder-settings-validation-0.2.56-2026-09-07.md) for measured results and the [v0.2.60 packaged validation](docs/release-0.2.60-windows-validation.md) for the latest release coverage.

VP9 alpha is CPU-encoded and software-heavy because Game Capture encodes both the color video and a second alpha video track. The default VP9 settings already use libvpx realtime mode with the fastest `-cpu-used 8` setting. If the encoder overloads, lower output resolution/FPS first; `1080p30` or `720p60` are safer starting points than `1080p60`. Advanced users can use `FFmpeg Options` to override output options; for example, `-g 30 -keyint_min 30` can reduce all-keyframe cost, but recovery after packet loss or late joins may be slower.

## Help and development

- [Website](https://steveseguin.github.io/game-capture/gamecapture.html) · [Screenshots & demos](media-assets/README.md) · [Setup guide](https://docs.vdo.ninja/guides/using-game-capture-with-vdo.ninja)
- [Report an issue](https://github.com/steveseguin/game-capture/issues) — include your OS, source, encoder, and logs from **Help → Open Log Folder**. Remove credentials before sharing logs.
- [Local control API](docs/local-control-api.md) · [AI / MCP automation](docs/ai-control.md)
- [Build & validation guide](docs/developer-guide.md) · [Release playbook](docs/RELEASES.md) · [Local security guards](docs/development-security.md)
- [Contributing](CONTRIBUTING.md) — includes contributor license terms.

Free and open source under [AGPL-3.0](LICENSE).

Encoding: **[Illustrated settings guide: resolution, bitrate, WHIP and CPU/GPU costs](https://steveseguin.github.io/game-capture/encoder-guide/)** · [Default policy](docs/streaming-defaults.md).
