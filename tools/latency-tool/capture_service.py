"""One capture instance per process, shared by the preview and the measurement.

The design's rule, kept exactly: **the preview and the measurement share one
DirectShow instance.**  A second open would be a second independent frame stream,
so a preview taken from it would not be the frames the measurement sees, and the
confirmation would be a well-meant lie.

Where this differs from the probe, and why: the probe's two-pass split stores every
frame undecoded because the decoder costs 20-45 ms per block.  Inside a GUI that
cost is 6.22 MB per frame, so 20 s at 60 fps is 7.46 GB of RAM, which is not a
mechanism anyone can ship.  This keeps the split's *reason* -- the capture loop
never decodes and never blocks -- and changes its *mechanism*: a reader thread feeds
a bounded ring and two decoder threads consume it.  8 frames is about 50 MB at
1080p, and the achieved sample rate is the decoder's, not the capture's, so both
rates are reported.

**Capture is ffmpeg's DirectShow input, not OpenCV's.**  ``tools/latency-probe``
uses ``cv2.VideoCapture`` and that works; the reason to prefer the pipe here is
licence, not capability.  ``opencv-python`` ships ``opencv_videoio_ffmpeg500_64.dll``
(29.4 MB) whose FFmpeg build carries the x264 message and is therefore **suspected
GPL and unresolved** (DESIGN.md section 13 Q10), and this repository bans GPL.  The
repository already contains an LGPL ``ffmpeg.exe`` at
``native-qt/third_party/ffmpeg-win64``, and ``ffmpeg -f dshow -i video=<device>
-f rawvideo -pix_fmt bgr24 -`` hands back exactly the BGR frame the decoder wants
with no Python binding to any GPL binary.  A fallback to ``cv2.VideoCapture`` is
kept because the probe's own capture path is proven on this machine.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import threading
import time
from collections import deque
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional, Sequence, Tuple

import numpy as np

import bootstrap  # noqa: F401

from latency_probe import capture as probe_capture
from latency_probe import protocol

from session import RemoteSample, SideSamples

# Where the bundled LGPL ffmpeg lives, from source.  A frozen build ships it beside
# the exe under ``ffmpeg/``; ``resolve_ffmpeg`` finds whichever exists.
REPO_FFMPEG = os.path.join("native-qt", "third_party", "ffmpeg-win64", "bin", "ffmpeg.exe")

DEFAULT_RING_FRAMES = 8
DEFAULT_CAPTURE_WIDTH = 1920
DEFAULT_CAPTURE_HEIGHT = 1080
DEFAULT_CAPTURE_FPS = 60

# The canonical coordinates the generated OBS collection places the two halves at,
# on the 1920x1080 canvas it pins (DESIGN.md section 13 Q7).
CANONICAL_REF_XY = (0, 0)
CANONICAL_RECV_XY = (protocol.BLOCK_W, 0)  # 960, 0

GEOMETRY_CANDIDATES: Tuple[Tuple[str, Tuple[int, int], Tuple[int, int]], ...] = (
    ("1:1", CANONICAL_REF_XY, CANONICAL_RECV_XY),
    ("scaled", CANONICAL_REF_XY, (int(protocol.BLOCK_W * 1920 / 2560), 0)),
)


class CaptureServiceError(RuntimeError):
    pass


# --- frame sources ----------------------------------------------------------

def _creation_flags() -> int:
    if os.name != "nt":
        return 0
    return 0x08000000  # CREATE_NO_WINDOW: no console ever flashes up


def resolve_ffmpeg(explicit: str = "") -> str:
    """The LGPL ffmpeg.exe to pipe frames through, or an error saying where it looked."""
    if explicit and os.path.isfile(explicit):
        return explicit
    here = os.path.dirname(os.path.abspath(__file__))
    candidates = [
        os.path.join(here, "ffmpeg", "ffmpeg.exe"),
        os.path.join(os.path.dirname(os.path.abspath(
            __import__("sys").executable)), "ffmpeg", "ffmpeg.exe"),
    ]
    node = here
    for _ in range(4):
        candidates.append(os.path.join(node, REPO_FFMPEG))
        node = os.path.dirname(node)
    if os.environ.get("LATENCY_TOOL_FFMPEG"):
        candidates.insert(0, os.environ["LATENCY_TOOL_FFMPEG"])
    found = shutil.which("ffmpeg")
    if found:
        candidates.append(found)
    for path in candidates:
        if path and os.path.isfile(path):
            return path
    raise CaptureServiceError(
        "no ffmpeg.exe found. Looked for the repository's LGPL build at "
        f"{REPO_FFMPEG!r} relative to {here!r}, for ffmpeg/ffmpeg.exe beside the tool, "
        "and for ffmpeg on PATH. Set LATENCY_TOOL_FFMPEG=<path> to point at one."
    )


class FfmpegSource:
    """A raw BGR24 frame pipe: ``ffmpeg``'s DirectShow input, or a video file.

    One child process, one pipe, and no Python binding to any media library.  A
    frame is ``width * height * 3`` bytes; a short read is the end of the stream
    (a file), not a corrupt frame, and is reported as ``None``.

    The blocking read happens on a reader thread rather than inline: on Windows a
    pipe is not a socket, ``select.select`` raises ``WinError 10038`` on one, and a
    blocking read would pin the caller for as long as the camera takes to deliver.
    """

    label = "ffmpeg"

    def __init__(self, ffmpeg: str, args: Sequence[str], width: int, height: int,
                 label: str):
        self.ffmpeg = ffmpeg
        self.width = int(width)
        self.height = int(height)
        self.label = label
        self._args = list(args)
        self._proc: Optional[subprocess.Popen] = None
        self._stderr: List[str] = []
        self._stderr_thread: Optional[threading.Thread] = None
        self._reader_thread: Optional[threading.Thread] = None
        self._queue: "deque[np.ndarray]" = deque()
        self._queue_lock = threading.Lock()
        self._queue_space = threading.Condition(self._queue_lock)
        self._stopping = threading.Event()
        self._nbytes = self.width * self.height * 3
        self.frames = 0
        self.short_reads = 0

    @property
    def command(self) -> List[str]:
        return [self.ffmpeg, *self._args]

    def open(self) -> None:
        self._stopping.clear()
        self._proc = subprocess.Popen(
            self.command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            stdin=subprocess.DEVNULL, bufsize=0, creationflags=_creation_flags())

        def drain_stderr() -> None:
            assert self._proc is not None and self._proc.stderr is not None
            for raw in self._proc.stderr:
                line = raw.decode("utf-8", "replace").rstrip()
                if line:
                    self._stderr.append(line)
                    del self._stderr[:-50]

        def pump() -> None:
            assert self._proc is not None and self._proc.stdout is not None
            stream = self._proc.stdout
            while not self._stopping.is_set():
                buf = bytearray()
                try:
                    while len(buf) < self._nbytes:
                        chunk = stream.read(self._nbytes - len(buf))
                        if not chunk:
                            break
                        buf.extend(chunk)
                except (ValueError, OSError):
                    break
                if len(buf) != self._nbytes:
                    self.short_reads += 1
                    break
                frame = np.frombuffer(bytes(buf), dtype=np.uint8).reshape(
                    self.height, self.width, 3)
                self.frames += 1
                with self._queue_space:
                    # Newest wins: a slow consumer must not build a backlog of
                    # 6 MB frames inside this source as well as the service's ring.
                    while len(self._queue) >= 4:
                        self._queue.popleft()
                    self._queue.append(frame)
                    self._queue_space.notify_all()

        self._stderr_thread = threading.Thread(target=drain_stderr, name="ffmpeg-stderr",
                                               daemon=True)
        self._stderr_thread.start()
        self._reader_thread = threading.Thread(target=pump, name="ffmpeg-reader",
                                               daemon=True)
        self._reader_thread.start()

    def read(self, timeout_s: float = 0.25) -> Optional[np.ndarray]:
        if self._proc is None:
            self.open()
        with self._queue_space:
            if not self._queue and not self._stopping.is_set():
                self._queue_space.wait(timeout_s)
            return self._queue.popleft() if self._queue else None

    def errors(self) -> str:
        return " | ".join(self._stderr[-4:])

    def release(self) -> None:
        self._stopping.set()
        proc, self._proc = self._proc, None
        if proc is None:
            return
        for step in (proc.terminate, proc.kill):
            try:
                step()
            except Exception:
                pass
            try:
                proc.wait(timeout=1.0)
                break
            except Exception:
                continue
        for stream in (proc.stdout, proc.stderr):
            try:
                if stream is not None:
                    stream.close()
            except Exception:
                pass
        with self._queue_space:
            self._queue.clear()
            self._queue_space.notify_all()
        for thread in (self._reader_thread, self._stderr_thread):
            if thread is not None:
                thread.join(timeout=1.0)
        self._reader_thread = self._stderr_thread = None


def dshow_source(device: str, width: int = DEFAULT_CAPTURE_WIDTH,
                 height: int = DEFAULT_CAPTURE_HEIGHT, fps: int = DEFAULT_CAPTURE_FPS,
                 ffmpeg: str = "") -> FfmpegSource:
    """The OBS virtual camera (or any DirectShow device) as a raw BGR24 pipe."""
    args = [
        "-hide_banner", "-loglevel", "error", "-nostdin",
        "-f", "dshow", "-rtbufsize", "64M",
        "-video_size", f"{int(width)}x{int(height)}",
        "-framerate", str(int(fps)),
        "-i", f"video={device}",
        "-f", "rawvideo", "-pix_fmt", "bgr24", "-",
    ]
    return FfmpegSource(resolve_ffmpeg(ffmpeg), args, width, height,
                        f"ffmpeg dshow[{device}] {width}x{height}@{fps}")


def file_source(path: str, width: int = DEFAULT_CAPTURE_WIDTH,
                height: int = DEFAULT_CAPTURE_HEIGHT,
                ffmpeg: str = "", realtime: bool = True) -> FfmpegSource:
    """A recorded clip as the same raw BGR24 pipe.  No camera, no OBS.

    This exists so the capture -> decode -> report path can be exercised offline,
    which is the only form of end-to-end run available on a machine with no live
    scene.  It is not a measurement of anything: see the tool's README.

    ``realtime`` paces the clip at its own frame rate (``-re``), which is what a
    live camera does.  Turn it off to get through a long clip quickly; the achieved
    rate is reported either way.
    """
    args = [
        "-hide_banner", "-loglevel", "error", "-nostdin",
    ]
    if realtime:
        args.append("-re")
    args += [
        "-i", path,
        "-vf", f"scale={int(width)}:{int(height)}",
        "-f", "rawvideo", "-pix_fmt", "bgr24", "-",
    ]
    return FfmpegSource(resolve_ffmpeg(ffmpeg), args, width, height,
                        f"ffmpeg file[{os.path.basename(path)}]" +
                        ("" if realtime else " (as fast as it decodes)"))


class OpenCvSource:
    """``cv2.VideoCapture`` by device name: the probe's own proven capture path.

    Kept as the fallback for the case the ffmpeg pipe cannot open the device.  It
    is the only path in this tool that touches ``opencv-python``'s video I/O, and
    it is why the suspected-GPL ``opencv_videoio_ffmpeg500_64.dll`` question in
    DESIGN.md Q10 is not fully closed by choosing the pipe.
    """

    def __init__(self, device: str, width: int = DEFAULT_CAPTURE_WIDTH,
                 height: int = DEFAULT_CAPTURE_HEIGHT, fps: int = DEFAULT_CAPTURE_FPS):
        self._inner = probe_capture.VirtualCamera(name=device, width=width,
                                                  height=height, fps=fps)
        self.label = "opencv " + device

    def open(self) -> None:
        self._inner.open()
        self.label = "opencv " + self._inner.label

    def read(self, timeout_s: float = 0.25) -> Optional[np.ndarray]:
        return self._inner.read()

    def errors(self) -> str:
        return ""

    def release(self) -> None:
        self._inner.release()


# --- the shared capture instance -------------------------------------------

@dataclass
class Geometry:
    """Where the decoder looks, and how that was decided."""

    name: str = "unprobed"
    frame_size: Tuple[int, int] = (0, 0)
    ref_xy: Tuple[int, int] = CANONICAL_REF_XY
    recv_xy: Tuple[int, int] = CANONICAL_RECV_XY
    detail: str = ""
    probed: bool = False

    def with_frame(self, frame: np.ndarray) -> "Geometry":
        out = Geometry(self.name, (int(frame.shape[1]), int(frame.shape[0])),
                       self.ref_xy, self.recv_xy, self.detail, self.probed)
        return out

    def to_dict(self) -> Dict[str, object]:
        return {"hypothesis": self.name, "frame_size": list(self.frame_size),
                "ref_xy": list(self.ref_xy), "recv_xy": list(self.recv_xy),
                "probed": self.probed, "detail": self.detail}


def decode_hypotheses(frame: np.ndarray,
                      candidates: Sequence[Tuple[str, Tuple[int, int], Tuple[int, int]]]
                      = GEOMETRY_CANDIDATES
                      ) -> Tuple[Optional[Geometry], List[str]]:
    """Try each geometry hypothesis on one frame; report what failed and why.

    The decoder already rejects a wrong geometry loudly rather than decoding
    nonsense (``cell width ... off the canonical``, ``registration failed``), which
    is what makes a two-hypothesis probe cheap and honest.
    """
    failures: List[str] = []
    for name, ref_xy, recv_xy in candidates:
        try:
            protocol.decode(frame, ref_xy)
        except protocol.PatternError as exc:
            failures.append(f"left half at {ref_xy} ({name}): {exc}")
            continue
        try:
            protocol.decode(frame, recv_xy)
        except protocol.PatternError as exc:
            failures.append(f"right half at {recv_xy} ({name}): {exc}")
            continue
        detail = (f"hypothesis {name!r}: both halves decoded at {ref_xy} and {recv_xy} "
                  f"on a {frame.shape[1]}x{frame.shape[0]} frame")
        return Geometry(name, (frame.shape[1], frame.shape[0]), ref_xy, recv_xy,
                        detail, True), failures
    return None, failures


def diagnose(failures: Sequence[str], device: str) -> str:
    """Which of the three edges is missing, from the decoder's own errors."""
    text = " ".join(failures)
    left_bad = "left half" in text
    right_bad = "right half" in text
    if left_bad and right_bad:
        return (
            f"Neither half decoded on frames from {device!r}. Three possibilities, in "
            "order: the frames are not the OBS virtual camera (the device name above is "
            "the answer), the virtual camera is not started (OBS serves a static "
            "placeholder until it is), or the scene being output does not show both "
            "halves."
        )
    if left_bad:
        return (
            "The left half did not decode. That half is this machine's own pattern, seen "
            "directly from its Spout sender: check that the tool is publishing (the "
            "'Start Spout sender' button) and that OBS's Spout2 Capture source names the "
            "same sender. A sender started from inside this repository's tree cannot "
            "register at all -- Spout's registry write is denied there (err=5)."
        )
    if right_bad:
        return (
            "The right half did not decode. That half is the partner's pattern arriving "
            "through the browser source: check the room, stream id and password in the "
            "generated collection, that the partner is publishing, and that the SBS "
            "Alpha Unpack filter is enabled on the browser source."
        )
    return "Neither half decoded, and the decoder's reasons are above."


