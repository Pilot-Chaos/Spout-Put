"""Statistics and the clock-offset handshake.

Two rules from the brief are enforced here rather than left to the caller:

* a one-way figure is never produced without its offset, its method and its
  uncertainty;
* an offset is taken from the MINIMUM-delay sample, not an average -- the
  minimum is the sample least contaminated by queueing.
"""

from __future__ import annotations

import time
from dataclasses import dataclass, field

import numpy as np


def percentile(values, q: float) -> float:
    if len(values) == 0:
        raise ValueError("no samples")
    return float(np.percentile(np.asarray(values, dtype=np.float64), q))


def spread_ms(values_ms: list[float]) -> float:
    """Peak-to-peak spread, the figure the brief asks for across repeat runs."""
    if not values_ms:
        raise ValueError("no samples")
    return float(max(values_ms) - min(values_ms))


def raw_clock() -> float:
    """UTC wall clock in seconds.  For remote work only; local work uses counters."""
    return time.time()


def mono() -> float:
    """Monotonic seconds.  Scheduling and duration never use the wall clock."""
    return time.perf_counter()


# --- four-timestamp exchange ------------------------------------------------

@dataclass
class TimeSample:
    t1: float
    t2: float
    t3: float
    t4: float

    @property
    def offset(self) -> float:
        """partner_clock - host_clock, in seconds."""
        return ((self.t2 - self.t1) + (self.t3 - self.t4)) / 2.0

    @property
    def delay(self) -> float:
        """Round-trip network delay with the partner's processing removed."""
        return (self.t4 - self.t1) - (self.t3 - self.t2)

    @property
    def skew(self) -> float:
        """Asymmetry of the path: (t2-t1) - (t4-t3).  The delay's error bar."""
        return (self.t2 - self.t1) - (self.t4 - self.t3)


class OffsetError(RuntimeError):
    """The offset handshake produced no offset on this side.

    Raised rather than returning a number: a one-way figure computed from an
    offset that was never measured here has no correction at all and still reads
    as a plausible latency.
    """


@dataclass
class OffsetResult:
    offset_s: float          # partner_clock - host_clock
    method: str
    rtt_s: float             # round trip of the chosen (minimum-delay) sample
    jitter_s: float          # spread of delay across the samples taken
    n: int
    relay: bool = False
    samples: list[TimeSample] = field(default_factory=list)
    role: str = "host"       # "host" computed this offset; "partner" only answered

    @property
    def measured(self) -> bool:
        """Whether this side actually computed an offset.

        ``run_offset_client`` and the relay's partner branch are the answering
        side: the host owns the measurement, so they return no samples at all.
        Such a result is not a measurement with a zero offset, it is no
        measurement, and the two must not be interchangeable.
        """
        return self.role != "partner" and bool(self.samples)

    def require_measured(self) -> None:
        """Refuse a figure that would carry no correction."""
        if not self.measured:
            raise OffsetError(
                f"refusing to produce a one-way figure: this OffsetResult is not a "
                f"measurement taken on this side (role={self.role!r}, "
                f"{len(self.samples)} samples, offset {self.offset_s * 1000:+.3f} ms). "
                "The host owns the offset handshake; a partner that only answered it "
                "would report a latency with zero correction."
            )

    @property
    def uncertainty_s(self) -> float:
        """Worst-case one-way error, dominated by path asymmetry.

        The four-timestamp offset estimate is exact only when the two legs take
        the same time.  When they do not, the error in the offset equals half the
        asymmetry -- and the offset error appears directly in the one-way figure.
        So the uncertainty is half the round trip (which bounds the asymmetry
        whenever the path is not literally infinite in one direction), and the
        spread of the per-sample offset estimates is reported beside it as direct
        evidence of how asymmetric the path actually was.
        """
        return max(self.offset_spread_s, self.relay_uncertainty_s)

    @property
    def relay_uncertainty_s(self) -> float:
        """Half the round trip: the bound when the two legs are unknown."""
        return max(self.jitter_s, self.rtt_s) / 2.0

    @property
    def offset_spread_s(self) -> float:
        """Half the range of the per-sample offset estimates.

        With a symmetric path every sample estimates the same offset and this is
        zero.  A large value is the asymmetry showing through, and it is the
        number to distrust the one-way figure by.
        """
        if len(self.samples) < 2:
            return 0.0
        offsets = [s.offset for s in self.samples]
        return (max(offsets) - min(offsets)) / 2.0

    def one_way_from(self, t_host_send: float, t_partner_recv: float) -> tuple[float, str]:
        """One-way latency, with the offset applied and the uncertainty attached.

        ``offset_s`` is ``partner - host``, so correcting a PARTNER reading into
        the host's clock means subtracting it.  Adding it instead puts the figure
        out by twice the offset -- and with a deliberate 100 ms offset that is a
        200 ms error, which is the kind of mistake that looks like a plausible
        latency.

        Returns ``(seconds, label)``.  The label is what a caller must print next
        to the number; producing the number without it is the failure mode this
        guards against.

        Raises :class:`OffsetError` when there is no offset to apply: a result
        with no samples, or one produced by the answering side of the handshake,
        is not a measurement with a zero offset.
        """
        self.require_measured()
        corrected = (t_partner_recv - self.offset_s) - t_host_send
        label = (
            f"offset {self.offset_s * 1000:+.3f} ms via {self.method} "
            f"(rtt {self.rtt_s * 1000:.3f} ms, jitter {self.jitter_s * 1000:.3f} ms, "
            f"offset spread {self.offset_spread_s * 1000:.3f} ms, n={self.n}, "
            f"+-{self.uncertainty_s * 1000:.3f} ms; the offset is exact only if the "
            "two legs took the same time"
            ")"
        )
        return corrected, label


def measure_offset(sample_fn, n: int = 9, relay: bool = False,
                   min_gap_s: float = 0.002) -> OffsetResult:
    """Take ``n`` four-timestamp samples and return the minimum-delay one.

    ``sample_fn()`` must perform the whole exchange and return a
    :class:`TimeSample`; it owns the transport, so this works identically over a
    direct TCP connection, a socket pair and the coordination channel.
    """
    samples: list[TimeSample] = []
    for _ in range(max(1, n)):
        samples.append(sample_fn())
        if min_gap_s:
            time.sleep(min_gap_s)
    delays = [s.delay for s in samples]
    best = int(np.argmin(delays))
    return OffsetResult(
        offset_s=samples[best].offset,
        method=("coordination relay" if relay else "direct TCP"),
        rtt_s=samples[best].delay,
        jitter_s=float(max(delays) - min(delays)),
        n=len(samples),
        relay=relay,
        samples=samples,
    )
