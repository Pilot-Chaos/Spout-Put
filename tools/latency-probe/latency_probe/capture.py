"""Capture sources.

Preference order for Mode A, from the brief:

1. the OBS virtual camera, discovered BY NAME (indices shift between sessions),
   read through ``cv2.VideoCapture`` with ``CAP_PROP_BUFFERSIZE = 1`` where the
   backend honours it;
2. a window capture of the OBS window, via ``dxcam``/``bettercam`` on the window
   rect (``pywin32`` supplies the rect), as the fallback when the virtual camera
   is not running.

A video file is also a source.  It exists so the whole decode-and-compare path
can be exercised offline, and so the operator can replay a session.
"""

from __future__ import annotations

import ctypes
import os
import sys
import time
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional, Tuple

import numpy as np

CAP_PROP_BUFFERSIZE = 38  # cv2.CAP_PROP_BUFFERSIZE; hard-coded to keep cv2 optional


class CaptureError(RuntimeError):
    pass


def list_directshow_video_devices() -> List[str]:
    """DirectShow video input device names, in enumeration order.

    Uses ``pygrabber``'s filter enumeration when available; falls back to the
    DirectShow registry keys, then to probing capture indices.  Indices shift,
    so callers match on the name.
    """
    names: List[str] = []
    try:
        from pygrabber.dshow_graph import FilterGraph  # type: ignore

        names = [str(n) for n in FilterGraph().get_input_devices()]
    except Exception:
        names = []
    if names:
        return names

    # Registry fallback: HKLM\...\Video\{GUID}\FriendlyName
    try:
        import winreg

        root = r"SYSTEM\CurrentControlSet\Control\DeviceClasses"
        base = r"{e5323777-f976-4f5b-9b55-b94699c46e44}"
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, root) as k:
            i = 0
            while True:
                try:
                    guid = winreg.EnumKey(k, i)
                except OSError:
                    break
                i += 1
                try:
                    with winreg.OpenKey(k, rf"{guid}#{base}") as g:
                        j = 0
                        while True:
                            try:
                                inst = winreg.EnumKey(g, j)
                            except OSError:
                                break
                            j += 1
                            try:
                                with winreg.OpenKey(g, inst + r"\Device Parameters") as dp:
                                    name, _ = winreg.QueryValueEx(dp, "FriendlyName")
                                    names.append(str(name))
                            except OSError:
                                continue
                except OSError:
                    continue
    except Exception:
        pass
    return names


def match_device_index(name: str) -> Optional[int]:
    """Index of the DirectShow video device whose name contains ``name``."""
    devices = list_directshow_video_devices()
    lowered = name.lower()
    for i, d in enumerate(devices):
        if lowered in d.lower():
            return i
    return None


class VideoSource:
    """A frame source that yields BGR frames and knows its own name."""

    label = "unknown"

    def read(self) -> Optional[np.ndarray]:
        raise NotImplementedError

    def release(self) -> None:
        pass

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.release()


@dataclass
class VirtualCamera(VideoSource):
    """The OBS virtual camera (or any DirectShow video device), by name."""

    name: str = "OBS Virtual Camera"
    width: int = 1920
    height: int = 1080
    fps: int = 60
    backend: int = 700  # cv2.CAP_DSHOW
    _cap: object = field(default=None, repr=False)
    resolved: str = ""

    def open(self) -> None:
        import cv2

        idx = match_device_index(self.name)
        if idx is None:
            found = list_directshow_video_devices()
            raise CaptureError(
                f"no DirectShow video device matching {self.name!r}; found: {found or 'none'}"
            )
        cap = cv2.VideoCapture(idx, self.backend)
        if not cap.isOpened():
            raise CaptureError(f"device {idx} ({self.name!r}) would not open")
        cap.set(CAP_PROP_BUFFERSIZE, 1)
        cap.set(cv2.CAP_PROP_FRAME_WIDTH, self.width)
        cap.set(cv2.CAP_PROP_FRAME_HEIGHT, self.height)
        cap.set(cv2.CAP_PROP_FPS, self.fps)
        self._cap = cap
        self.resolved = list_directshow_video_devices()[idx]
        self.label = f"virtual-camera[{idx}] {self.resolved}"

    def read(self) -> Optional[np.ndarray]:
        if self._cap is None:
            self.open()
        ok, frame = self._cap.read()
        return frame if ok else None

    def release(self) -> None:
        if self._cap is not None:
            self._cap.release()
            self._cap = None


