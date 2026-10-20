"""The three measurement modes.

Mode A -- local two-up, the precise one.  Both instants live in one captured
frame, so everything downstream of the composite (OBS render, virtual-camera
hop, capture) is common mode and cancels.

Mode B -- remote echo, clock-free.  One clock, round trip, halved for a one-way
estimate with the symmetry assumption stated in the output.

Mode C -- remote one-way, with the offset handshake.  A one-way figure is never
printed without its offset, its method and its uncertainty.

Statistics deliberately exclude the mean: the brief asks for p50, min, p90, the
duplicate rate, the drop count, and the spread across repeat runs.
"""

from __future__ import annotations

import json
import os
import time
from collections import Counter
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional, Tuple

import numpy as np

from . import protocol
from .clock import OffsetError, OffsetResult, percentile, spread_ms

FRAME_MS = 1000.0 / 60.0

# The ramp's phase is deliberately NOT folded into the measured delta.  A ramp step
# is `1000 / ramp_hz` ms - 4.233 ms at the demo's 236.25 Hz - which is coarser than
# the 1 ms the UTC field already carries, so folding it in replaces a finer grid with
# a coarser one.  Measured on the 33.3 ms demo clip: folded p50 33.862 with a spread
# of 8.466 ms across the run, against p50 33.0 with a spread of 1.0 ms unfolded, the
# latter being exactly the clip's own per-frame integer difference.  The phase also
# carries nothing the field does not, because the sender derives it from the same
# integer-millisecond instant it writes into the field (`sender.py`).  It is decoded
# and reported per half as `phase_ref_hist` / `phase_recv_hist`, which is what it is
# good for: showing where inside the sender's frame grid each side sampled, and
# making aliasing visible.


# --- Mode A -----------------------------------------------------------------

@dataclass
class Sample:
    index: int
    delta_ms: float          # reference instant - received instant, ramp step folded in
    counter_ref: int
    counter_recv: int
    gap_frames: int          # counter difference; a difference is the drop detector
    phase_ref: int
    phase_recv: int
    margin: float
    utc_ref_ms: int
    utc_recv_ms: int
    captured_mono_s: float = 0.0
    captured_utc_ms: int = 0


@dataclass
class CapturedRun:
    """Pass one's output: the frames, and when each was captured.  No decoding."""

    frames: List[np.ndarray] = field(default_factory=list)
    captured_mono_s: List[float] = field(default_factory=list)
    captured_utc_ms: List[int] = field(default_factory=list)
    ref_xy: Tuple[int, int] = (0, 0)
    recv_xy: Tuple[int, int] = (960, 0)
    frames_read: int = 0
    frames_null: int = 0
    capture_seconds: float = 0.0
    capture_rate_hz: Optional[float] = None
    sample_every: int = 1
    capture_label: str = ""
    reference_label: str = ""
    ramp_hz: float = 240.0
    bytes_held: int = 0
    truncated: bool = False
    stop_reason: str = ""

    def summary(self) -> Dict[str, object]:
        return {
            "frames_stored": len(self.frames),
            "frames_read": self.frames_read,
            "frames_null": self.frames_null,
            "capture_seconds": round(self.capture_seconds, 3),
            "capture_rate_hz": (round(self.capture_rate_hz, 2)
                                if self.capture_rate_hz else None),
            "sample_every": self.sample_every,
            "ramp_hz": self.ramp_hz,
            "bytes_held": self.bytes_held,
            "truncated": self.truncated,
            "stop_reason": self.stop_reason,
            "capture_source": self.capture_label,
            "note": "capture-only pass: nothing was decoded, so the capture could "
                    "run as fast as the source delivers frames",
        }


def _counter_span(counters: List[int]) -> int:
    """Frames a 16-bit counter advanced over a series, wrap included.

    Increments are summed one step at a time.  A single modular difference between
    the ends loses a whole wrap, which is a silent zero for a run that lost
    thousands of frames.
    """
    if len(counters) < 2:
        return 0
    return sum(protocol.drop_count(a, b) for a, b in zip(counters, counters[1:]))


