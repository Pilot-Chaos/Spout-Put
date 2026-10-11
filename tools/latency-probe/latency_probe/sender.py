"""The pattern publisher: a Spout sender whose every frame encodes its own instant.

The publish loop is deliberately trivial -- derive the values from the real
instant, render, publish -- and separately runnable as ``--dry-run`` with no
Spout and no display, so the sender half can be exercised before a session.

**This must run from outside the workspace.**  The workspace tree carries a Low
mandatory label and Spout's sender registry is denied from it (recorded as F165),
so a sender started here is invisible to every receiver on the machine.  The
README carries the exact command.
"""

from __future__ import annotations

import ctypes
import time
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional

import numpy as np

from . import protocol

SENDER_DEFAULT = "latency-probe"


class SenderError(RuntimeError):
    pass


def resolve_canvas(canvas_w: int, canvas_h: int) -> tuple:
    """The base geometry to publish, or an error that says why not.

    The picture is side-by-side packed alpha, so the wire frame is twice as wide
    as the base frame and everything the probe draws must fit in the colour
    (left) half.  ``--canvas WxH`` states the base frame explicitly; the default
    is the block itself, which packs to 1920x540 and keeps the pattern 1:1.
    """
    if not canvas_w and not canvas_h:
        return protocol.BLOCK_W, protocol.BLOCK_H
    if canvas_w < protocol.BLOCK_W or canvas_h < protocol.BLOCK_H:
        raise SenderError(
            f"canvas {canvas_w}x{canvas_h} is smaller than the {protocol.BLOCK_W}x"
            f"{protocol.BLOCK_H} pattern block"
        )
    if canvas_w // 2 < protocol.BLOCK_W:
        raise SenderError(
            f"canvas width {canvas_w} packs to a wire frame {canvas_w * 2} px wide "
            f"whose colour half is only {canvas_w // 2} px: the {protocol.BLOCK_W} px "
            "pattern would not fit in the colour half"
        )
    return canvas_w, canvas_h


@dataclass
class PublishStats:
    published: int = 0
    ticks: int = 0
    late_ticks: int = 0
    max_gap_ms: float = 0.0
    start_utc_ms: int = 0
    end_utc_ms: int = 0
    start_mono: float = 0.0
    end_mono: float = 0.0
    frames: List[protocol.FrameMeta] = field(default_factory=list)

    def summary(self) -> Dict[str, object]:
        span = max(1e-9, self.end_mono - self.start_mono)
        return {
            "published": self.published,
            "ticks": self.ticks,
            "late_ticks": self.late_ticks,
            "max_gap_ms": round(self.max_gap_ms, 3),
            "rate_hz": round(self.published / span, 2),
            "utc_span_ms": self.end_utc_ms - self.start_utc_ms,
            "mono_span_s": round(span, 3),
            "counter_first": self.frames[0].counter if self.frames else None,
            "counter_last": self.frames[-1].counter if self.frames else None,
        }


