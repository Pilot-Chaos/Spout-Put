"""A synthetic two-up clip, so the whole decode-and-compare path can be exercised
offline: no OBS, no virtual camera, no network, no second machine.

The clip is what a recorded Mode A session looks like -- a 1920x1080 canvas with
the reference block 1:1 in one quadrant and the received block 1:1 in the other.
The received half is drawn from an earlier published instant and then pushed
through a lossy transform, because that is what the stream does to it.

Alongside the clip the generator writes the exact ground truth: for every output
frame, which counter each half was drawn with and what the true difference was.
Comparing that against what the decoder reads back is the point of the exercise.
"""

from __future__ import annotations

import json
import math
import os
from dataclasses import asdict, dataclass, field
from typing import Dict, List, Optional, Tuple

import numpy as np

from . import protocol

EPOCH_MS = 1_760_000_000_000


@dataclass
class DemoInfo:
    """The ground truth that goes with a generated clip."""

    path: str
    frames: int
    fps: float
    delay_ms: float
    quality: int
    drop_every: int
    canvas: Tuple[int, int]
    reference_xy: Tuple[int, int]
    received_xy: Tuple[int, int]
    truth: List[Dict[str, int]] = field(default_factory=list)

    def to_json(self) -> str:
        return json.dumps(asdict(self), indent=2)