@dataclass
class ModeAResult:
    """One Mode A run: many captured frames, two decoded halves in each."""

    samples: List[Sample] = field(default_factory=list)
    rejected: int = 0
    reject_reasons: Dict[str, int] = field(default_factory=dict)
    duplicate_captures: int = 0
    frames_read: int = 0
    frames_null: int = 0
    capture_label: str = ""
    reference_label: str = ""
    seconds: float = 0.0
    sample_every: int = 1
    ramp_hz: float = 240.0
    capture_seconds: float = 0.0
    decode_seconds: float = 0.0
    capture_rate_hz: Optional[float] = None

    def deltas(self) -> List[float]:
        return [s.delta_ms for s in self.samples]

    def path_gaps(self) -> List[int]:
        """Counter advance of the received half between consecutive samples.

        A step of 1 means one new published frame arrived per captured frame.  It
        is not automatically a drop count: how many frames the publisher advances
        per captured frame is fixed by the two rates and by ``sample_every``, and
        that cadence is removed before anything is called a drop.
        """
        return [protocol.drop_count(a.counter_recv, b.counter_recv)
                for a, b in zip(self.samples, self.samples[1:])]

    def cadence_frames(self) -> int:
        """The publisher-frame advance one sampling step normally shows.

        The MODE of the observed steps, not the median.  A rate ratio of two, for
        example, makes every third step a duplicate with a gap of zero; the mode
        is still the true cadence, while a median can be dragged down to the
        duplicate value -- and a cadence measured too low under-reports drops.
        """
        return max(1, self.gap_histogram().most_common(1)[0][0])

    def gap_histogram(self) -> Counter:
        return Counter(self.path_gaps())

    def reference_span(self) -> int:
        """Frames the reference half advanced over the accepted samples.

        The span is the SUM of the per-step differences, not one difference from
        the first counter to the last.  ``drop_count`` is modular, so a run longer
        than 65,536 published frames -- 18.2 minutes at 60 fps -- would have a whole
        wrap cancel in a single difference and report no loss at all.  Summing
        cannot cancel.
        """
        return _counter_span([s.counter_ref for s in self.samples])

    def received_span(self) -> int:
        """Frames the received half advanced over the accepted samples."""
        return _counter_span([s.counter_recv for s in self.samples])

    def counter_drops(self) -> int:
        """Frames that were published but never shown on the received path.

        This is an identity, not an estimate: over the same sampling interval the
        reference half advanced ``R`` published frames and the received half
        advanced ``r``, so ``R - r`` frames never arrived.  It is independent of
        the routing delay and of how many frames the publisher produces per
        captured frame, which is why the reference counter, not an interval
        heuristic, is the authority here.
        """
        return max(0, self.reference_span() - self.received_span())

    def repeated_frame_steps(self) -> int:
        """Steps where the received counter did not advance at all.

        A repeated picture: a queued or repeated frame, which the counter detects
        and the eye does not.  A captured frame that repeats the previous one --
        both counters unchanged -- is not a measurement and never reaches the
        samples (see ``duplicate_captures``), so a zero here means the reference
        advanced while the received half did not.  Note that a receiver falling
        permanently behind produces the same signature, and the pattern cannot tell
        the two apart.
        """
        return sum(1 for g in self.path_gaps() if g == 0)

    def summary(self) -> Dict[str, object]:
        d = self.deltas()
        if not d:
            return {"mode": "A", "n": 0, "error": "no frames decoded; nothing to report",
                    "rejected": self.rejected, "reject_reasons": dict(sorted(self.reject_reasons.items())),
                    "duplicate_captures": self.duplicate_captures,
                    "frames_read": self.frames_read, "frames_null": self.frames_null,
                    "capture_source": self.capture_label}
        gaps = [s.gap_frames for s in self.samples]
        path = self.path_gaps()
        cadence = self.cadence_frames()
        return {
            "mode": "A",
            "n": len(d),
            "delta_ms": {
                "min": round(min(d), 3),
                "p50": round(percentile(d, 50), 3),
                "p90": round(percentile(d, 90), 3),
                "max": round(max(d), 3),
                "spread_within_run": round(spread_ms(d), 3),
                "ramp_hz": self.ramp_hz,
                "note": "the difference of the two decoded UTC millisecond fields, so "
                        "the resolution is 1 ms. The ramp phase is reported per half as "
                        "phase_ref_hist/phase_recv_hist and is NOT folded in: a ramp "
                        f"step here is {1000.0 / self.ramp_hz:.3f} ms, coarser than the "
                        "field it would replace",
            },
            "routing_delay_frames": {
                "min": int(min(gaps)),
                "p50": int(percentile(gaps, 50)),
                "max": int(max(gaps)),
                "note": "reference counter minus received counter: the delay in "
                        "published frames, not a drop count",
            },
            "frame_accounting": {
                "counter_ref_first": self.samples[0].counter_ref,
                "counter_ref_last": self.samples[-1].counter_ref,
                "counter_recv_first": self.samples[0].counter_recv,
                "counter_recv_last": self.samples[-1].counter_recv,
                "reference_span": self.reference_span(),
                "received_span": self.received_span(),
                "published_rate_hz": (round(self.reference_span() / self.capture_seconds, 1)
                                      if self.capture_seconds else None),
                "dropped_total": self.counter_drops(),
                "repeated_frame_steps": self.repeated_frame_steps(),
                "cadence_frames_per_step": cadence,
                "gap_histogram": {str(k): v for k, v in sorted(self.gap_histogram().items())},
                "note": "dropped_total is reference_span - received_span: frames "
                        "published over the interval that never appeared on the "
                        "received path. Both spans are summed step by step, so a "
                        "full 16-bit wrap cannot cancel one. A zero gap is a "
                        "repeated frame OR a receiver that has fallen behind; the "
                        "counter cannot tell those apart. published_rate_hz is the "
                        "rate the reference source was actually published at over the "
                        "capture, which is what makes routing_delay_frames convertible "
                        "to ms, and what the four-steps-per-frame ramp assumption "
                        "depends on - the sender's --fps is a target it need not reach.",
            },
            "duplicate_rate": round(self.repeated_frame_steps() / len(path), 4) if path else 0.0,
            "duplicate_captures": self.duplicate_captures,
            "rejected": self.rejected,
            "reject_reasons": dict(sorted(self.reject_reasons.items())),
            "frames_read": self.frames_read,
            "frames_null": self.frames_null,
            "capture_seconds": round(self.capture_seconds, 3),
            "decode_seconds": round(self.decode_seconds, 3),
            "capture_rate_hz": (round(self.capture_rate_hz, 2)
                                if self.capture_rate_hz else None),
            "decode_rate_hz": round(len(d) / self.decode_seconds, 2) if self.decode_seconds else None,
            "sample_every": self.sample_every,
            "capture_source": self.capture_label,
            "reference_source": self.reference_label,
            "phase_ref_hist": _hist([s.phase_ref for s in self.samples]),
            "phase_recv_hist": _hist([s.phase_recv for s in self.samples]),
            "ramp_coverage": _ramp_coverage([s.phase_recv for s in self.samples]),
            "uncertainty": (
                "exact modulo the reference source's hold time: both instants come "
                "from one captured frame, so the OBS render, the virtual-camera hop "
                "and the capture are common mode"
            ),
            "notes": [
                "delta = reference instant - received instant, both decoded from one frame",
                "delta is the difference of the two decoded UTC millisecond fields, so "
                "its resolution is 1 ms; the ramp phase is reported separately as a "
                "sampling-phase diagnostic and is deliberately not folded in (a ramp "
                "step is coarser than the field below 1000 Hz, and the sender derives "
                "the phase from the same integer-millisecond instant it writes)",
                "delta includes the browser source's own decode and internal buffering: "
                "it is what OBS's browser source is showing, not bare WebRTC receiver latency",
                "duplicate_captures counts stored frames that repeated the previous "
                "sample exactly; they are not measurements and are kept out of n and "
                "out of every statistic",
                "p90 over a run and the spread across repeat runs are both reported; "
                "no mean is printed",
            ],
        }