@dataclass
class Publisher:
    """Renders and publishes one frame per tick, each with its own instant.

    ``ramp_hz`` is how fast the phase ramp advances.  The default is one full
    4-step cycle per 60 Hz app frame, i.e. 240 steps/s: the ramp then covers the
    app's whole sample window and a captured ramp value is a sub-frame sample.
    Run the OBS Spout source at a lower FPS than 240 if the two rate grids alias;
    the pattern itself does not change.

    ``canvas_w``/``canvas_h`` are the BASE frame the app would pack: the picture
    is side-by-side packed alpha, so the packed wire frame is twice as wide, and
    the pattern is drawn in the colour (left) half with its own alpha set fully
    opaque.  See :func:`protocol.publish_canvas`.
    """

    name: str = SENDER_DEFAULT
    width: int = protocol.BLOCK_W
    height: int = protocol.BLOCK_H
    fps: float = 60.0
    ramp_hz: float = 240.0
    canvas_w: int = 0            # 0 -> publish just the block, packed 1:1
    canvas_h: int = 0
    block_at: tuple = (0, 0)

    def _canvas(self, meta: protocol.FrameMeta) -> np.ndarray:
        if not self.canvas_w or not self.canvas_h:
            # No canvas: the block IS the base frame, so the packed picture is
            # 1920x540 and the pattern fills the colour half of it.
            w = self.width
            h = self.height
            x, y = self.block_at
            if x != 0 or y != 0:
                raise SenderError(
                    f"block at {self.block_at} needs a canvas; without one the block "
                    "fills the base frame"
                )
            block = protocol.canonical_frame(meta)
            bgra = np.empty((protocol.BLOCK_H, protocol.BLOCK_W, 4), dtype=np.uint8)
            bgra[:, :, :3] = block
            bgra[:, :, 3] = 255
            out = np.zeros((h, w, 4), dtype=np.uint8)
            out[:protocol.BLOCK_H, :protocol.BLOCK_W] = bgra
            return out
        return protocol.publish_canvas(meta, self.canvas_w, self.canvas_h, self.block_at)


def publish_loop(publisher: Publisher, seconds: float, sink: Callable[[np.ndarray], None],
                 clock: Callable[[], float] = time.time,
                 mono: Callable[[], float] = time.perf_counter,
                 phase_of: Optional[Callable[[int], int]] = None,
                 counter_start: int = 0) -> PublishStats:
    """Tick, render one frame per tick, hand it to ``sink``.

    The counter counts published frames, so a dropped publish is a gap in the
    counter -- which is exactly the drop detector.  The UTC value is the real
    instant of each publish, never a planned one.
    """
    stats = PublishStats()
    period = 1.0 / publisher.fps if publisher.fps > 0 else 0.0
    stats.start_mono = mono()
    stats.start_utc_ms = int(clock() * 1000)
    deadline = stats.start_mono
    counter = counter_start % protocol.COUNTER_MOD
    last_utc = None
    while True:
        now_mono = mono()
        if now_mono - stats.start_mono >= seconds:
            break
        if period:
            if now_mono < deadline:
                time.sleep(min(deadline - now_mono, 0.002))
                continue
            deadline += period
            if mono() - deadline > period:
                stats.late_ticks += 1
        utc_ms = int(clock() * 1000)
        if last_utc is not None:
            stats.max_gap_ms = max(stats.max_gap_ms, float(utc_ms - last_utc))
        last_utc = utc_ms
        meta = protocol.meta_for(counter, utc_ms, publisher.ramp_hz)
        if phase_of is not None:
            meta = protocol.FrameMeta(
                counter=meta.counter, phase=phase_of(utc_ms) & 3, utc_ms=meta.utc_ms,
                day=meta.day, ms_of_day=meta.ms_of_day, loop=meta.loop,
                loop_phase_ms=meta.loop_phase_ms,
            )
        sink(publisher._canvas(meta))
        stats.published += 1
        stats.ticks += 1
        stats.frames.append(meta)
        counter = (counter + 1) % protocol.COUNTER_MOD
    stats.end_mono = mono()
    stats.end_utc_ms = int(clock() * 1000)
    return stats


# --- sinks ------------------------------------------------------------------

