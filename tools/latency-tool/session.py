"""The pairing payload that travels beside the probe's own.

``latency_probe.coord.HandshakePayload`` rejects unknown fields, and this tool
needs fields the probe has no concept of (the partner's VDO.Ninja view URL, the
generated sender name, the tool version).  So the probe's payload is nested whole
inside this one, and the probe's own version check keeps working on the part that
matters to the measurement.

Nothing in ``tools/latency-probe`` changes for this: the nested payload is built
from ``HandshakePayload``'s public surface and parsed back through
``HandshakePayload.from_json``, so the version mismatch that must refuse a pairing
still refuses it.
"""

from __future__ import annotations

import gzip
import base64
import json
import time
import zlib
from dataclasses import asdict, dataclass, field
from typing import Callable, Dict, List, Optional

import bootstrap  # noqa: F401  (puts latency_probe on sys.path)

from latency_probe import protocol
from latency_probe.coord import CoordError, HandshakePayload

TOOL_VERSION = "latency-tool/1"
"""Bumped with the wire format; a mismatch between the two ends refuses pairing."""

CHUNK_BYTES = 48 * 1024
"""Wire chunk size: the sample blob is split, and the count is acknowledged."""

MAX_BLOB_BYTES = 32 * 1024 * 1024
"""Cap on a samples blob, on the wire and after inflation.

The blob arrives from the REMOTE partner, by channel or by paste, and gzip expands:
27 KB of compressed zeros is gigabytes.  So the size is capped while the bytes are
still compressed, and an inflation that would pass the cap is refused rather than
performed.  A real capture of a few hundred samples is well under a megabyte.
"""


class SessionError(RuntimeError):
    """The pairing payload or the sample transfer failed."""


# --- what the guest measured on its own machine ------------------------------

@dataclass
class RemoteSample:
    """One decoded pair of instants, as the side that captured it saw them.

    ``delta_ms`` is ``own - partner`` on that side's clock, exactly what
    ``modes.run_mode_a_decode`` produces from one captured frame.  ``counter_own``
    and ``counter_partner`` are kept because they are the only way to account for
    frames at all -- but see :mod:`latency_tool.remote`: the two counters belong to
    two independent publishers, so they are NOT subtracted across machines.
    """

    i: int
    counter_own: int
    counter_partner: int
    delta_ms: float
    utc_own_ms: int
    utc_partner_ms: int
    phase_own: int
    phase_partner: int
    captured_utc_ms: int

    def to_list(self) -> List[int]:
        return [self.i, self.counter_own, self.counter_partner, self.delta_ms,
                self.utc_own_ms, self.utc_partner_ms, self.phase_own,
                self.phase_partner, self.captured_utc_ms]

    @classmethod
    def from_list(cls, row: List[float]) -> "RemoteSample":
        return cls(
            i=int(row[0]), counter_own=int(row[1]), counter_partner=int(row[2]),
            delta_ms=float(row[3]), utc_own_ms=int(row[4]), utc_partner_ms=int(row[5]),
            phase_own=int(row[6]), phase_partner=int(row[7]), captured_utc_ms=int(row[8]),
        )


