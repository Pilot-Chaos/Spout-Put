"""The arithmetic that turns two sides' decoded samples into a latency.

**This is the file that gets the test.**  Two things in it are dangerous enough
that the probe's own selftest was written to catch one of them:

* **The sign of the offset.**  ``offset`` is ``partner_clock - host_clock``.  A
  partner's reading is brought onto the host's clock by **subtracting** it, so a
  picture published by the partner and seen on the host is
  ``delta_host + offset``.  Getting it wrong reports a figure out by twice the
  offset -- 200 ms against a true 10 ms with a clock 100 ms fast, which reads as a
  plausible latency.  ``clock.py``'s docstring and ``modes.run_mode_c`` both record
  the same trap.
* **The offset's mid-run drift.**  A session pairs, measures the offset, then
  captures.  If the offset were measured at the start and applied at the end, the
  drift would land straight in the figure, so the exchange is run again
  immediately before the run and again immediately after it, and the figure is
  reported against the interval between the two measurements, with the offset's own
  movement across them as the drift.

**What is deliberately NOT computed here.**  ``Sample.gap_frames`` (the probe's
routing-delay cross-check) is ``drop_count(counter_recv, counter_ref)`` -- the
difference between two publishers' 16-bit counters.  On one machine both halves are
the same publisher, so that difference is a real delay in published frames and
agrees with ``delta`` within a millisecond.  Across two machines the two counters
are independent and started at unrelated instants, so the difference is **noise**.
It is not computed, and a later maintainer must not switch it back on.  The sound
replacement is per-side, on one machine's own two counters: how far each
publisher's counter advanced over the accepted samples, and the difference.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional, Sequence, Tuple

import bootstrap  # noqa: F401

from latency_probe import protocol

from session import SideSamples

# The reference half is the local Spout source, which the probe documents as
# "0-1 frames old" and never separated from the rest. At 240 fps that is 4.2 ms,
# and it is inside every figure this tool prints. It is stated, not subtracted:
# there is no measurement that could separate it.
REFERENCE_HOLD_MS = 1000.0 / 240.0

DIRECTION_PARTNER_TO_HOST = "partner -> host (what the host is looking at)"
DIRECTION_HOST_TO_PARTNER = "host -> partner (what the partner is looking at)"


class RemoteError(RuntimeError):
    """The arithmetic was asked for a figure it cannot honestly produce."""


def percentile(values: Sequence[float], q: float) -> float:
    """Same rule as the probe's ``clock.percentile``; no mean is ever taken."""
    import numpy as np

    if len(values) == 0:
        raise RemoteError("no samples")
    return float(np.percentile(np.asarray(values, dtype=np.float64), q))


# --- the offset, as this file sees it ---------------------------------------