def lossy_transform(frame: np.ndarray, quality: int = 70) -> np.ndarray:
    """What the stream does, in miniature: 4:2:0 chroma, limited range, JPEG.

    The picture runs Spout BGRA -> NV12 4:2:0 -> H.264 with an inconsistent colour
    triple.  This stands in for that closely enough to catch a decoder that only
    works on pristine renders, without needing an encoder.
    """
    import cv2

    ycrcb = cv2.cvtColor(frame, cv2.COLOR_BGR2YCrCb)
    y = ycrcb[:, :, 0].astype(np.float32)
    y = 16.0 + y * (219.0 / 255.0)          # studio swing, as the app tags the stream
    ycrcb[:, :, 0] = np.clip(y, 0, 255).astype(np.uint8)
    h, w = ycrcb.shape[:2]
    small = cv2.resize(ycrcb, (w // 2, h // 2), interpolation=cv2.INTER_AREA)
    ycrcb = cv2.resize(small, (w, h), interpolation=cv2.INTER_LINEAR)
    ok, buf = cv2.imencode(".jpg", ycrcb, [int(cv2.IMWRITE_JPEG_QUALITY), quality])
    if not ok:  # pragma: no cover - cv2 only fails on a bad quality value
        raise RuntimeError("JPEG encode failed")
    return cv2.cvtColor(cv2.imdecode(buf, cv2.IMREAD_COLOR), cv2.COLOR_YCrCb2BGR)


def write_demo_video(path: str, frames: int = 240, delay_ms: float = 33.3,
                     fps: float = 60.0, quality: int = 70, drop_every: int = 0,
                     canvas: Tuple[int, int] = (1920, 1080),
                     reference_xy: Tuple[int, int] = (0, 0),
                     received_xy: Tuple[int, int] = (960, 0),
                     ramp_hz: float = 240.0,
                     recv_drop_every: int = 0) -> Dict[str, object]:
    """Render the clip and return the ground truth that goes with it.

    Two different faults, because they are not the same thing:

    ``drop_every`` skips a *publish*, so that frame is never drawn anywhere and
    the file simply has fewer frames.  Nothing is lost by the path, and a correct
    drop detector reports zero drops for it.

    ``recv_drop_every`` loses a frame on the *received* path: on those steps the
    received half advances two published frames instead of one, so the reference
    half shows a frame the received half never showed.  That is what the drop
    detector has to catch, and the ground truth counts it.  The skip is applied
    around a routing delay that never drifts, so the only thing moving the
    received counter is the loss.

    ``ramp_hz`` must not be an integer multiple of ``fps``: at ``fps * 4`` every
    frame shows the same ramp step and the ramp carries no sub-frame information.
    """
    import cv2

    if abs(ramp_hz / fps - round(ramp_hz / fps)) < 1e-9:
        raise ValueError(
            f"ramp_hz {ramp_hz:g} is an integer multiple of fps {fps:g} "
            f"({ramp_hz / fps:g} steps per frame): every frame would show the same "
            "ramp step and the clip would carry no sub-frame information"
        )

    ms_per_frame = 1000.0 / fps
    delay_frames = delay_ms / ms_per_frame
    truth: List[Dict[str, int]] = []
    writer = None
    published: List[protocol.FrameMeta] = []
    # The received half lags by `delay_frames` publishes, and the lag never drifts:
    # a drifting delay would move the counter gap the same way a drop does, and the
    # two would be indistinguishable.  Only the simulated loss moves it, and it
    # moves it in one step.
    lost = 0
    ref_index = 0
    try:
        for i in range(frames):
            if drop_every and i % drop_every == drop_every - 1:
                continue                       # a published frame the path loses
            utc_ms = EPOCH_MS + int(round(i * ms_per_frame))
            ref_meta = protocol.meta_for(ref_index, utc_ms, ramp_hz)
            published.append(ref_meta)
            ref_index += 1
            # A loss shows up as the received half skipping forward by one extra
            # published frame on that step, so the counter gap is 2 where it was 1.
            # It is transient: the lag does not accumulate, because an accumulating
            # lag moves the gap the other way and cannot be told from a repeated
            # frame.
            skip = 1 if (recv_drop_every and i and i % recv_drop_every == 0) else 0
            if skip:
                lost += 1
            idx = int(round((ref_index - 1) - delay_frames + skip))
            recv_meta = published[idx] if 0 <= idx < ref_index else None
            frame = np.full((canvas[1], canvas[0], 3), 128, dtype=np.uint8)
            ref_block = protocol.canonical_frame(ref_meta)
            frame[reference_xy[1]:reference_xy[1] + protocol.BLOCK_H,
                  reference_xy[0]:reference_xy[0] + protocol.BLOCK_W] = ref_block
            if recv_meta is not None:
                recv_block = lossy_transform(
                    protocol.canonical_frame(recv_meta), quality=quality
                )
                frame[received_xy[1]:received_xy[1] + protocol.BLOCK_H,
                      received_xy[0]:received_xy[0] + protocol.BLOCK_W] = recv_block
            if writer is None:
                # FFV1 in AVI is bit-exact and is available in a stock
                # opencv-python build.  OpenCV is the container here, not the
                # channel under test: the lossy transform is applied to the
                # received half explicitly, so a second compression pass would
                # only confound the result.  (mp4v also fails to open in
                # opencv-python 5.x on this host.)
                suffix = os.path.splitext(path)[1].lower()
                fourcc_name = "FFV1"
                if suffix not in (".avi",):
                    raise RuntimeError(
                        f"the demo writer is bit-exact only in AVI; got {path!r}. "
                        "Pass a .avi path."
                    )
                writer = cv2.VideoWriter(
                    path, cv2.VideoWriter_fourcc(*fourcc_name), fps, canvas
                )
                if not writer.isOpened():
                    raise RuntimeError(
                        f"cv2.VideoWriter could not open {path!r} with {fourcc_name}; "
                        "this OpenCV build has no working encoder"
                    )
            writer.write(frame)
            truth.append({
                "index": len(truth),
                "counter_ref": ref_meta.counter,
                "counter_recv": recv_meta.counter if recv_meta else -1,
                "utc_ref_ms": ref_meta.utc_ms,
                "utc_recv_ms": recv_meta.utc_ms if recv_meta else -1,
                "true_delta_ms": (ref_meta.utc_ms - recv_meta.utc_ms) if recv_meta else -1,
            })
    finally:
        if writer is not None:
            writer.release()
    info = {
        "path": os.path.abspath(path),
        "frames": len(truth),
        "fps": fps,
        "delay_ms": delay_ms,
        "quality": quality,
        "drop_every": drop_every,
        "recv_drop_every": recv_drop_every,
        "expected_dropped_on_received_path": lost,
        "ramp_hz": ramp_hz,
        "canvas": list(canvas),
        "reference_xy": list(reference_xy),
        "received_xy": list(received_xy),
        "truth": truth,
    }
    truth_path = os.path.splitext(path)[0] + ".truth.json"
    with open(truth_path, "w", encoding="utf-8") as fh:
        json.dump(info, fh, indent=2)
        fh.write(os.linesep)
    info["truth_path"] = truth_path
    return info