def window_rect(title_substring: str) -> Tuple[int, int, int, int]:
    """``(left, top, right, bottom)`` of the first visible window whose title matches."""
    if sys.platform != "win32":
        raise CaptureError("window capture is Windows only")
    from ctypes import wintypes

    user32 = ctypes.windll.user32
    found: List[Tuple[int, int, int, int]] = []
    needle = title_substring.lower()

    @ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_void_p, ctypes.c_void_p)
    def cb(hwnd, _lparam):
        if not user32.IsWindowVisible(hwnd):
            return True
        n = user32.GetWindowTextLengthW(hwnd)
        if n <= 0:
            return True
        buf = ctypes.create_unicode_buffer(n + 1)
        user32.GetWindowTextW(hwnd, buf, n + 1)
        if needle in buf.value.lower():
            r = wintypes.RECT()
            user32.GetWindowRect(hwnd, ctypes.byref(r))
            found.append((r.left, r.top, r.right, r.bottom))
        return True

    user32.EnumWindows(cb, 0)
    if not found:
        raise CaptureError(f"no visible window title contains {title_substring!r}")
    return found[0]


@dataclass
class WindowSource(VideoSource):
    """A window region captured with dxcam (or bettercam, same API)."""

    title: str = "OBS"
    region: Optional[Tuple[int, int, int, int]] = None
    target_fps: int = 120
    _cam: object = field(default=None, repr=False)

    def open(self) -> None:
        try:
            import dxcam  # type: ignore
        except ImportError:
            try:
                import bettercam as dxcam  # type: ignore
            except ImportError as exc:  # pragma: no cover - depends on host
                raise CaptureError(
                    "dxcam/bettercam is not installed; window capture unavailable. "
                    "Install with: pip install dxcam"
                ) from exc
        if self.region is None:
            self.region = window_rect(self.title)
        left, top = self.region[0], self.region[1]
        w = self.region[2] - left
        h = self.region[3] - top
        self._cam = dxcam.create(output_idx=0, output_color="BGR")
        if self._cam is None:
            raise CaptureError("dxcam could not create a capture device")
        self._cam.start(region=(left, top, left + w, top + h),
                        target_fps=self.target_fps, video_mode=True)
        self.label = f"window[{self.title}] rect={self.region} @{self.target_fps}Hz"

    def read(self) -> Optional[np.ndarray]:
        if self._cam is None:
            self.open()
        return self._cam.get_latest_frame()

    def release(self) -> None:
        if self._cam is not None:
            try:
                self._cam.stop()
            except Exception:
                pass
            self._cam = None


@dataclass
class FileSource(VideoSource):
    """A recorded session or a generated demo clip."""

    path: str = ""
    _cap: object = field(default=None, repr=False)
    loop: bool = False

    def open(self) -> None:
        import cv2

        cap = cv2.VideoCapture(self.path)
        if not cap.isOpened():
            raise CaptureError(f"cannot open video file {self.path!r}")
        self._cap = cap
        self.label = f"file[{os.path.basename(self.path)}]"

    def read(self) -> Optional[np.ndarray]:
        if self._cap is None:
            self.open()
        ok, frame = self._cap.read()
        if not ok and self.loop:
            self._cap.set(1, 0)  # CAP_PROP_POS_FRAMES
            ok, frame = self._cap.read()
        return frame if ok else None

    def release(self) -> None:
        if self._cap is not None:
            self._cap.release()
            self._cap = None


def open_source(kind: str, **kw) -> VideoSource:
    if kind == "virtualcam":
        src = VirtualCamera(**kw)
    elif kind == "window":
        src = WindowSource(**kw)
    elif kind == "file":
        src = FileSource(**kw)
    else:
        raise CaptureError(f"unknown capture kind {kind!r}")
    src.open()
    return src


# --- offline frame source, for the selftest and for CI ----------------------

class SyntheticSource(VideoSource):
    """One frame per call, rendered on demand.  No camera, no network, no OBS."""

    label = "synthetic"

    def __init__(self, frames):
        self._frames = list(frames)
        self._i = 0

    def read(self):
        if self._i >= len(self._frames):
            return None
        f = self._frames[self._i]
        self._i += 1
        return f


# --- pass 1: store, do not decode -------------------------------------------

@dataclass
class FrameRecord:
    """One captured frame, with the instants the capture loop observed it.

    ``mono_s`` and ``utc_ms`` are read around ``capture.read()``, so the pair
    brackets the moment the frame arrived.  Nothing is decoded here: a decoded
    value would be wasted work inside the capture cadence, and a single captured
    frame carries both timestamps anyway, so decoding is deferred to pass 2.
    """

    index: int
    frame: np.ndarray
    mono_s: float
    utc_ms: int
    read_ms: float
    since_prev_ms: float