def _ramp_coverage(phases: List[int]) -> Dict[str, object]:
    """Whether the ramp actually resolved sub-frame detail, or aliased.

    A ramp that only ever shows a subset of its four steps carries no sub-frame
    information, and saying so is the difference between a measurement and a
    confident-looking artefact.
    """
    seen = sorted(set(phases))
    return {
        "steps_seen": seen,
        "distinct": len(seen),
        "ramp_resolution": (
            "the ramp visited every step, so the phase discriminates within the frame "
            "interval as a SAMPLING diagnostic. It does not enter delta, which is the "
            "UTC field's difference at 1 ms" if len(seen) == 4 else
            f"the ramp only ever showed {seen}. It is aliasing against the publisher's "
            "frame grid, so the phase carries no within-interval information in this "
            "run. Raise the publisher's rate above the app's sample rate, or use a ramp "
            "rate that is not an integer multiple of the frame rate."
        ),
    }


def _hist(vals: List[int]) -> Dict[str, int]:
    out: Dict[str, int] = {}
    for v in vals:
        out[str(v)] = out.get(str(v), 0) + 1
    return dict(sorted(out.items(), key=lambda kv: int(kv[0])))


def run_mode_a_capture(capture, ref_xy: Tuple[int, int], recv_xy: Tuple[int, int],
                       duration_s: float,
                       max_frames: Optional[int] = None,
                       max_bytes: int = 3_000_000_000,
                       stop_on_null: bool = True,
                       sample_every: int = 1,
                       ramp_hz: float = 240.0) -> "CapturedRun":
    """Pass one: store the frames and the instant each was captured.  No decoding.

    Decoding costs tens of milliseconds per block, which is hopeless inside a
    60 fps capture loop -- but real-time decoding is not needed, because one
    captured frame contains both instants.  Storing first means the capture never
    drops a frame on the decoder's account, and the cost moves to a second pass
    where nothing is time-critical.

    ``ramp_hz`` is the publisher's ramp rate.  It is not decoded from the picture
    -- the phase field carries the step, not the rate -- so it travels with the
    capture and is what the second pass folds the phase in against.

    Returns when ``duration_s`` elapses, ``max_frames`` frames are stored or the
    stored frames' total size reaches ``max_bytes``; ``stop_reason`` says which.
    The byte budget is the same one ``capture_frames`` carries, and it is here for
    the same reason: a 1920x1080 BGR frame costs 6.2 MB, so an unbounded capture
    grows until the machine runs out of memory.
    """
    run = CapturedRun(capture_label=getattr(capture, "label", "unknown"),
                      reference_label="", ref_xy=ref_xy, recv_xy=recv_xy)
    run.sample_every = max(1, int(sample_every))
    run.ramp_hz = float(ramp_hz)
    t0 = time.perf_counter()
    idx = 0
    picked = 0
    while True:
        if duration_s and time.perf_counter() - t0 >= duration_s:
            run.stop_reason = "duration reached"
            break
        if max_frames is not None and idx >= max_frames:
            run.stop_reason = f"max_frames {max_frames} reached"
            break
        if run.bytes_held >= max_bytes:
            run.truncated = True
            run.stop_reason = f"byte budget {max_bytes} reached"
            break
        frame = capture.read()
        idx += 1
        if frame is None:
            run.frames_null += 1
            if stop_on_null or run.frames_null > 120:
                run.stop_reason = "the source returned no frame"
                break
            continue
        run.frames_read += 1
        picked += 1
        if picked % run.sample_every:
            continue
        stored = np.ascontiguousarray(frame)
        run.frames.append(stored)
        run.bytes_held += int(stored.nbytes)
        run.captured_mono_s.append(time.perf_counter())
        run.captured_utc_ms.append(int(time.time() * 1000))
    run.capture_seconds = time.perf_counter() - t0
    run.capture_rate_hz = (len(run.frames) / run.capture_seconds
                           if run.capture_seconds else None)
    return run