class SpoutSink:
    """Publishes each frame to a Spout sender.  Requires SpoutGL.

    ``SendImage`` copies on the CPU: the pixels live in this process's memory and
    Spout's shared texture is staged from them.  The block is 960x540, so the
    copy is about 2 MB per frame, which does not influence the measurement --
    what matters is that the value written into the pattern is the instant the
    frame was rendered.
    """

    def __init__(self, name: str, width: int, height: int):
        try:
            from SpoutGL import SpoutSender  # type: ignore
        except ImportError as exc:  # pragma: no cover - depends on host
            raise SenderError(
                "SpoutGL is not installed. Install with: pip install SpoutGL PyOpenGL"
            ) from exc
        # SpoutGL 0.1.1 exposes SpoutSender, not SpoutGL, and has no createSender():
        # the sender appears with the first sendImage, which returns False when Spout
        # refuses. createOpenGL() is required first - measured on this host: without
        # it sendImage raises "Unknown GL format" for every format value, including a
        # valid one, which reads like a format problem and is not.
        self._spout = SpoutSender()
        self._spout.setSenderName(name)
        if not self._spout.createOpenGL():
            raise SenderError(
                f"Spout could not create a GL context for sender {name!r}. Spout's "
                "sender registry is denied to a process running from inside the "
                "workspace tree, which carries a Low mandatory label (F165). Run this "
                "from outside the workspace."
            )
        self.name = name
        self.width = width
        self.height = height
        self.sent = 0

    # GL_BGRA_EXT. The canvas is BGRA, and the binding validates the value against a
    # known set - 0 is rejected with "Unknown GL format". It also takes a buffer
    # object rather than a pointer: a ctypes c_void_p is rejected with "Buffer not
    # large enough", which reads like a size problem and is not.
    _GL_BGRA_EXT = 0x80E1

    def __call__(self, frame_bgra: np.ndarray) -> None:
        ok = self._spout.sendImage(
            frame_bgra,
            frame_bgra.shape[1], frame_bgra.shape[0], self._GL_BGRA_EXT, False, 0,
        )
        if not ok:
            raise SenderError(
                f"Spout refused to publish as {self.name!r} at {self.width}x{self.height} "
                f"(frame {self.sent}). If this process is running from inside the "
                "workspace tree, that is why: the workspace carries a Low mandatory "
                "label and Spout's sender registry is denied from it (F165). Run from "
                "outside the workspace, and give the interpreter a path outside it too."
            )
        self.sent += 1

    def close(self) -> None:
        try:
            self._spout.releaseSender()
        except Exception:
            pass


class DryRunSink:
    """Decodes every frame it is handed.  No Spout, no display, no network."""

    def __init__(self, verify: bool = True):
        self.verify = verify
        self.checked = 0
        self.failures: List[str] = []

    def __call__(self, frame_bgra: np.ndarray) -> None:
        if not self.verify:
            return
        bgr = frame_bgra[:, :, :3]
        try:
            got = protocol.decode(bgr)
        except protocol.PatternError as exc:
            self.failures.append(str(exc))
            return
        self.checked += 1


class WindowSink:
    """Shows the pattern in an ordinary window.  The selftest's optional path.

    This is a publisher, not part of the measurement: a window capture of the
    sender lands the desktop compositor's timing in the baseline, which is why
    the brief forbids it as the reference source.  It exists so the pattern can be
    looked at without OBS.
    """

    def __init__(self, title: str = "latency-probe pattern", scale: float = 1.0):
        try:
            import tkinter as tk
        except ImportError as exc:  # pragma: no cover
            raise SenderError("tkinter is unavailable; use --dry-run instead") from exc
        from PIL import Image, ImageTk  # type: ignore

        self._tk = tk
        self._Image = Image
        self._ImageTk = ImageTk
        self._root = tk.Tk()
        self._root.title(title)
        self._label = tk.Label(self._root)
        self._label.pack()
        self._root.update()
        self._photo = None
        self._scale = scale

    def __call__(self, frame_bgra: np.ndarray) -> None:
        rgba = frame_bgra[:, :, [2, 1, 0, 3]]
        img = self._Image.fromarray(rgba, "RGBA")
        if self._scale != 1.0:
            img = img.resize((int(img.width * self._scale), int(img.height * self._scale)))
        self._photo = self._ImageTk.PhotoImage(img)
        self._label.configure(image=self._photo)
        self._root.update()

    def close(self) -> None:
        try:
            self._root.destroy()
        except Exception:
            pass
