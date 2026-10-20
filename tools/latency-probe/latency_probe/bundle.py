"""The capture bundle: what pass one stores and pass two reads.

One ``.npz`` file holds the frames as one stacked array plus, per frame, the
monotonic capture instant, the UTC capture instant and the two block origins.
A plain ``.npz`` rather than a directory of images because a capture is one
object, and because opening a session later must not depend on files still being
in the same place.
"""

from __future__ import annotations

import json
import os
from typing import Dict, Optional, Tuple

import numpy as np

from .modes import CapturedRun

BUNDLE_VERSION = 1


def save(path: str, run: CapturedRun) -> Dict[str, object]:
    """Write a capture bundle.  Frames are stacked; nothing is decoded."""
    if not run.frames:
        raise ValueError("nothing was captured: refusing to write an empty bundle")
    shapes = {f.shape for f in run.frames}
    if len(shapes) != 1:
        raise ValueError(
            f"captured frames have inconsistent shapes {sorted(shapes)}; the capture "
            "source changed geometry mid-run and a stacked bundle cannot hold that"
        )
    root, ext = os.path.splitext(path)
    if ext.lower() != ".npz":
        path = root + ".npz"
    stacked = np.stack(run.frames)
    np.savez_compressed(
        path,
        frames=stacked,
        captured_mono_s=np.asarray(run.captured_mono_s, dtype=np.float64),
        captured_utc_ms=np.asarray(run.captured_utc_ms, dtype=np.int64),
        ref_xy=np.asarray(run.ref_xy, dtype=np.int64),
        recv_xy=np.asarray(run.recv_xy, dtype=np.int64),
        meta=np.asarray(json.dumps({
            "version": BUNDLE_VERSION,
            "frames_read": run.frames_read,
            "frames_null": run.frames_null,
            "capture_seconds": run.capture_seconds,
            "capture_rate_hz": run.capture_rate_hz,
            "sample_every": run.sample_every,
            "ramp_hz": run.ramp_hz,
            "capture_label": run.capture_label,
            "bytes_held": run.bytes_held,
            "truncated": run.truncated,
            "stop_reason": run.stop_reason,
        })),
    )
    return {
        "bundle": os.path.abspath(path),
        "frames_stored": int(stacked.shape[0]),
        "frame_shape": list(stacked.shape[1:]),
        "bytes": os.path.getsize(path),
        **run.summary(),
    }


def load(path: str, ref_xy: Optional[Tuple[int, int]] = None,
         recv_xy: Optional[Tuple[int, int]] = None) -> CapturedRun:
    """Read a capture bundle back.  The block origins may be overridden here."""
    if not os.path.exists(path):
        raise FileNotFoundError(
            f"no capture bundle at {path!r}. Pass one writes one with "
            "`latency-probe capture --out ...`."
        )
    with np.load(path, allow_pickle=False) as data:
        meta = json.loads(str(data["meta"]))
        if meta.get("version") != BUNDLE_VERSION:
            raise ValueError(
                f"bundle version {meta.get('version')} is not {BUNDLE_VERSION}: this "
                "capture was written by a different build"
            )
        frames = [np.ascontiguousarray(f) for f in data["frames"]]
        run = CapturedRun(
            frames=frames,
            captured_mono_s=[float(v) for v in data["captured_mono_s"]],
            captured_utc_ms=[int(v) for v in data["captured_utc_ms"]],
            ref_xy=tuple(ref_xy) if ref_xy is not None else tuple(int(v) for v in data["ref_xy"]),
            recv_xy=tuple(recv_xy) if recv_xy is not None else tuple(int(v) for v in data["recv_xy"]),
            frames_read=int(meta.get("frames_read", len(frames))),
            frames_null=int(meta.get("frames_null", 0)),
            capture_seconds=float(meta.get("capture_seconds", 0.0)),
            capture_rate_hz=meta.get("capture_rate_hz"),
            sample_every=int(meta.get("sample_every", 1)),
            ramp_hz=float(meta.get("ramp_hz", 240.0)),
            capture_label=str(meta.get("capture_label", "")),
            bytes_held=int(meta.get("bytes_held", 0)),
            truncated=bool(meta.get("truncated", False)),
            stop_reason=str(meta.get("stop_reason", "")),
        )
    return run