def run_mode_a_decode(run: "CapturedRun",
                      progress: Optional[Callable[[int, int], None]] = None
                      ) -> ModeAResult:
    """Pass two: decode the stored frames and reduce them to one result."""
    from concurrent.futures import ThreadPoolExecutor

    res = ModeAResult(capture_label=run.capture_label,
                      reference_label=run.reference_label)
    res.sample_every = run.sample_every
    res.ramp_hz = float(run.ramp_hz)
    res.frames_read = run.frames_read
    res.frames_null = run.frames_null
    res.capture_seconds = run.capture_seconds
    res.capture_rate_hz = run.capture_rate_hz
    t0 = time.perf_counter()
    executor = ThreadPoolExecutor(max_workers=2)
    try:
        for i, frame in enumerate(run.frames):
            fut_ref = executor.submit(protocol.decode, frame, run.ref_xy)
            fut_recv = executor.submit(protocol.decode, frame, run.recv_xy)
            try:
                ref = fut_ref.result()
            except protocol.PatternError as exc:
                fut_recv.cancel()
                res.rejected += 1
                key = _reason_key(str(exc))
                res.reject_reasons[key] = res.reject_reasons.get(key, 0) + 1
                continue
            try:
                recv = fut_recv.result()
            except protocol.PatternError as exc:
                res.rejected += 1
                key = _reason_key(str(exc))
                res.reject_reasons[key] = res.reject_reasons.get(key, 0) + 1
                continue
            # A stored frame that repeats the previous one exactly -- both counters
            # unchanged -- is the source handing back the same picture, not a new
            # measurement.  Counting it would enter the percentiles twice and
            # inflate the duplicate rate; it is counted on its own instead.
            if (res.samples and ref.counter == res.samples[-1].counter_ref
                    and recv.counter == res.samples[-1].counter_recv):
                res.duplicate_captures += 1
                continue
            # The UTC day is carried in the pattern, so a sample that spans midnight
            # UTC is one subtraction, not a rejection: the received instant sits
            # late in its day and the reference early in the next.  Anything else --
            # a day in the wrong order, or a day apart in the same order -- is not a
            # latency, and the millisecond argument would be meaningless.
            day_delta = ref.day - recv.day
            spans_midnight = (day_delta == 1 and ref.ms_of_day < recv.ms_of_day)
            if day_delta != 0 and not spans_midnight:
                res.rejected += 1
                key = "utc day mismatch"
                res.reject_reasons[key] = res.reject_reasons.get(key, 0) + 1
                continue
            res.samples.append(Sample(
                index=len(res.samples),
                delta_ms=float(ref.utc_ms - recv.utc_ms),
                counter_ref=ref.counter,
                counter_recv=recv.counter,
                gap_frames=int(protocol.drop_count(recv.counter, ref.counter)),
                phase_ref=ref.phase,
                phase_recv=recv.phase,
                margin=min(ref.margin, recv.margin),
                utc_ref_ms=ref.utc_ms,
                utc_recv_ms=recv.utc_ms,
                captured_mono_s=run.captured_mono_s[i],
                captured_utc_ms=run.captured_utc_ms[i],
            ))
            if progress:
                progress(len(res.samples), i + 1)
    finally:
        executor.shutdown(wait=True)
    res.decode_seconds = time.perf_counter() - t0
    return res


