# SBS Alpha Packing — Receiver Side

This folder holds the receiver-side half of the Side-By-Side (SBS) alpha packing
format: an OBS shader that unpacks colour and alpha from a single packed video
frame. It exists because VDO.Ninja and the VDO.Ninja OBS native receiver have no
packed-alpha mode — their only alpha convention is dual-track VP9
(`vp9-dualtrack-v1`). Packing alpha into ordinary pixels makes transparency work
through a plain browser viewer instead, which is what an OBS Browser Source is.

Read `docs/sbs-alpha-packing-research-2026-10-08.md` for the research that led
here, including why the dual-track path was set aside.

## Status

| Side | State |
| --- | --- |
| Receiver (this folder) | **Working.** The SBS unpack restores transparency and has done so in every test the operator has run |
| Publisher (`native-qt`) | **Implemented** — `Alpha Packing` in the advanced settings (`video/alphaPacking`) or `--alpha-packing=side-by-side-horizontal` on the command line |

The publisher packs the frame, so the geometry and the straight-alpha contract below are
what the app actually writes — a measured run had the wire at 3840x1080 with `bytesOut`
exactly NV12 at that size, and the live diagnostics report `alpha_packing =
side-by-side-horizontal` with `encode_width = 3840` against a 1920 source.

**Do not confuse this with the legacy dual-track alpha route, which is the one that has
never worked.** The advanced settings carry two separate controls: the row labelled
**"Alpha"** whose checkbox reads *"Enable alpha workflow (experimental)"* is the
**dual-track VP9 alpha track**, and the **"Alpha Packing"** dropdown is this route.
A browser source cannot composite a separate alpha track at all (VDO.Ninja documents
this), which is why that checkbox appears to do nothing at the receiving end; the two
are mutually exclusive and picking packing clears it automatically
(`native-qt/src/ui/main_window.cpp:2729-2731`). Everything below is about the packing
route.

### If the unpack ever misbehaves

Not a to-do list — the route works — but the checks that localise a fault, in order:

1. **Is the filter's alpha reaching the scene at all?** Replace the shader's body with
   `return float4(0, 0, 0, 0);` and press **Reload effect** in the filter's properties.
   If the source disappears, the filter's alpha does reach the composite and the fault
   is in the unpack maths. If the picture does not change, the filter is not in the
   composite path at all — wrong source, disabled filter, or a shader that failed to
   compile (which renders nothing, not opaque).
