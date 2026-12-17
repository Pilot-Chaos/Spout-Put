# Send-side native resolution ceiling and downscale filter

Deferred send-side work, separate from the receiver. Decisions from the user:

## Native sources (Spout, camera)

- Never upscale. The encoder resolution is the source native size or a lower
  selected resolution.
- If the source native size is not one of the seven presets, encode at the exact
  native even size; do not snap to a preset. Warn the user to select a native
  resolution in the source program if the size is out of norm.
- The resolution selector must not offer presets above the source native size,
  and a previously saved higher value must fall back to the native size with a
  warning.

## Per-source scaling rules

| Source | Upscale | Downscale | Filter |
| --- | --- | --- | --- |
| Spout SBS packed | no | yes, to the selected encoder resolution | existing SBS path only; **no shader change, no sharpening/bicubic** |
| Spout opaque | no | yes | filtering allowed (OBS bicubic) when scaling is greater than 10% |
| Camera | no | yes, native or lower | existing bilinear fit; **no additional downscale filter** |
| Window | yes | yes | aspect-fit black fill; fused OBS bicubic when scaling is greater than 10% |

- The SBS Spout path has produced excellent results in testing and must remain
  byte-identical; revisit only after extensive testing.
- Opaque Spout at 1:1 with a BGRA source uses a same-format `CopyResource` and
  skips the packer shader. The Spout sender format stays `B8G8R8A8_UNORM`; the
  measured senders (VTube Studio, Warudo, VNyan) all deliver that format, and
  OBS/Streamlabs consume it. SBS never uses the copy path.
- Window capture keeps aspect-fit black fill, never stretch.
- The 10% rule uses the larger horizontal/vertical scale deviation.
- The bicubic filter is fused into the packing path rather than added as a
  separate pass, and is bypassable through a shader/config argument for
  pixel-exact tests and legacy behavior. The bypass must not alter the SBS Spout
  path, which is always bypassed.

## Opaque packing shader

The opaque path may use the fused bicubic downscale; the SBS path must not.
The filter argument is per-source/config, defaulting to on only for window and
opaque-Spout scaling above 10%.

## UI

- Native sources show a locked native resolution and disable higher presets.
- Out-of-norm native sizes show a warning to pick a native resolution in the
  source program.
- Window capture keeps the seven presets and may select above the window size.

## Tests

- Spout SBS: no upscale, exact native or lower, shader bytes/path unchanged, no
  filter invocation.
- Spout opaque: no upscale, bicubic on downscale >10%, bypass argument honored.
- Camera: no upscale, existing bilinear fit, no extra filter.
- Window: upscale/downscale, aspect fit, bicubic >10%, bypass.
- Out-of-norm native size warning and exact even native encoding.
- Packed geometry still respects the codec limits from `packedGeometryFitsEncoder`.

## Open questions

- Confirm the exact bypass argument name/type (`filter=off` / `scaleFilter`).
- Confirm whether opaque-Spout filtering uses the same 10% threshold and OBS
  bicubic as windows.