def run_mode_a(capture, ref_xy: Tuple[int, int], recv_xy: Tuple[int, int],
               duration_s: float, progress: Optional[Callable[[int, int], None]] = None,
               max_frames: Optional[int] = None,
               stop_on_null: bool = True,
               sample_every: int = 1,
               ramp_hz: float = 240.0) -> ModeAResult:
    """Capture and decode in one call, for callers that do not need the split.

    The split is :func:`run_mode_a_capture` then :func:`run_mode_a_decode`; this
    is the same work with the two passes adjacent, and is what an offline file run
    uses.
    """
    run = run_mode_a_capture(capture, ref_xy, recv_xy, duration_s,
                             max_frames=max_frames, stop_on_null=stop_on_null,
                             sample_every=sample_every, ramp_hz=ramp_hz)
    return run_mode_a_decode(run, progress=progress)


def _reason_key(msg: str) -> str:
    for lead in ("registration failed", "checksum mismatch", "counter mirror",
                 "cell width", "row contrast", "phase ramp contrast",
                 "grid does not fit", "cell outside", "seconds digits",
                 "decoded milliseconds-of-day", "too small"):
        if msg.startswith(lead):
            return lead
    return msg.split(":")[0][:60]


# --- Mode B -----------------------------------------------------------------

@dataclass
class ModeBResult:
    round_trip_ms: List[float] = field(default_factory=list)
    gaps: List[int] = field(default_factory=list)
    rejected: int = 0
    source: str = ""

    def summary(self) -> Dict[str, object]:
        rtt = self.round_trip_ms
        if not rtt:
            return {"mode": "B", "n": 0, "error": "no round trips measured",
                    "rejected": self.rejected, "capture_source": self.source}
        half = [v / 2.0 for v in rtt]
        return {
            "mode": "B",
            "n": len(rtt),
            "round_trip_ms": {
                "min": round(min(rtt), 3),
                "p50": round(percentile(rtt, 50), 3),
                "p90": round(percentile(rtt, 90), 3),
            },
            "one_way_estimate_ms": {
                "min": round(min(half), 3),
                "p50": round(percentile(half, 50), 3),
                "p90": round(percentile(half, 90), 3),
            },
            "assumption": (
                "one-way estimate = round trip / 2, which assumes the forward and "
                "return paths are symmetric; that assumption is NOT measured here"
            ),
            "counter_gap_frames_max": max(self.gaps) if self.gaps else 0,
            "rejected": self.rejected,
            "capture_source": self.source,
            "clock": "one clock only (the host's); no offset is estimated",
            "uncertainty": (
                "remote figure, and an estimate: two PCs, two OBS builds, two browsers"
            ),
        }


