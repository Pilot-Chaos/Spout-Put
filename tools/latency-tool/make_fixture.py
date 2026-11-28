"""Build a synthetic clip for offline validation of the capture/decode path.

**This is not a measurement of anything.**  It renders the probe's own canonical
pattern into a 1920x1080 clip laid out exactly like the generated OBS collection --
this machine's pattern on the left, the partner's arriving pattern on the right --
with a **known** delay between the two halves.  Running the tool against it exercises
the whole path with no OBS, no camera and no Spout: capture, the two decode threads,
the mid-run offset, the merge, the report and the export.

It is the same idea as the probe's own ``demo-video``, with the difference that this
clip's halves are the two sides of a *two-machine* measurement, which is what this
tool has to merge.

Usage::

    python make_fixture.py --out artifacts/fixture.mp4 --frames 600 --delay-ms 47
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
import threading

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import bootstrap  # noqa: E402

bootstrap.install()

from latency_probe import protocol  # noqa: E402

from capture_service import resolve_ffmpeg  # noqa: E402


def build(out: str, frames: int, delay_ms: int, start_utc_ms: int, ramp_hz: float,
          fps: int, encoder: str = "h264_nvenc", inset: int = 10,
          canvas: tuple = (1920, 1080)) -> str:
    """Render the clip.

    ``inset`` is not cosmetic.  **The decoder cannot locate a registration mark that
    sits in the image's own first rows**: the coarse mark search runs on a 3x
    downsampled image, and at the frame boundary its correlation peak for the TL
    mark lands 15 coarse pixels (45 real pixels) down and to the right, so the
    refined read finds no codeword cells inside the image and the whole frame is
    rejected.  Measured here, on a block at exactly (0,0) on a 1920x1080 raster:
    coarse peak at (0,15) scoring 0.90 against 0.66 at the true origin.  This is a
    property of ``protocol.decode``, not of this tool, and the fixture insets both
    blocks so the decode path under test is the same one a real scene exercises --
    a Spout or browser source placed flush at the canvas corner would hit it, which
    is worth knowing before a session and is recorded in this tool's README.
    """
    ffmpeg = resolve_ffmpeg()
    block_w, block_h = protocol.BLOCK_W, protocol.BLOCK_H
    width, height = canvas
    left_x, left_y = inset, inset
    right_x = width // 2
    if right_x + block_w > width:
        right_x = width - block_w
    right_y = inset
    # The repository's own LGPL ffmpeg is built --disable-libx264, so there is no
    # libx264 here.  h264_nvenc is present and is the same encoder family the
    # application uses on this machine (the probe measured the in-process NVENC path),
    # which makes the clip's compression representative rather than a substitute.
    cmd = [
        ffmpeg, "-hide_banner", "-loglevel", "error", "-nostdin", "-y",
        "-f", "rawvideo", "-pix_fmt", "bgr24",
        "-s", f"{width}x{height}",
        "-framerate", str(fps), "-i", "-",
        "-c:v", encoder,
    ]
    # Bitrate matters more than it looks.  A first attempt used nvenc's default rate
    # control and produced 0.125 bits per pixel -- 30x below the 12 Mbps the
    # application streams at -- and at that quality the encoder washed the black
    # cells of the registration marks out to luma 53 and 28, so the coarse mark
    # correlation preferred a wrong origin and the decoder (correctly) refused the
    # frame.  The real chain runs at 12 Mbps, so the fixture must not be harder than
    # the real chain: high quality here, or the fixture stops representing anything.
    if encoder.endswith("nvenc"):
        cmd += ["-preset", "p4", "-rc", "vbr", "-cq", "14", "-b:v", "0",
                "-maxrate", "60M", "-bufsize", "120M"]
    elif encoder in ("libvpx-vp9",):
        cmd += ["-crf", "16", "-b:v", "0"]
    cmd += ["-pix_fmt", "yuv420p", out]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL,
                            stderr=subprocess.PIPE)
    assert proc.stdin is not None
    errors: list = []

    def drain() -> None:
        assert proc.stderr is not None
        for raw in proc.stderr:
            errors.append(raw.decode("utf-8", "replace").rstrip())

    thread = threading.Thread(target=drain, daemon=True)
    thread.start()
    try:
        for i in range(frames):
            own_ms = start_utc_ms + i * delay_ms
            partner_ms = own_ms - delay_ms
            own = protocol.canonical_frame(protocol.meta_for(i, own_ms, ramp_hz))
            partner = protocol.canonical_frame(
                protocol.meta_for((i + 1000) % protocol.COUNTER_MOD, partner_ms, ramp_hz))
            frame = np.zeros((height, width, 3), dtype=np.uint8)
            frame[left_y:left_y + block_h, left_x:left_x + block_w] = own
            frame[right_y:right_y + block_h, right_x:right_x + block_w] = partner
            proc.stdin.write(frame.tobytes())
    except BrokenPipeError:
        pass
    finally:
        try:
            proc.stdin.close()
        except Exception:
            pass
    code = proc.wait()
    thread.join(timeout=2.0)
    if code != 0:
        raise SystemExit(f"ffmpeg failed ({code}): " + " | ".join(errors[-8:]))
    truth = {
        "frames": frames, "delay_ms": delay_ms, "start_utc_ms": start_utc_ms,
        "ramp_hz": ramp_hz, "fps": fps, "canvas": [width, height], "inset": inset,
        "left_xy": [left_x, left_y], "right_xy": [right_x, right_y],
        "note": ("synthetic: the two halves are the two sides of a two-machine "
                 "measurement with a known delay. Not a measurement of anything."),
    }
    import json

    with open(out + ".truth.json", "w", encoding="utf-8") as fh:
        json.dump(truth, fh, indent=2)
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=os.path.join("artifacts", "fixture.mp4"))
    ap.add_argument("--frames", type=int, default=600)
    ap.add_argument("--delay-ms", type=int, default=47)
    ap.add_argument("--ramp-hz", type=float, default=240.0)
    ap.add_argument("--fps", type=int, default=60)
    ap.add_argument("--encoder", default="h264_nvenc",
                    help="libx264 is NOT in this repository's ffmpeg (--disable-libx264); "
                         "h264_nvenc, libopenh264 and mpeg4 are")
    ap.add_argument("--inset", type=int, default=10,
                    help="pixels both blocks are inset from the canvas edge; see build()")
    ap.add_argument("--canvas", default="1920x1080")
    args = ap.parse_args()
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    # A wall-clock base near now, so the decoded instants look like a real session.
    import time

    canvas = tuple(int(v) for v in args.canvas.lower().split("x"))
    start = int(time.time() * 1000) - args.frames * args.delay_ms
    path = build(args.out, args.frames, args.delay_ms, start, args.ramp_hz, args.fps,
                 args.encoder, args.inset, canvas)
    print(f"wrote {path} ({args.frames} frames, {args.delay_ms} ms apart)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