@dataclass
class OffsetView:
    """One measured offset, with the error bar that dominates the figure.

    Built from ``clock.OffsetResult`` by :meth:`from_offset_result` and stored as
    plain numbers so the arithmetic below has no dependency on the probe's classes
    and can be tested on synthetic values.
    """

    offset_ms: float
    method: str
    uncertainty_ms: float
    rtt_ms: float = 0.0
    jitter_ms: float = 0.0
    spread_ms: float = 0.0
    n: int = 0
    relay: bool = False
    at_utc_ms: int = 0

    @property
    def measured(self) -> bool:
        """Whether an offset was actually computed.  A zero offset is not enough."""
        return self.n > 0

    @classmethod
    def from_offset_result(cls, result, at_utc_ms: int = 0) -> "OffsetView":
        # require_measured is the probe's own refusal: the answering side of the
        # handshake holds a zero offset and no samples, and turning that into a
        # latency would print an uncorrected figure that looks plausible.
        result.require_measured()
        return cls(
            offset_ms=float(result.offset_s) * 1000.0,
            method=str(result.method),
            uncertainty_ms=float(result.uncertainty_s) * 1000.0,
            rtt_ms=float(result.rtt_s) * 1000.0,
            jitter_ms=float(result.jitter_s) * 1000.0,
            spread_ms=float(result.offset_spread_s) * 1000.0,
            n=int(result.n),
            relay=bool(result.relay),
            at_utc_ms=int(at_utc_ms),
        )

    def apply(self, delta_ms: float, direction: str) -> float:
        """One direction's one-way figure from one side's ``delta``.

        ``delta_host = t_host_published - t_partner_published`` on the two clocks.
        To bring the PARTNER's reading onto the host's clock, subtract the offset
        (``offset`` is ``partner - host``): the partner's picture's age at the host
        is ``delta_host + offset``.  The host's picture's age at the partner is the
        same correction the other way, ``delta_partner - offset``.
        """
        if direction == DIRECTION_PARTNER_TO_HOST:
            return delta_ms + self.offset_ms
        if direction == DIRECTION_HOST_TO_PARTNER:
            return delta_ms - self.offset_ms
        raise RemoteError(f"unknown direction {direction!r}")

    def movement_ms(self, later: "OffsetView") -> float:
        """How far the offset moved between two measurements, in ms."""
        return later.offset_ms - self.offset_ms

    def row(self) -> str:
        return (
            f"offset {self.offset_ms:+.3f} ms via {self.method} "
            f"(rtt {self.rtt_ms:.3f} ms, jitter {self.jitter_ms:.3f} ms, "
            f"offset spread {self.spread_ms:.3f} ms, n={self.n}, "
            f"+-{self.uncertainty_ms:.3f} ms)"
        )

    def to_dict(self) -> Dict[str, object]:
        return {
            "offset_ms": round(self.offset_ms, 3),
            "method": self.method,
            "rtt_ms": round(self.rtt_ms, 3),
            "jitter_ms": round(self.jitter_ms, 3),
            "offset_spread_ms": round(self.spread_ms, 3),
            "n": self.n,
            "relay": self.relay,
            "uncertainty_ms": round(self.uncertainty_ms, 3),
            "measured_at_utc_ms": self.at_utc_ms,
            "chosen": "minimum-delay sample, not an average",
        }


# --- one direction ----------------------------------------------------------

@dataclass
class DirectionStats:
    name: str
    n: int = 0
    source_side: str = ""
    min_ms: Optional[float] = None
    p50_ms: Optional[float] = None
    p90_ms: Optional[float] = None
    max_ms: Optional[float] = None
    spread_within_run_ms: Optional[float] = None
    refuse_reason: str = ""

    @property
    def usable(self) -> bool:
        return not self.refuse_reason and self.n > 0

    def verdict(self, offset: OffsetView) -> str:
        if self.n == 0:
            return self.refuse_reason or "no samples: nothing to report"
        if self.refuse_reason:
            return self.refuse_reason
        return (
            f"usable: {self.p50_ms:.1f} ms p50, and the offset's +-{offset.uncertainty_ms:.1f} ms "
            "is less than half of it. Every figure carries the offset's uncertainty, the "
            f"reference source's hold time (up to {REFERENCE_HOLD_MS:.1f} ms at 240 fps) and "
            "the pattern's 1 ms UTC grid."
        )

    def to_dict(self) -> Dict[str, object]:
        return {
            "name": self.name,
            "n": self.n,
            "source_side": self.source_side,
            "min_ms": _r(self.min_ms), "p50_ms": _r(self.p50_ms),
            "p90_ms": _r(self.p90_ms), "max_ms": _r(self.max_ms),
            "spread_within_run_ms": _r(self.spread_within_run_ms),
            "usable": self.usable,
            "refuse_reason": self.refuse_reason,
            "note": "never a mean: p50/min/p90/max and the within-run spread only",
        }


def _r(value: Optional[float]) -> Optional[float]:
    return None if value is None else round(float(value), 3)