@dataclass
class CaptureRun:
    """The result of pass 1: frames and timings, no decode."""

    records: List[FrameRecord] = field(default_factory=list)
    frames_read: int = 0
    frames_null: int = 0
    capture_label: str = ""
    seconds: float = 0.0
    read_ms: List[float] = field(default_factory=list)
    interval_ms: List[float] = field(default_factory=list)
    bytes_held: int = 0
    truncated: bool = False
    stop_reason: str = ""

    def summary(self) -> Dict[str, object]:
        from .clock import percentile

        read = self.read_ms
        gap = self.interval_ms
        return {
            "phase": "capture",
            "frames_stored": len(self.records),
            "frames_read": self.frames_read,
            "frames_null": self.frames_null,
            "seconds": round(self.seconds, 3),
            "read_ms": _triple(read),
            "interval_ms": _triple(gap),
            "read_hz": round(1000.0 / percentile(gap, 50), 2) if gap and percentile(gap, 50) > 0 else None,
            "bytes_held": self.bytes_held,
            "truncated": self.truncated,
            "stop_reason": self.stop_reason,
            "capture_source": self.capture_label,
            "decoded": 0,
            "note": ("frames are stored undecoded; the decoder runs in the second pass "
                     "at roughly 70 ms/frame, which does not fit the capture cadence"),
        }


def _triple(vals: List[float]) -> Dict[str, object]:
    from .clock import percentile

    if not vals:
        return {"n": 0, "min": None, "p50": None, "p90": None, "max": None}
    return {
        "n": len(vals),
        "min": round(min(vals), 3),
        "p50": round(percentile(vals, 50), 3),
        "p90": round(percentile(vals, 90), 3),
        "max": round(max(vals), 3),
    }


# What a stored frame costs.  A 1920x1080 BGR frame is 6.2 MB, so the brief's
# "a few hundred frames" is ~2 GB; the cap below is where that gets uncomfortable
# on this host rather than a hard limit.
FRAME_BYTES_PER_MEGAPIXEL = 3


def capture_frames(source: VideoSource, duration_s: float,
                   max_frames: Optional[int] = None,
                   max_bytes: int = 3_000_000_000,
                   progress: Optional[Callable[[int, int], None]] = None) -> CaptureRun:
    """Pass 1: read frames as fast as the source yields, store, decode nothing.

    The whole measurement fits in this loop only because nothing here decodes:
    the decoder costs about 70 ms per frame, which is four times a 60 Hz capture
    interval.  A frame holds both instants, so deferring the decode costs the
    measurement nothing.

    Returns when ``duration_s`` elapses, ``max_frames`` is stored or ``max_bytes``
    is reached.  A source that hands back ``None`` more than 120 times in a row is
    treated as finished; ``stop_reason`` says which of those ended the run.
    """
    run = CaptureRun(capture_label=getattr(source, "label", "unknown"))
    t0 = time.perf_counter()
    prev_mono: Optional[float] = None
    nulls = 0
    # A live capture is never byte-identical twice: the pattern carries a counter and
    # a ramp, so every frame differs. Identical frames therefore mean the source is
    # not a live picture - measured: the OBS virtual camera serves its idle logo
    # placeholder until it is started, and 1201 such frames were captured before this
    # check existed, to be rejected 1201 times as "registration failed".
    static_probe = 90
    first_frame: Optional[np.ndarray] = None
    while True:
        if duration_s and time.perf_counter() - t0 >= duration_s:
            run.stop_reason = "duration reached"
            break
        if max_frames is not None and len(run.records) >= max_frames:
            run.stop_reason = f"max_frames {max_frames} reached"
            break
        if run.bytes_held >= max_bytes:
            run.truncated = True
            run.stop_reason = f"byte budget {max_bytes} reached"
            break
        t_before = time.perf_counter()
        frame = source.read()
        t_after = time.perf_counter()
        run.frames_read += 1
        if frame is None:
            run.frames_null += 1
            nulls += 1
            if nulls > 120:
                run.stop_reason = "the source returned no frame 120 times in a row"
                break
            continue
        nulls = 0
        read_ms = (t_after - t_before) * 1000.0
        rec = FrameRecord(
            index=len(run.records),
            frame=frame,
            mono_s=t_after,
            utc_ms=int(time.time() * 1000),
            read_ms=read_ms,
            since_prev_ms=0.0 if prev_mono is None else (t_after - prev_mono) * 1000.0,
        )
        prev_mono = t_after
        run.records.append(rec)
        run.read_ms.append(read_ms)
        if rec.since_prev_ms:
            run.interval_ms.append(rec.since_prev_ms)
        run.bytes_held += int(getattr(frame, "nbytes", 0))
        if first_frame is None:
            first_frame = frame
        elif len(run.records) == static_probe and np.array_equal(frame, first_frame):
            raise CaptureError(
                f"the capture source served {static_probe} byte-identical frames: it is not "
                "a live picture. If this is the OBS virtual camera, it is not started - OBS "
                "serves a static logo placeholder until you click Start Virtual Camera. "
                "Check that OBS is running, the virtual camera is on, and the scene showing "
                "both halves is the one being output."
            )
        if progress is not None:
            progress(len(run.records), run.frames_read)
    run.seconds = time.perf_counter() - t0
    if not run.stop_reason:
        run.stop_reason = "the source ended"
    return run