@dataclass
class SideSamples:
    """Everything one side learned from its own capture, decoded, no pixels."""

    role: str = "host"
    samples: List[RemoteSample] = field(default_factory=list)
    # A free-text location typed by the person, not derived from an IP address, a
    # timezone, a hostname or anything else the machine knows.  It travels in the
    # payload and in the samples only because the report should say which two places
    # a figure describes; nothing reads it, resolves it or validates it.
    location: str = ""
    capture_label: str = ""
    geometry: str = ""
    frame_size: List[int] = field(default_factory=list)
    ref_xy: List[int] = field(default_factory=list)
    recv_xy: List[int] = field(default_factory=list)
    ramp_hz: float = 240.0
    sender: str = "latency-tool"
    published_rate_hz: Optional[float] = None
    capture_seconds: float = 0.0
    decode_seconds: float = 0.0
    frames_read: int = 0
    frames_null: int = 0
    frames_dropped_by_decoder: int = 0
    frames_decoded: int = 0
    rejected: int = 0
    reject_reasons: Dict[str, int] = field(default_factory=dict)
    duplicate_captures: int = 0
    capture_window_start_utc_ms: int = 0
    capture_window_end_utc_ms: int = 0
    stop_reason: str = ""
    pattern_version: str = protocol.PROTOCOL_VERSION
    tool_version: str = TOOL_VERSION

    def rate_hz(self) -> Optional[float]:
        if self.capture_seconds <= 0:
            return None
        return len(self.samples) / self.capture_seconds

    def to_json(self) -> str:
        """Serialise with the samples as 9-element arrays, not as objects.

        ``asdict`` would recurse into :class:`RemoteSample` and emit one JSON object
        per sample -- roughly three times the bytes -- instead of the wire format the
        design specifies.  The arrays go on the wire; the objects stay in memory.
        """
        data = asdict(self)
        data["samples"] = [s.to_list() for s in self.samples]
        return json.dumps(data, sort_keys=True)

    @classmethod
    def from_json(cls, text: str) -> "SideSamples":
        try:
            data = json.loads(text)
        except json.JSONDecodeError as exc:
            raise SessionError(f"samples are not JSON: {exc}") from exc
        if not isinstance(data, dict):
            raise SessionError("samples must be a JSON object")
        known = set(cls.__dataclass_fields__)
        unknown = set(data) - known
        if unknown:
            raise SessionError(f"samples carry unknown fields {sorted(unknown)}")
        rows = data.get("samples") or []
        data["samples"] = [RemoteSample.from_list(r) for r in rows]
        out = cls(**data)
        if out.pattern_version != protocol.PROTOCOL_VERSION:
            raise SessionError(
                f"pattern version mismatch: this build speaks "
                f"{protocol.PROTOCOL_VERSION!r}, the samples say "
                f"{out.pattern_version!r}. The two ends measured different patterns and "
                "must not be merged."
            )
        if out.tool_version != TOOL_VERSION:
            raise SessionError(
                f"tool version mismatch: this build is {TOOL_VERSION!r}, the samples say "
                f"{out.tool_version!r}."
            )
        return out


def blob_encode(side: "SideSamples") -> str:
    """gzip + base64, so the manual paste path can carry the same object."""
    raw = side.to_json().encode("utf-8")
    return base64.b64encode(gzip.compress(raw, 9)).decode("ascii")


def _max_chunks() -> int:
    """The chunk cap for one transfer: the wire splits a blob at ``CHUNK_BYTES``."""
    return MAX_BLOB_BYTES // CHUNK_BYTES + 1


def blob_decode(text: str) -> "SideSamples":
    text = "".join(text.split())
    if not text:
        raise SessionError("empty samples blob")
    try:
        raw = base64.b64decode(text, validate=True)
    except Exception as exc:
        raise SessionError(
            f"samples blob is not gzip+base64 ({exc}). Paste the whole line, including "
            "the leading H4sI."
        ) from exc
    try:
        engine = zlib.decompressobj(wbits=16 + zlib.MAX_WBITS)
        inflated = engine.decompress(raw, MAX_BLOB_BYTES)
    except zlib.error as exc:
        raise SessionError(
            f"samples blob is not gzip+base64 ({exc}). Paste the whole line, including "
            "the leading H4sI."
        ) from exc
    if engine.unconsumed_tail:
        raise SessionError(
            f"samples blob inflates past {MAX_BLOB_BYTES} bytes: refusing to decompress "
            "it. A capture of a few hundred samples is far smaller than that, so this is "
            "not a real samples blob."
        )
    if not engine.eof:
        raise SessionError(
            "samples blob is not gzip+base64 (the compressed stream ended early). Paste "
            "the whole line, including the leading H4sI."
        )
    return SideSamples.from_json(inflated.decode("utf-8"))


# --- the transfer -----------------------------------------------------------

def send_samples(channel, side: "SideSamples") -> Dict[str, int]:
    """Chunked transfer with an acknowledged chunk count.

    ``WormholeChannel.send`` carries one message, so a blob larger than one message
    is split.  The count travels in the head and in the end marker, so a partial
    transfer is detected here rather than decoded into a short sample set.
    """
    payload = blob_encode(side)
    chunks = [payload[i:i + CHUNK_BYTES] for i in range(0, len(payload), CHUNK_BYTES)] or [""]
    channel.send(json.dumps({"type": "samples-head", "chunks": len(chunks),
                             "role": side.role, "bytes": len(payload)}))
    for n, chunk in enumerate(chunks):
        channel.send(json.dumps({"type": "samples-chunk", "n": n, "data": chunk}))
    channel.send(json.dumps({"type": "samples-end", "chunks": len(chunks)}))
    ack = json.loads(channel.receive())
    if ack.get("type") != "samples-ack" or int(ack.get("chunks", -1)) != len(chunks):
        raise SessionError(
            f"the host acknowledged {ack.get('chunks')!r} chunks but {len(chunks)} were "
            "sent: the transfer was partial and the samples must not be merged"
        )
    return {"chunks": len(chunks), "bytes": len(payload)}