def refuse_when_offset_swamps(p50_ms: float, offset: OffsetView) -> str:
    """The design's one refusal rule, in one place.

    When the clocks could not be related more tightly than the quantity being
    measured, the figure is not a latency and must not be headlined as one.  The
    rule is the design's: refuse when ``uncertainty >= p50 / 2``.
    """
    if offset.uncertainty_ms >= abs(p50_ms) / 2.0:
        return (
            f"NOT USABLE AS A LATENCY. The clock offset is uncertain by "
            f"+-{offset.uncertainty_ms:.1f} ms and the figure is {p50_ms:.1f} ms. The two "
            "machines' clocks could not be related more tightly than the quantity being "
            "measured. Re-run with a direct offset handshake, or treat this as "
            "'tens of ms'."
        )
    if p50_ms < 0:
        # A negative one-way latency is not a latency.  The commonest cause is the
        # offset's sign, which is the mistake this file's module docstring is about:
        # getting it wrong moves the figure by twice the offset, and with a large
        # enough offset a true positive lands below zero.
        return (
            f"NOT USABLE AS A LATENCY. The figure is {p50_ms:.1f} ms, and a picture "
            "cannot arrive before it was published. This is what a reversed offset sign "
            "looks like (it moves the figure by twice the offset), or the offset is "
            "larger than the quantity being measured. Check the offset row above before "
            "reading anything into this run."
        )
    return ""


def direction_stats(name: str, deltas_ms: Sequence[float], offset: OffsetView,
                    source_side: str) -> DirectionStats:
    """One direction's statistics, with the refusal rule applied."""
    stats = DirectionStats(name=name, source_side=source_side)
    if not deltas_ms:
        stats.refuse_reason = (
            "no decoded samples on this side: nothing to report. The counts and the "
            "rejection reasons are in frame_accounting."
        )
        return stats
    values = [offset.apply(d, name) for d in deltas_ms]
    stats.n = len(values)
    stats.min_ms = min(values)
    stats.max_ms = max(values)
    stats.p50_ms = percentile(values, 50)
    stats.p90_ms = percentile(values, 90)
    stats.spread_within_run_ms = max(values) - min(values)
    stats.refuse_reason = refuse_when_offset_swamps(stats.p50_ms, offset)
    return stats


# --- frame accounting, per side and on one clock ----------------------------

def _counter_span(counters: List[int]) -> int:
    """Frames a 16-bit counter advanced, summed step by step.

    One modular difference between the ends loses a whole wrap, which is a silent
    zero for a long run (the probe's own review finding, kept).
    """
    if len(counters) < 2:
        return 0
    return sum(protocol.drop_count(a, b) for a, b in zip(counters, counters[1:]))


def side_accounting(side: SideSamples) -> Dict[str, object]:
    """What one side's own two counters say, entirely on that side's machine.

    The two counters of a single captured frame are that side's own publisher and
    the partner's; the *span* between consecutive accepted samples is therefore a
    difference between two publishers' counters.  It is reported, and it is
    **not** used as a drop count: the probe subtracts its two counters because on
    one machine they are the same publisher, and across two machines they are not.
    """
    own = [s.counter_own for s in side.samples]
    partner = [s.counter_partner for s in side.samples]
    own_span = _counter_span(own)
    partner_span = _counter_span(partner)
    return {
        "role": side.role,
        "samples": len(side.samples),
        "capture_seconds": round(side.capture_seconds, 3),
        "decode_seconds": round(side.decode_seconds, 3),
        "achieved_sample_rate_hz": _r(side.rate_hz()),
        "published_rate_hz": _r(side.published_rate_hz),
        "frames_read": side.frames_read,
        "frames_null": side.frames_null,
        "frames_decoded": side.frames_decoded,
        "frames_dropped_by_decoder": side.frames_dropped_by_decoder,
        "rejected": side.rejected,
        "reject_reasons": dict(sorted(side.reject_reasons.items())),
        "duplicate_captures": side.duplicate_captures,
        "counter_span_own": own_span,
        "counter_span_partner_as_seen_here": partner_span,
        "counter_span_difference": own_span - partner_span,
        "capture_window_start_utc_ms": side.capture_window_start_utc_ms,
        "capture_window_end_utc_ms": side.capture_window_end_utc_ms,
        "stop_reason": side.stop_reason or "the full duration ran",
        "capture_label": side.capture_label,
        "geometry": side.geometry,
        "frame_size": list(side.frame_size),
        "ref_xy": list(side.ref_xy),
        "recv_xy": list(side.recv_xy),
        "note": (
            "counter_span_difference is this side's own publisher advancing "
            "counter_span_own frames while the partner's counter advanced "
            "counter_span_partner_as_seen_here. It is NOT subtracted to produce a drop "
            "count and it is NOT cross-checked against the other side: the probe's "
            "routing-delay cross-check needs both counters from ONE publisher, and "
            "across two machines they are independent counters started at unrelated "
            "instants, so their difference is noise."
        ),
    }