def run_mode_b(capture, recv_xy: Tuple[int, int], duration_s: float) -> ModeBResult:
    """Your own pattern returning to you, timed with one clock.

    The decoded grid carries the UTC instant the frame was published; the host's
    own wall clock at capture gives the other end.  Both are the host's clock, so
    no offset is needed.
    """
    res = ModeBResult(source=getattr(capture, "label", "unknown"))
    t0 = time.perf_counter()
    prev = None
    while time.perf_counter() - t0 < duration_s:
        frame = capture.read()
        if frame is None:
            continue
        try:
            got = protocol.decode(frame, block_xy=recv_xy)
        except protocol.PatternError:
            res.rejected += 1
            continue
        now_ms = time.time() * 1000.0
        res.round_trip_ms.append(now_ms - got.utc_ms)
        if prev is not None:
            res.gaps.append(protocol.drop_count(prev, got.counter))
        prev = got.counter
    return res


# --- Mode C -----------------------------------------------------------------

@dataclass
class ModeCResult:
    latency_ms: List[float] = field(default_factory=list)
    offset: Optional[OffsetResult] = None
    source: str = ""
    rejected: int = 0

    def summary(self) -> Dict[str, object]:
        if self.offset is None:
            return {"mode": "C", "n": len(self.latency_ms), "rejected": self.rejected,
                    "error": "no offset handshake: refusing to print a one-way figure"}
        lat = self.latency_ms
        if not lat:
            return {"mode": "C", "n": 0, "rejected": self.rejected,
                    "error": "no frames decoded; nothing to report",
                    "offset": _offset_dict(self.offset)}
        return {
            "mode": "C",
            "n": len(lat),
            "one_way_ms": {
                "min": round(min(lat), 3),
                "p50": round(percentile(lat, 50), 3),
                "p90": round(percentile(lat, 90), 3),
            },
            "offset": _offset_dict(self.offset),
            "uncertainty": (
                f"+-{self.offset.uncertainty_s * 1000:.3f} ms from the handshake's "
                "minimum-delay RTT and its jitter; a remote figure, so an estimate "
                "(two PCs, two OBS builds, two browsers)"
            ),
            "rejected": self.rejected,
            "capture_source": self.source,
        }


def _offset_dict(o: OffsetResult) -> Dict[str, object]:
    return {
        "value_ms": round(o.offset_s * 1000, 3),
        "method": o.method,
        "rtt_ms": round(o.rtt_s * 1000, 3),
        "jitter_ms": round(o.jitter_s * 1000, 3),
        "n": o.n,
        "relay": o.relay,
        "chosen": "minimum-delay sample, not an average",
    }