2. **Premultiplied or straight?** OBS hands filters **premultiplied** alpha — see
   [obs-shaderfilter PR #36](https://github.com/exeldro/obs-shaderfilter/pull/36) and
   [issue #39](https://github.com/exeldro/obs-shaderfilter/issues/39) — and this shader
   expects **straight** alpha by contract. Try `unmultiply` both ways; a dark or haloed
   edge that follows the toggle is this, not the unpack.
3. **A grey veil rather than a cut-out?** The mask half is BT.601 **limited-range**
   luma: the packer writes alpha 0 as 16 and alpha 255 as 235, so if the receiver
   treats the stream as full range the derived alpha can only reach about 6%..92% —
   never fully transparent. The `limited_range` setting is there for exactly this.
   Note the sender is *not* the suspect here: a fully transparent source pixel is
   forced to black before packing, which is the fix for
   [obs-shaderfilter #30](https://github.com/exeldro/obs-shaderfilter/issues/30).
4. **Check which layer you are looking at.** A direct Spout source and the unpacked
   stream show the same picture; if an unfiltered source sits above the unpacked one,
   the pattern underneath can never be seen and the opacity being observed may belong
   to the wrong layer.

### The browser source must be set to shut down when it is not visible

Keep **Shutdown source when not visible** ticked, and do not treat it as a resource
preference. Left unchecked, the browser source **registers as a peer** to any Game
Capture instance still using the same room, stream id and password. The sender then
counts and fans out to those **ghost peers**: they pollute any reading taken from the
sender — its peer list, its diagnostics, its send-side load — and they cost the
receiver's machine resources for a stream nobody is watching. A ghost peer is created
whenever an old browser source stays alive, so a measurement or a diagnosis taken while
one exists is suspect.

Two consequences worth knowing: the receiving source must be **visible in the live
scene** while anything is being measured (a shut-down source renders nothing, so its
numbers mean nothing), and a stale peer in the sender is a reason to distrust the
sender's own peer count rather than a bug in it.

What the research did establish, so nobody re-derives it: an OBS Browser Source does
carry real alpha into the scene and a filter on it can write new alpha. VDO.Ninja's
"browser sources do not composite the separate alpha track" is a statement about the
VP9 dual-track route only.

## The wire convention

One encoded video frame carries both colour and alpha, doubling the width:

```
encoded frame = 2W x H          (a 1920x1080 source encodes as 3840x1080)

  +------------------------------+------------------------------+
  |  LEFT half                   |  RIGHT half                  |
  |  W x H                       |  W x H                       |
  |                              |                              |
  |  colour, STRAIGHT alpha      |  alpha mask, greyscale       |
  |  normalized by the publisher |  R = G = B = alpha           |
  |  transparent areas are black |  chroma neutral (U = V = 128)|
  +------------------------------+------------------------------+
```

Rules the publisher must satisfy for this shader to work:

1. **Colour is STRAIGHT (unassociated) alpha.** The publisher normalizes: it
   detects whether the Spout sender is premultiplied and un-premultiplies only
   when it is, so the wire format is unambiguous and the receiver does no colour
   maths at all for a current stream. **Do not assume one state:** premultiplication
   is a property of the individual sender, not a Spout convention — the same
   conclusion `docs/sbs-alpha-packing-research-2026-10-08.md` reached, and the
   reason the publisher normalizes rather than assumes. Measured violations of
   `max(R,G,B) <= A`, which premultiplied data can never produce, are 227,371 on
   the hard-matte capture, 11,233,518 on the soft-particle capture, and 56,543 in
   the original live `spout_record --sender=Warudo` sample. Warudo therefore sends
   straight alpha already and the conversion is a no-op for it. VSeeFace, Animaze
   and VTube Studio were never measured; an older plan document
   (`vp9-alpha-plan.md`, Risk 3 and its appendix) asserted that Spout senders are
   premultiplied — that claim was never measured and is false for at least Warudo.
2. **Alpha goes in all three colour channels of the right half** (`R = G = B`),
   not only in luma. This keeps the mask intact through 4:2:0 chroma
   subsampling: the mask survives in luma at full resolution and the chroma
   planes stay neutral.
3. **No squish.** Both halves are full resolution. Do not halve each half's
   width to keep the packed frame at W x H — that costs horizontal detail in
   both colour and alpha, and it is a scaling loss rather than a compression
   one.
4. **Tag the range consistently.** The shader defaults to assuming the browser
   has already expanded limited-range video to full-range RGB, which is what
   Chromium does for a correctly tagged stream. If the mask arrives still
   compressed into 16–235, switch on "Expand limited-range alpha".
5. **No codec alpha support is needed.** Because alpha is ordinary pixels, the
   packed stream works with H.264, HEVC, AV1, or VP9 — codec choice is
   independent of packing. The dual-track VP9 alpha machinery must be *inactive*
   in packed mode (no `video-alpha` m-line), and the packed stream can use a
   normal GOP instead of the all-keyframe requirement that dual-track pairing
   forces.

### Why horizontal rather than vertical

Horizontal (`2W x H`) and vertical (`W x 2H`) stacking carry identical pixel counts, and a
direct measurement found **no material quality or throughput difference** between them:
colour-half VMAF moved by at most 0.08 and throughput stayed inside run-to-run noise, because
the layout is constant over time so inter-frame prediction — the dominant bit consumer — is
essentially unaffected. Layout is therefore a free choice, and it was made on decoder grounds:

- **Width budget.** A 1920x1080 base packs to 3840x1080 horizontally or 1920x2160 vertically.
  Both fit a 4096x2160 decoder envelope, but horizontal has margin on both axes while vertical
  sits exactly on the height limit. It also keeps the packed width at 3840, which still fits
  H.264 NVENC's 4096-wide ceiling; a 2560-wide base would pack to 5120 and fail as horizontal (its
  vertical form, 2560x2880, fits the width but not the 2160 height envelope).
- **CTU alignment.** The horizontal seam is a whole number of 64-px CTU columns: a 1920-wide half is
  30 such columns, and the packed 3840-wide frame is 60, so the seam at x=1920 lands on a CTU column
  boundary. A vertical seam at y=1080 cuts through a CTU row instead. Measured as immaterial under
  frame-level CBR, but it is a small structural reason to prefer horizontal.

Note that the two layouts are **not** interchangeable from a level-conformance standpoint even
though pixel counts match, and no decoder-side or level-conformance testing was done for
either — only NVENC behaviour at 3000 and 12000 kbps on the reviewed host.

## OBS setup

**Requirement:** the [obs-shaderfilter](https://github.com/exeldro/obs-shaderfilter)
plugin by Exeldro. The stock OBS install has no user-defined shader filter.

1. Select the source showing the packed stream (normally an OBS **Browser
   Source** playing the VDO.Ninja viewer page).
2. **Filters** → add **User-defined shader**.
3. Either paste the contents of `sbs-alpha-unpack.shader` into the shader text
   box, or enable **Load shader text from file** and point it at the file.
4. Leave **Use Effect File (.effect)** *disabled*. This is a `.shader` file
   containing only a pixel shader; the plugin supplies the vertex shader and the
   standard uniforms.
5. **Crop the left half.** A shader filter cannot change a source's dimensions,
   so the filter renders a 2W x H result whose right half is transparent. Crop
   the source to the left half with OBS's built-in crop (hold **Alt** and drag a
   source edge, or use Transform → Cropping), or add a **Crop/Pad** filter
   *after* the shader.

Filter order matters: **Browser Source → SBS Alpha Unpack → crop.**

### Verifying it works

Use the **Debug view** dropdown before you judge colours — it removes almost all
of the guesswork:

| Debug view | What you should see | If it looks wrong |
| --- | --- | --- |
| `Alpha mask only` | The avatar silhouette as hard black and white, no colour | Transparent background reading **grey** instead of black means the range is compressed → enable **Expand limited-range alpha**. A vertically or horizontally offset silhouette means the video does not fill the Browser Source (see below). |
| `Colour half raw (as transmitted)` | The colour half unmodified — no fade, no premultiply, alpha forced to 1 — with the right half repeating it, so the avatar appears on whatever flat background the sender wrote under zero alpha (normally **black**). Edge pixels show their **unassociated colour at full opacity**: the shipped format is straight alpha (`receiver/sbs-alpha-unpack.shader:11-13, 143-150`, where the debug view returns the sampled colour with `1.0` alpha and no maths), so this view does not darken or fade edges the way a premultiplied colour half would. | A visible band or seam at the split, or a colour half that *does* fade to black toward its transparent regions, means the split point is off or the source is premultiplied (pre-normalization) — re-check with `Normal` and the **Un-premultiply colour** toggle. Non-black background here is normal if the sender left colour under zero alpha. |
| `Normal` | Avatar with correct transparency and no dark fringe | Dark or muddy edges → enable **Un-premultiply colour** (the stream predates publisher normalization). Bright halos → it is wrongly enabled, which is the failure mode when straight data is divided by alpha. |

### The Browser Source must fill the frame

The shader assumes the packed video occupies the **entire** Browser Source
texture, with UV `(0,0)`–`(1,1)` mapping to the packed frame. A Browser Source
renders a whole web page, so this is not automatic.

Make it true by sizing the Browser Source to the packed aspect ratio and using
VDO.Ninja's clean-output parameters so the video fills the viewport with no page
margin, no letterboxing, and no scrollbars. For a 3840x1080 packed stream that
aspect is **32:9**; a 1920x540 Browser Source is a convenient size.

If the video cannot be made to fill exactly, the **Split point** slider absorbs a
small horizontal error, and a silhouette that sits offset in the debug view tells
you the alignment needs fixing at the source.

## Troubleshooting

- **Nothing renders at all.** OBS gives no error message for a shader compile
  failure — you just get an empty source. Check **Help → Log Files → View
  Current Log** for the effect parser output. A common cause is pasting the file
  while "Use Effect File (.effect)" is enabled.
- **Hard cut-out edges look chunky.** That is the mask's own precision, not the
  shader: 8-bit limited-range luma gives 219 alpha levels. See
  `docs/sbs-alpha-packing-research-2026-10-08.md` §4.5 and the measured alpha
  tables in §5.1.
- **Edges look soft or smeared only in motion.** That is encoder artifact on the
  alpha half, not a shader bug. Fine hair and semi-transparent regions are the
  first things any codec degrades.

## A note on the OBS colour space

OBS's own "Apply alpha in linear space" option exists for image sources and is
not equivalent here. This shader deliberately does its arithmetic on the values
OBS hands it and lets OBS handle colour space. If you later find a gamma
mismatch at soft edges, that is the place to look — not the packing convention.