def window_overlap(host: SideSamples, partner: Optional[SideSamples],
                   offset: OffsetView) -> Dict[str, object]:
    """Whether the two capture windows actually overlapped, and by how much.

    Both windows are wall-clock instants read by each machine's own ``time.time()``.
    Windows time sync is tens of milliseconds, and that error is far below the
    second-scale windows involved, so the overlap is meaningful to that resolution
    and is reported as a figure with that caveat rather than relied on.
    """
    h0, h1 = host.capture_window_start_utc_ms, host.capture_window_end_utc_ms
    if partner is None or not (h1 > h0):
        return {"checked": False,
                "reason": "the partner's samples did not arrive, so there is no second "
                          "window to overlap"}
    p0, p1 = partner.capture_window_start_utc_ms, partner.capture_window_end_utc_ms
    lo, hi = max(h0, p0), min(h1, p1)
    return {
        "checked": True,
        "host_window_utc_ms": [h0, h1],
        "partner_window_utc_ms": [p0, p1],
        "overlap_ms": max(0, hi - lo),
        "host_window_ms": h1 - h0,
        "partner_window_ms": p1 - p0,
        "overlapped": hi > lo,
        "note": ("each window is that machine's own wall clock at +-tens of ms from "
                 "Windows time sync; the overlap is reported at that resolution. Skew "
                 "does not bias delta -- both instants of a frame are decoded from that "
                 "frame -- it only shrinks the overlap."),
    }


# --- the report -------------------------------------------------------------

@dataclass
class RunReport:
    """Both directions, the offset, the accounting, and the refusals."""

    directions: Dict[str, DirectionStats] = field(default_factory=dict)
    offset: Optional[OffsetView] = None
    offset_after: Optional[OffsetView] = None
    accounting: Dict[str, object] = field(default_factory=dict)
    notes: List[str] = field(default_factory=list)
    partner_present: bool = False
    # Free text each person typed about where they are.  Not derived from anything:
    # no IP lookup, no timezone, no hostname.  It exists so a figure can be read as
    # "place to place" without any automatic location collection.
    host_location: str = ""
    partner_location: str = ""

    def route(self) -> str:
        """``A -> B`` for the two ends, or what is known of them."""
        host = self.host_location or "(location not given)"
        partner = self.partner_location or "(location not given)"
        return f"{partner}  ->  {host}" if self.partner_present else \
            f"(partner not present)  ->  {host}"

    def headline(self) -> str:
        """One line, and only if a figure is allowed to be headlined."""
        if not self.directions:
            return "no measurement"
        usable = [d for d in self.directions.values() if d.usable]
        refused = [d for d in self.directions.values() if not d.usable]
        if usable:
            return (self.route() + "  |  "
                    + " | ".join(f"{d.name}: {d.p50_ms:.1f} ms p50 (n={d.n})"
                                 for d in usable))
        if refused:
            return "no usable figure: " + refused[0].refuse_reason
        return "no measurement"

    def to_dict(self) -> Dict[str, object]:
        return {
            "tool": "latency-tool/1",
            "partner_present": self.partner_present,
            "locations": {
                "host": self.host_location,
                "partner": self.partner_location,
                "note": ("typed by each person in the tool's own text box. Not derived "
                         "from an IP address, a timezone, a hostname or anything else "
                         "the machine knows, and not looked up or resolved by this "
                         "tool. It is recorded so a figure can be read place to place."),
            },
            "offset": self.offset.to_dict() if self.offset else None,
            "offset_after": (self.offset_after.to_dict() if self.offset_after else None),
            "directions": {k: v.to_dict() for k, v in self.directions.items()},
            "frame_accounting": self.accounting,
            "headline": self.headline(),
            "notes": list(self.notes),
        }