def run_mode_c(capture, recv_xy: Tuple[int, int], duration_s: float,
               offset: OffsetResult) -> ModeCResult:
    """One-way latency across two machines, with the measured clock offset applied.

    The received grid carries the PUBLISHER's UTC instant, read on the publisher's
    clock.  ``offset.offset_s`` is ``partner - host``, so bringing that reading
    onto this machine's clock means subtracting the offset.  Subtracting is not a
    detail: with a partner clock set 100 ms fast, the wrong sign reports a latency
    200 ms away from the truth.

    Raises :class:`OffsetError` when ``offset`` holds no measurement: the
    answering side of the handshake gets a zero offset, and a zero offset would
    silently print an uncorrected figure.
    """
    offset.require_measured()
    res = ModeCResult(offset=offset, source=getattr(capture, "label", "unknown"))
    t0 = time.perf_counter()
    while time.perf_counter() - t0 < duration_s:
        frame = capture.read()
        if frame is None:
            continue
        try:
            got = protocol.decode(frame, block_xy=recv_xy)
        except protocol.PatternError:
            res.rejected += 1
            continue
        published_host_ms = got.utc_ms - offset.offset_s * 1000.0
        now_host_ms = time.time() * 1000.0
        res.latency_ms.append(now_host_ms - published_host_ms)
    return res


# --- cross-checks -----------------------------------------------------------

def cross_check(b: ModeBResult, c: ModeCResult,
                tolerance_factor: float = 1.0) -> Dict[str, object]:
    """Mode B's round trip and Mode C's one-way figure must agree.

    Disagreement beyond the handshake's measured jitter means the offset estimate
    is bad, and the run must say so rather than print a number.
    """
    if c.offset is None or not b.round_trip_ms or not c.latency_ms:
        return {"checked": False,
                "reason": "need a Mode B round trip, a Mode C one-way figure and an "
                          "offset handshake before the two can be compared"}
    b_one_way = percentile(b.round_trip_ms, 50) / 2.0
    c_one_way = percentile(c.latency_ms, 50)
    budget = c.offset.uncertainty_s * 1000.0 * tolerance_factor
    diff = abs(b_one_way - c_one_way)
    ok = diff <= max(budget, 1e-9)
    return {
        "checked": True,
        "mode_b_one_way_ms": round(b_one_way, 3),
        "mode_c_one_way_ms": round(c_one_way, 3),
        "difference_ms": round(diff, 3),
        "jitter_budget_ms": round(budget, 3),
        "agree": bool(ok),
        "verdict": ("the two methods agree within the handshake uncertainty" if ok else
                    "DISAGREEMENT beyond the handshake uncertainty: the offset estimate "
                    "is bad and this run must not be reported as a latency"),
    }


# --- drift over a run -------------------------------------------------------

def drift_trend(runs: List[Tuple[float, float]]) -> Dict[str, object]:
    """Least-squares trend of a repeated quantity across a session.

    ``runs`` is ``(seconds_since_start, value_ms)``.  Repeating the same quantity
    across a long session is how OBS or encoder timing drift becomes visible.
    """
    if len(runs) < 3:
        return {"checked": False, "reason": "need at least three repeats"}
    t = np.asarray([r[0] for r in runs], dtype=np.float64)
    v = np.asarray([r[1] for r in runs], dtype=np.float64)
    slope, intercept = np.polyfit(t, v, 1)
    resid = v - (slope * t + intercept)
    return {
        "checked": True,
        "n": len(runs),
        "slope_ms_per_s": round(float(slope), 6),
        "slope_ms_per_min": round(float(slope) * 60.0, 4),
        "first_ms": round(float(v[0]), 3),
        "last_ms": round(float(v[-1]), 3),
        "residual_max_ms": round(float(np.abs(resid).max()), 3),
        "verdict": ("no material drift" if abs(slope) * 60.0 < 0.5 else
                    f"drift of {slope * 60.0:+.3f} ms per minute over the run"),
    }


def json_dump(obj: object, path: Optional[str]) -> str:
    text = json.dumps(obj, indent=2, sort_keys=False)
    if path:
        with open(path, "w", encoding="utf-8") as fh:
            fh.write(text + os.linesep)
    return text