def receive_samples(channel, timeout_hint: str = "") -> "SideSamples":
    """The host's half of :func:`send_samples`."""
    head = json.loads(channel.receive())
    if head.get("type") != "samples-head":
        raise SessionError(f"expected a samples head, got {head.get('type')!r}")
    want = int(head["chunks"])
    declared_bytes = int(head.get("bytes", -1))
    # The head is written by the REMOTE partner, so its own numbers are checked
    # before a single chunk is awaited: a declared count of a billion is a way to
    # make this side wait forever, and a declared size past the cap is a bomb.
    if want < 0 or want > _max_chunks():
        raise SessionError(
            f"the transfer announces {want} chunks, and {_max_chunks()} is the most "
            f"chunks a {MAX_BLOB_BYTES}-byte blob can occupy: refusing it before reading "
            "a single one"
        )
    if declared_bytes < 0 or declared_bytes > MAX_BLOB_BYTES:
        raise SessionError(
            f"the transfer announces {declared_bytes} bytes, over the {MAX_BLOB_BYTES} "
            "byte cap on a samples blob: refusing it"
        )
    parts: List[str] = []
    total = 0
    while True:
        msg = json.loads(channel.receive())
        kind = msg.get("type")
        if kind == "samples-chunk":
            if int(msg["n"]) != len(parts):
                raise SessionError(
                    f"chunk {msg['n']} arrived where chunk {len(parts)} was expected: the "
                    "transfer is out of order or incomplete"
                )
            data = str(msg["data"])
            # The declaration is not trusted: the running total is what is actually
            # held in memory, so it is capped too.
            total += len(data)
            if total > MAX_BLOB_BYTES:
                raise SessionError(
                    f"received more than {MAX_BLOB_BYTES} bytes of samples: refusing to "
                    "decode a blob past the cap, whatever the head announced"
                )
            parts.append(data)
            continue
        if kind == "samples-end":
            break
        raise SessionError(f"unexpected message {kind!r} during the sample transfer")
    if len(parts) != int(msg["chunks"]) or len(parts) != want:
        raise SessionError(
            f"received {len(parts)} chunks, the head announced {want} and the end marker "
            f"{msg['chunks']}: refusing to decode a partial transfer"
        )
    channel.send(json.dumps({"type": "samples-ack", "chunks": len(parts)}))
    return blob_decode("".join(parts))


# --- the nested pairing payload ---------------------------------------------

def build_probe_payload(role: str, stream_url: str, start_utc_ms: int = 0,
                        ramp_hz: float = 240.0, offsets: Optional[Dict[str, object]] = None,
                        channel: str = "", note: str = "") -> HandshakePayload:
    if role not in ("host", "partner"):
        raise SessionError(f"role must be 'host' or 'partner', not {role!r}")
    return HandshakePayload(
        protocol_version=protocol.PROTOCOL_VERSION,
        role=role,
        start_utc_ms=int(start_utc_ms),
        epoch_ms=0,
        epoch_counter=0,
        ms_per_tick=1000.0 / ramp_hz,
        loop_ms=protocol.LOOP_MS,
        ramp_hz=float(ramp_hz),
        stream_url=stream_url,
        offsets=dict(offsets or {}),
        handshake_host="",
        channel=channel,
        note=note,
    )


def start_target_s(start_utc_ms: int, offset_s: float = 0.0) -> float:
    """The instant this side must wait for, on this side's clock.

    The whole guest-side correction is this one addition, so it is its own function: a
    test can check it exactly instead of timing a sleep.  ``offset`` is ``partner -
    host``, so a guest whose clock reads ahead reaches the agreed instant later on its
    own clock, and both machines then capture over the same wall-clock window.
    """
    return (int(start_utc_ms) / 1000.0) + float(offset_s)