def merge_report(host: SideSamples, partner: Optional[SideSamples],
                 offset: OffsetView,
                 offset_after: Optional[OffsetView] = None) -> RunReport:
    """The one function that turns samples into the reported figure.

    ``host`` and ``partner`` are each side's own decoded samples.  ``partner`` is
    None when the guest's samples never arrived: the host's own half of the
    measurement is intact in that case, and the report says which direction is
    missing instead of printing a figure for it.
    """
    if offset is None or not offset.measured:
        raise RemoteError(
            "refusing to report a one-way figure with no measured offset: the agreed "
            "start instant lives on the host's clock and is corrected by the offset, so "
            "without one the two capture windows cannot be made to overlap"
        )
    report = RunReport(offset=offset, offset_after=offset_after,
                       partner_present=partner is not None,
                       host_location=host.location,
                       partner_location=partner.location if partner else "")
    report.directions[DIRECTION_PARTNER_TO_HOST] = direction_stats(
        DIRECTION_PARTNER_TO_HOST, [s.delta_ms for s in host.samples], offset, "host")
    if partner is None:
        report.directions[DIRECTION_HOST_TO_PARTNER] = DirectionStats(
            name=DIRECTION_HOST_TO_PARTNER, source_side="partner",
            refuse_reason=(
                "the partner's samples never arrived, so this direction has no samples. "
                "The host's own capture is complete and the other direction stands on "
                "its own; paste the samples blob by hand to fill this in."
            ))
    else:
        report.directions[DIRECTION_HOST_TO_PARTNER] = direction_stats(
            DIRECTION_HOST_TO_PARTNER, [s.delta_ms for s in partner.samples], offset,
            "partner")
    report.accounting = {
        "host": side_accounting(host),
        "partner": side_accounting(partner) if partner else None,
        "window_overlap": window_overlap(host, partner, offset),
        "deliberately_not_computed": {
            "routing_delay_frames (gap_frames)": (
                "the difference between two publishers' 16-bit counters. On one machine "
                "both halves are the same publisher and that difference is the delay in "
                "published frames -- the probe's cross-check that agreed with delta within "
                "1 ms. Across two machines the counters are independent and started at "
                "unrelated instants, so the difference is noise. Use "
                "counter_span_own / counter_span_partner_as_seen_here instead, which stay "
                "on one machine's own two counters."
            ),
            "mean": "never reported, by the probe's own rule",
        },
    }
    report.notes = [
        "L(partner -> host) = delta_host + offset; L(host -> partner) = "
        "delta_partner - offset. offset is partner_clock - host_clock, so a partner "
        "reading is brought onto the host's clock by subtracting it.",
        f"every figure carries the offset's +-{offset.uncertainty_ms:.1f} ms, the "
        f"reference source's hold time (up to {REFERENCE_HOLD_MS:.1f} ms at 240 fps) and "
        "the pattern's 1 ms UTC grid, which is the resolution of delta.",
        "delta includes the browser source's own decode and internal buffering: it is "
        "what OBS's browser source is showing, not bare WebRTC receiver latency.",
        "a GUEST-side run publishes its own pattern and captures the host's; the host "
        "owns the offset, the guest sees no latency figure at all by design.",
    ]
    if offset.relay:
        report.notes.append(
            "the offset handshake ran over the coordination relay, so a third-party "
            "server is inside the measurement and the offset's error bar is the dominant "
            "term in every figure."
        )
    if offset_after is not None:
        drift = offset.movement_ms(offset_after)
        report.notes.append(
            f"the offset was measured again immediately after the run: {drift:+.3f} ms of "
            "movement across it. The figure is reported against the interval between the "
            "two measurements; a large movement means the two clocks were not steady for "
            "the duration of the run."
        )
    return report