class CaptureService:
    """The only owner of a capture device in this process.

    A reader thread pulls frames and pushes them into a bounded ring, dropping the
    oldest when the decoders fall behind.  The preview, the badges and the
    measurement all read that one ring, so the preview really is the frames the
    measurement sees.
    """

    def __init__(self, ring_frames: int = DEFAULT_RING_FRAMES):
        self._ring: deque = deque()
        self._lock = threading.Lock()
        self._space = threading.Condition(self._lock)
        self._stop = threading.Event()
        self._reader: Optional[threading.Thread] = None
        self._source = None
        self.source_label = ""
        self.ring_frames = max(2, int(ring_frames))
        self.geometry = Geometry()
        self.frames_read = 0
        self.frames_null = 0
        self.frames_dropped_by_decoder = 0
        self.last_error = ""
        self.static_warning = ""
        self._first_frame: Optional[np.ndarray] = None

    # -- lifecycle -----------------------------------------------------------

    def open(self, source) -> None:
        self.close()
        source.open()
        self._source = source
        self.source_label = getattr(source, "label", type(source).__name__)
        self._stop.clear()
        self.frames_read = self.frames_null = self.frames_dropped_by_decoder = 0
        self.static_warning = ""
        self._first_frame = None
        self._reader = threading.Thread(target=self._read_loop, name="capture-reader",
                                        daemon=True)
        self._reader.start()

    def close(self) -> None:
        self._stop.set()
        with self._space:
            self._space.notify_all()
        reader, self._reader = self._reader, None
        if reader is not None:
            reader.join(timeout=2.0)
        source, self._source = self._source, None
        if source is not None:
            try:
                source.release()
            except Exception:
                pass
        with self._lock:
            self._ring.clear()

    @property
    def open_(self) -> bool:
        return self._source is not None

    # -- the reader ----------------------------------------------------------

    def _read_loop(self) -> None:
        source = self._source
        nulls = 0
        while not self._stop.is_set() and source is self._source:
            try:
                frame = source.read()
            except Exception as exc:  # a device that vanishes mid-run
                self.last_error = f"{type(exc).__name__}: {exc}"
                break
            if frame is None:
                self.frames_null += 1
                nulls += 1
                if nulls > 400:
                    self.last_error = (
                        f"the source returned no frame 400 times in a row. "
                        f"{getattr(source, 'errors', lambda: '')()}"
                    )
                    break
                continue
            nulls = 0
            self.frames_read += 1
            if self._first_frame is None:
                self._first_frame = frame
                self.geometry = self.geometry.with_frame(frame)
            elif not self.static_warning and self.frames_read == 90:
                if np.array_equal(frame[::8, ::8], self._first_frame[::8, ::8]):
                    self.static_warning = (
                        "the source has served 90 identical frames: it is not a live "
                        "picture. If this is the OBS virtual camera, it is not started - "
                        "OBS serves a static logo placeholder until you click Start "
                        "Virtual Camera."
                    )
            with self._space:
                if len(self._ring) >= self.ring_frames:
                    self._ring.popleft()
                    self.frames_dropped_by_decoder += 1
                self._ring.append(frame)
                self._space.notify_all()

    # -- subscribers ---------------------------------------------------------

    def latest(self) -> Optional[np.ndarray]:
        with self._lock:
            return self._ring[-1] if self._ring else None

    def wait_frame(self, timeout_s: float) -> Optional[np.ndarray]:
        with self._space:
            if not self._ring and not self._stop.is_set():
                self._space.wait(timeout_s)
            return self._ring[-1] if self._ring else None

    def _pop(self, timeout_s: float = 0.2):
        with self._space:
            deadline = time.perf_counter() + timeout_s
            while not self._ring and not self._stop.is_set():
                remaining = deadline - time.perf_counter()
                if remaining <= 0:
                    return None
                self._space.wait(remaining)
            return self._ring.popleft() if self._ring else None

    # -- the geometry probe --------------------------------------------------

    def probe_geometry(self, timeout_s: float = 5.0) -> Geometry:
        """One frame, both hypotheses, once each.  Never runs twice."""
        if self.geometry.probed:
            return self.geometry
        frame = self.ring_peek(timeout_s)
        if frame is None:
            return self.geometry
        got, failures = decode_hypotheses(frame)
        if got is not None:
            self.geometry = got
            return got
        self.geometry = self.geometry.with_frame(frame)
        self.geometry.detail = diagnose(failures, self.source_label) + " Decoder said: " + \
            " / ".join(failures[:4])
        return self.geometry

    def ring_peek(self, timeout_s: float = 5.0) -> Optional[np.ndarray]:
        with self._space:
            if not self._ring:
                self._space.wait(timeout_s)
            return self._ring[-1] if self._ring else None

    # -- the run -------------------------------------------------------------

    def capture_session(self, seconds: float, mode: str = "partner",
                        ramp_hz: float = 240.0, sender: str = "latency-tool",
                        location: str = "", decoders: int = 2,
                        progress: Optional[Callable[[Dict[str, object]], None]] = None,
                        ready_timeout_s: float = 15.0,
                        abort: Optional[threading.Event] = None) -> SideSamples:
        """Decode both halves of every frame on the ring for ``seconds``.

        ``mode`` decides which half is this side's own pattern:

        * ``"partner"`` -- the partner's pattern is on the right (a real two-machine
          run, or the solo rehearsal).  ``delta = own - partner``.
        * ``"host"``    -- this is the host of a solo rehearsal and the right half is
          its OWN pattern coming back, so both halves are its own: ``delta`` is then
          a round trip on one clock and every sample says so (see Mode B).

        ``location`` is whatever the person typed about where they are.  It is carried
        into the samples so the report can name the two places a figure describes; it
        is not derived from the machine and nothing reads it.
        """
        if mode not in ("partner", "host"):
            raise CaptureServiceError(f"mode must be 'partner' or 'host', not {mode!r}")
        can_decode = protocol.decode
        result = SideSamples(role="host" if mode == "host" else "partner",
                            capture_label=self.source_label, ramp_hz=float(ramp_hz),
                            sender=sender, location=location)
        result.geometry = self.geometry.name
        result.frame_size = list(self.geometry.frame_size)
        result.ref_xy = list(self.geometry.ref_xy)
        result.recv_xy = list(self.geometry.recv_xy)

        stop = threading.Event()
        lock = threading.Lock()
        samples: List[RemoteSample] = []
        rejected = 0
        reasons: Dict[str, int] = {}
        duplicates = 0
        decoded_frames = 0
        last_sample_key: Optional[Tuple[int, int]] = None
        started_utc = int(time.time() * 1000)
        started = time.perf_counter()
        deadline = started + float(seconds)

        def worker() -> None:
            nonlocal rejected, duplicates, decoded_frames, last_sample_key
            while not stop.is_set() and time.perf_counter() < deadline:
                frame = self._pop(0.2)
                if frame is None:
                    continue
                ref_xy, recv_xy = self.geometry.ref_xy, self.geometry.recv_xy
                try:
                    ref = can_decode(frame, ref_xy)
                except protocol.PatternError as exc:
                    with lock:
                        rejected += 1
                        key = _reason_key(str(exc))
                        reasons[key] = reasons.get(key, 0) + 1
                    continue
                try:
                    recv = can_decode(frame, recv_xy)
                except protocol.PatternError as exc:
                    with lock:
                        rejected += 1
                        key = _reason_key(str(exc))
                        reasons[key] = reasons.get(key, 0) + 1
                    continue
                with lock:
                    decoded_frames += 1
                    key = (ref.counter, recv.counter)
                    if last_sample_key == key:
                        duplicates += 1
                        continue
                    # The UTC day travels in the pattern, so a sample spanning
                    # midnight is one subtraction rather than a rejection.  Anything
                    # else is not a latency and the millisecond argument is meaningless.
                    day_delta = ref.day - recv.day
                    spans_midnight = day_delta == 1 and ref.ms_of_day < recv.ms_of_day
                    if day_delta != 0 and not spans_midnight:
                        rejected += 1
                        reasons["utc day mismatch"] = reasons.get("utc day mismatch", 0) + 1
                        continue
                    last_sample_key = key
                    own, other = (ref, recv) if mode == "host" else (recv, ref)
                    samples.append(RemoteSample(
                        i=len(samples),
                        counter_own=own.counter,
                        counter_partner=other.counter,
                        delta_ms=float(ref.utc_ms - recv.utc_ms),
                        utc_own_ms=own.utc_ms,
                        utc_partner_ms=other.utc_ms,
                        phase_own=own.phase,
                        phase_partner=other.phase,
                        captured_utc_ms=int(time.time() * 1000),
                    ))

        workers = [threading.Thread(target=worker, name=f"decoder-{i}", daemon=True)
                   for i in range(max(1, int(decoders)))]
        # A run starts when the ring holds frames, not before, or the first decode
        # would spend its time waiting for a camera that has not delivered yet.
        self.ring_peek(ready_timeout_s)
        for w in workers:
            w.start()
        while time.perf_counter() < deadline:
            if abort is not None and abort.is_set():
                break
            time.sleep(0.2)
            if progress is not None:
                with lock:
                    progress({"samples": len(samples), "rejected": rejected,
                              "frames_decoded": decoded_frames,
                              "elapsed_s": round(time.perf_counter() - started, 2)})
        stop.set()
        for w in workers:
            w.join(timeout=5.0)
        if abort is not None and abort.is_set():
            result.stop_reason = "stopped by the user before the full duration"
        result.capture_seconds = min(float(seconds),
                                     max(1e-3, time.perf_counter() - started))

        result.samples = samples
        result.rejected = rejected
        result.reject_reasons = reasons
        result.duplicate_captures = duplicates
        result.frames_decoded = decoded_frames
        result.frames_read = self.frames_read
        result.frames_null = self.frames_null
        result.frames_dropped_by_decoder = self.frames_dropped_by_decoder
        result.decode_seconds = time.perf_counter() - started
        result.capture_window_start_utc_ms = started_utc
        result.capture_window_end_utc_ms = int(time.time() * 1000)
        if samples:
            result.published_rate_hz = _published_rate_hz(samples, result.capture_seconds)
        return result