def wait_for_start(start_utc_ms: int, offset_s: float = 0.0,
                   skew_log: Optional[Callable[[float], None]] = None) -> float:
    """Wait for the agreed instant, corrected onto this side's clock.

    ``HandshakePayload.wait_for_start`` sleeps against the LOCAL clock, which is
    right on the host, which owns the instant.  The guest's clock differs by the
    offset, so the guest waits for ``start + offset`` in its own clock and the two
    capture windows really do overlap (see :func:`start_target_s`).

    Returns the skew in milliseconds, measured on this side's own clock.  The skew
    does not bias ``delta`` -- both instants of a frame are decoded from that frame
    -- it only shrinks the overlap, so it is data for the figure and an error only
    for the frame accounting.
    """
    if start_utc_ms <= 0:
        return 0.0
    target_s = start_target_s(start_utc_ms, offset_s)
    while True:
        remaining = target_s - time.time()
        if remaining <= 0:
            break
        time.sleep(min(remaining, 0.05))
    skew_ms = (time.time() - target_s) * 1000.0
    if skew_log:
        skew_log(skew_ms)
    return skew_ms


def next_start_utc_ms(seconds_from_now: float = 10.0) -> int:
    """The agreed instant: the host's clock, a fixed interval ahead."""
    return int(time.time() * 1000) + int(seconds_from_now * 1000)


@dataclass
class SessionPayload:
    """This tool's payload: its own fields, with the probe's nested inside.

    ``session["location"]`` is the free text the person typed about where they are.
    It is not derived from anything: no IP lookup, no timezone, no hostname.  It is
    carried so the report can name the two places a figure describes, and nothing in
    this tool reads it for any other purpose.
    """

    tool: str = TOOL_VERSION
    session: Dict[str, object] = field(default_factory=dict)
    probe: Dict[str, object] = field(default_factory=dict)

    def to_json(self) -> str:
        return json.dumps(asdict(self), sort_keys=True)

    @classmethod
    def from_json(cls, text: str) -> "SessionPayload":
        try:
            data = json.loads(text)
        except json.JSONDecodeError as exc:
            raise SessionError(f"payload is not JSON: {exc}") from exc
        if not isinstance(data, dict):
            raise SessionError("payload must be a JSON object")
        unknown = set(data) - {"tool", "session", "probe"}
        if unknown:
            raise SessionError(f"payload carries unknown fields {sorted(unknown)}")
        tool = str(data.get("tool", ""))
        if tool != TOOL_VERSION:
            raise SessionError(
                f"tool version mismatch: this build is {TOOL_VERSION!r}, the payload says "
                f"{tool!r}. A stale build on one side would speak a different wire format."
            )
        session = data.get("session") or {}
        probe = data.get("probe") or {}
        if not isinstance(session, dict) or not isinstance(probe, dict):
            raise SessionError("payload 'session' and 'probe' must both be JSON objects")
        for key in ("own_view_url", "room", "stream", "sender", "canvas", "ramp_hz"):
            if key not in session:
                raise SessionError(f"payload is missing session.{key}")
        # The probe's own from_json is what enforces its version check on the
        # measurement-relevant half. It is called for its side effect: a mismatch
        # raises here, at pairing, instead of after a run.
        HandshakePayload.from_json(json.dumps(probe, sort_keys=True))
        return cls(tool=tool, session=session, probe=probe)

    @property
    def role(self) -> str:
        return str(self.probe.get("role", ""))

    def probe_payload(self) -> HandshakePayload:
        return HandshakePayload.from_json(json.dumps(self.probe, sort_keys=True))

    def wait_for_start(self, offset_s: float = 0.0,
                       skew_log: Optional[Callable[[float], None]] = None) -> float:
        """Wait for this payload's agreed instant.  Thin wrapper over the free function."""
        return wait_for_start(int(self.probe.get("start_utc_ms", 0)), offset_s, skew_log)


def parse_manual_session(text: str) -> SessionPayload:
    text = text.strip()
    if not text:
        raise SessionError("nothing pasted")
    if not text.startswith("{"):
        raise SessionError(
            "expected the invite as a JSON object. The host's 'Copy invite text' button "
            "puts one on the clipboard; paste the whole line, including the outer braces."
        )
    return SessionPayload.from_json(text)


def parse_manual_samples(text: str) -> SideSamples:
    return blob_decode(text)


__all__ = [
    "TOOL_VERSION", "CHUNK_BYTES", "SessionError", "RemoteSample", "SideSamples",
    "SessionPayload", "blob_encode", "blob_decode", "send_samples", "receive_samples",
    "build_probe_payload", "parse_manual_session", "parse_manual_samples", "CoordError",
]