def format_text(report: RunReport) -> str:
    """The copy-paste summary.  Plain ASCII, no terminal control characters."""
    lines: List[str] = []
    lines.append("latency-tool report")
    lines.append("=" * 60)
    lines.append("where: " + report.route())
    lines.append("  (typed by each person in the tool's text box. Not derived from an "
                 "IP address, a timezone or anything else the machine knows.)")
    lines.append(report.headline())
    lines.append("")
    if report.offset is not None:
        lines.append("clock offset")
        lines.append("  " + report.offset.row())
        if report.offset_after is not None:
            lines.append("  after the run: " + report.offset_after.row())
            lines.append(f"  drift across the run: "
                         f"{report.offset.movement_ms(report.offset_after):+.3f} ms")
        lines.append("")
    lines.append("directions")
    for name, d in report.directions.items():
        lines.append(f"  {name}")
        if d.n == 0:
            lines.append(f"    n=0  {d.refuse_reason}")
            continue
        lines.append(f"    n={d.n}  min {d.min_ms:.1f}  p50 {d.p50_ms:.1f}  "
                     f"p90 {d.p90_ms:.1f}  max {d.max_ms:.1f}  "
                     f"spread {d.spread_within_run_ms:.1f}  (ms)")
        lines.append(f"    {d.verdict(report.offset)}")
    lines.append("")
    lines.append("frame accounting")
    for key in ("host", "partner"):
        side = report.accounting.get(key)
        if not side:
            lines.append(f"  {key}: no samples")
            continue
        lines.append(f"  {key}: samples {side['samples']}  "
                     f"read {side['frames_read']}  null {side['frames_null']}  "
                     f"decoded {side['frames_decoded']}  "
                     f"dropped-by-decoder {side['frames_dropped_by_decoder']}  "
                     f"rejected {side['rejected']}  "
                     f"duplicates {side['duplicate_captures']}")
        lines.append(f"    sample rate {side['achieved_sample_rate_hz']} /s  "
                     f"published {side['published_rate_hz']} /s  "
                     f"geometry {side['geometry']} at {side['frame_size']}")
        if side["reject_reasons"]:
            lines.append(f"    rejected: {side['reject_reasons']}")
        if side.get("stop_reason") and side["stop_reason"] != "the full duration ran":
            lines.append(f"    stopped: {side['stop_reason']}")
        lines.append(f"    own counter advanced {side['counter_span_own']} frames, "
                     f"partner's (as seen here) {side['counter_span_partner_as_seen_here']}")
    overlap = report.accounting.get("window_overlap") or {}
    if overlap.get("checked"):
        lines.append(f"  capture windows overlapped by {overlap['overlap_ms']} ms "
                     f"(host {overlap['host_window_ms']} ms, partner "
                     f"{overlap['partner_window_ms']} ms)")
    else:
        lines.append(f"  capture windows: not checked ({overlap.get('reason')})")
    lines.append("")
    lines.append("notes")
    for note in report.notes:
        lines.append(f"  - {note}")
    return "\n".join(lines) + "\n"