def _published_rate_hz(samples: List[RemoteSample], seconds: float) -> Optional[float]:
    """Own-publisher frames per second over the run, from the samples' own counters.

    The same identity Mode A uses: over the sampling interval the own publisher
    advanced ``span`` frames, so ``span / seconds`` is the rate it really reached --
    the sender's ``--fps`` is a target it need not hit, which is what makes the
    240 fps / 240 Hz ramp assumption checkable.
    """
    if seconds <= 0 or len(samples) < 2:
        return None
    counters = [s.counter_own for s in samples]
    span = sum(protocol.drop_count(a, b) for a, b in zip(counters, counters[1:]))
    if span <= 0:
        return None
    return span / seconds


def _reason_key(msg: str) -> str:
    for lead in ("registration failed", "checksum mismatch", "counter mirror",
                 "cell width", "row contrast", "phase ramp contrast",
                 "grid does not fit", "cell outside", "seconds digits",
                 "decoded milliseconds-of-day", "too small"):
        if msg.startswith(lead):
            return lead
    return msg.split(":")[0][:60]


def decode_one(frame: np.ndarray, geometry: Geometry) -> Tuple[Optional[protocol.Decoded],
                                                               Optional[protocol.Decoded],
                                                               str]:
    """Decode both halves once.  Used by the badges and by nothing else."""
    try:
        ref = protocol.decode(frame, geometry.ref_xy)
    except protocol.PatternError as exc:
        return None, None, f"LEFT: {exc}"
    try:
        recv = protocol.decode(frame, geometry.recv_xy)
    except protocol.PatternError as exc:
        return ref, None, f"RIGHT: {exc}"
    return ref, recv, ""
