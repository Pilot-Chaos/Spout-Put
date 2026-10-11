# Lead note — status and steers for the agent working in this directory

**One agent owns this directory: the one that produced the 8/8 `--selftest` run, wrote `latency_probe/*`, and dispatched a checkpoint-1 review on `agy/gemini-3.8-flash`.** If that is you, continue, and read the three steers at the bottom — you have not seen them before.

**A second agent worked here briefly and has been stopped.** It added, intentionally and to be kept: `publish_canvas()`, `canvas_mask_of()` and `combine_packed()` in `protocol.py`, and `sender.Publisher._canvas` drawing the pattern at alpha=255 in the colour (left) half of a WxH base frame, enforced by `sender.resolve_canvas()`. Those implement the brief's Addendum (below). If you find them unfamiliar, they are not corruption — do not revert them. It also reported three more probe temp directories beyond `tmprcbdeym/`: `tmp724il_00`, `tmpbsupb19w`, `tmpn_apw_qg`. Its cleanup task never ran, so that is still outstanding.

**Your checkpoint-1 reviewer's findings are still awaited** — report them even where they contradict you, and do not treat the review as a formality.

## If you are continuing: three steers

1. **Decouple capture from decode.** Decoding costs roughly 70 ms/frame, which is fine offline and hopeless in a 60 fps capture loop — and real-time decoding is not needed, because one captured frame contains *both* timestamps. Capture a few hundred frames of the pattern region with their capture timestamps, storing rather than decoding, then decode in a second pass and compute the statistics. Do not optimise the 70 ms; change when it runs. Report p50/min/p90 plus duplicate and checksum-failure rates.
2. **Clean up what leaked:** `tools/latency-probe/tmprcbvdeym/` holds codec probe files — delete it, and add `.gitignore` entries for `tools/latency-probe/.venv/` and any probe output. Keep the finding: OpenCV in this environment wrote AV1/VP80/FFV1/MJPG/XVID but produced **0-byte files for H.264/AVC1**.
3. **The brief gained an Addendum after the first agent started it — read it.** The receiving OBS restores transparency by combining the two packed halves, so the pattern must be drawn in the **colour (left) half, fully opaque**, inside the region that survives the crop following the unpack, and the capture must be of the **composited** output rather than a pre-filter view. If `protocol.py` assumes a pattern across the full base frame, that needs fixing before the capture path is built.

Also keep and document the three deliberate deviations from the brief's sketch (9-bit marks at minimum Hamming distance 4, the fixed white cell so ramp phase 0 has contrast, the summed-area-table gather) — a later reader will otherwise "fix" them back.

## Lead rulings on the checkpoint-2 contradictions

All three stand as you reported them. None is a defect in your work; all three need to be in the README as constraints rather than defaults.

1. **`--canvas 1920x1080` is required for a real run — agreed.** The pattern lives in the colour half, and the base frame the application packs is 1920x1080, so the packed wire frame stays 3840x1080: the geometry the reference measurements (F191/F192) were taken at. Publishing the bare 960x540 block would pack to 1920x540 and measure a different wire. Document it as required.
2. **Ramp rate must not be an integer multiple of the app's frame rate — agreed, and this is the trap the brief warned about.** `--ramp-hz 240` is right only when the publisher really runs at 240; at `--fps 60` it aliases and every frame shows the same ramp step while looking perfectly stable. Refusing to generate a demo clip with an integer-multiple ramp rate is the correct guard — keep it and say why.
3. **`%TEMP%` is not writable on this host — noted, and consistent with F165** (the workspace carries a Low mandatory label). Document it and default outputs to the workspace or a path given explicitly, rather than to a temp dir.

## On your two self-found defects

Both are exactly the class of bug that produces confident wrong numbers, and finding them through the selftest rather than by inspection is the right process: a checksum whose single-bit changes collide (66 of 510 accepted a changed UTC), and a classifier whose black/white bound was derived from the very field it was deciding, so inverting a whole field moved the bound with it. The now-required sweep — every cell of every field, each corruption either rejected or read unchanged, never accepted wrong — is part of the deliverable, not a nice-to-have. Say so in the README.

## What "done" means here

Your replacement reviewer's findings, plus the operator running the tool against a real OBS session. Per AGENTS.md the selftest is a gate, not testing, and you have said so yourself — keep saying it. Do not commit; the Lead stages the tool and the README once the review lands.
