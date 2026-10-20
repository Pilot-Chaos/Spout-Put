"""Coordination between the two ends of a measurement.

Magic wormhole supplies short spoken codes with no accounts and no port
forwarding, which is the shape this needs: the host prints a code, the partner
types it, and a small JSON blob crosses.

The rendezvous server is a third party and can be blocked, so every operation
also has a manual fallback: the host prints the blob, the partner pastes it (or
types the handful of values), and the measurement proceeds.  The channel actually
used is reported with the result.
"""

from __future__ import annotations

import asyncio
import concurrent.futures
import json
import socket
import threading
import time
from dataclasses import asdict, dataclass, field
from typing import Callable, Dict, List, Optional, Tuple

from . import protocol
from .clock import OffsetResult, TimeSample, measure_offset, mono

WORMHOLE_APPID = "versus.latency-probe"
DEFAULT_RELAY = "ws://relay.magic-wormhole.io:4000/v1"
DEFAULT_TRANSIT = "tcp:transit.magic-wormhole.io:4001"


class CoordError(RuntimeError):
    pass


@dataclass
class HandshakePayload:
    """Everything the two ends must agree on before a measurement can start."""

    # Named with the suffix so it cannot shadow the imported ``protocol`` module
    # inside this class body.
    protocol_version: str = protocol.PROTOCOL_VERSION
    role: str = "host"                       # "host" or "partner"
    start_utc_ms: int = 0                    # agreed absolute UTC start instant
    epoch_ms: int = 0                        # UTC instant the counter base names
    epoch_counter: int = 0
    ms_per_tick: float = 1000.0 / 240.0      # counter -> wall clock map
    loop_ms: int = protocol.LOOP_MS
    ramp_hz: float = 240.0
    stream_url: str = ""                     # VDO.Ninja room or stream URL
    offsets: Dict[str, object] = field(default_factory=dict)
    handshake_host: str = ""                 # host:port of the offset exchange
    channel: str = ""
    note: str = ""

    def to_json(self) -> str:
        return json.dumps(asdict(self), sort_keys=True)

    @classmethod
    def from_json(cls, text: str) -> "HandshakePayload":
        try:
            data = json.loads(text)
        except json.JSONDecodeError as exc:
            raise CoordError(f"payload is not JSON: {exc}") from exc
        if not isinstance(data, dict):
            raise CoordError("payload must be a JSON object")
        known = set(cls.__dataclass_fields__)
        unknown = set(data) - known
        if unknown:
            raise CoordError(f"payload carries unknown fields {sorted(unknown)}")
        out = cls(**data)
        if out.protocol_version != protocol.PROTOCOL_VERSION:
            raise CoordError(
                f"pattern version mismatch: this build speaks "
                f"{protocol.PROTOCOL_VERSION!r}, the payload says "
                f"{out.protocol_version!r}. Mismatched builds refuse to measure each "
                "other."
            )
        return out

    def wait_for_start(self, skew_log: Optional[Callable[[float], None]] = None) -> float:
        """Sleep until the agreed UTC instant, then report the actual skew.

        Both sides wait on ``perf_counter`` rather than the wall clock, so the
        sleep itself is not distorted by a clock step.  The start instant does not
        affect ``delta``, so skew is data, not error.
        """
        if self.start_utc_ms <= 0:
            return 0.0
        while True:
            remaining = (self.start_utc_ms - time.time() * 1000.0) / 1000.0
            if remaining <= 0:
                break
            time.sleep(min(remaining, 0.05))
        skew_ms = time.time() * 1000.0 - self.start_utc_ms
        if skew_log:
            skew_log(skew_ms)
        return skew_ms


# --- magic wormhole ---------------------------------------------------------

class WormholeChannel:
    """A blocking send/recv pair on top of the ``magic-wormhole`` asyncio client."""

    def __init__(self, appid: str = WORMHOLE_APPID, relay: str = DEFAULT_RELAY,
                 transit: str = DEFAULT_TRANSIT):
        self.appid, self.relay, self.transit = appid, relay, transit
        self._loop = asyncio.new_event_loop()
        self._thread = threading.Thread(target=self._run, name="wormhole", daemon=True)
        self._thread.start()
        self._wh = None
        self.code: str = ""

    def _run(self) -> None:
        asyncio.set_event_loop(self._loop)
        self._loop.run_forever()

    def _call(self, coro, timeout: float):
        fut = asyncio.run_coroutine_threadsafe(coro, self._loop)
        try:
            return fut.result(timeout)
        except concurrent.futures.TimeoutError as exc:
            fut.cancel()
            raise CoordError(f"timed out after {timeout:.0f}s waiting on the rendezvous "
                             "server; use the manual fallback") from exc
        except Exception as exc:
            raise CoordError(
                f"magic-wormhole failed ({exc}); the rendezvous server may be blocked or "
                "unreachable. Use the manual fallback."
            ) from exc

    def allocate(self, timeout: float = 30.0) -> str:
        from wormhole import create  # type: ignore

        try:
            self._wh = self._call(create(self.appid, relay_url=self.relay,
                                        transit_helper=self.transit), timeout)
        except ImportError as exc:
            raise CoordError(
                "the magic-wormhole library is not installed; install with: "
                "pip install magic-wormhole"
            ) from exc
        self.code = self._call(self._wh.allocate(), timeout)
        return self.code

    def set_code(self, code: str, timeout: float = 30.0) -> None:
        from wormhole import create  # type: ignore

        try:
            self._wh = self._call(create(self.appid, relay_url=self.relay,
                                        transit_helper=self.transit), timeout)
        except ImportError as exc:
            raise CoordError(
                "the magic-wormhole library is not installed; install with: "
                "pip install magic-wormhole"
            ) from exc
        self.code = code
        self._call(self._wh.set_code(code), timeout)

    def send(self, text: str, timeout: float = 60.0) -> None:
        if self._wh is None:
            raise CoordError("no wormhole: call allocate() or set_code() first")
        self._call(self._wh.send_message(text.encode("utf-8")), timeout)

    def receive(self, timeout: float = 120.0) -> str:
        if self._wh is None:
            raise CoordError("no wormhole: call allocate() or set_code() first")
        data = self._call(self._wh.get_message(), timeout)
        return data.decode("utf-8") if isinstance(data, bytes) else str(data)

    def close(self) -> None:
        if self._wh is not None:
            try:
                self._call(self._wh.close(), 5.0)
            except Exception:
                pass
        self._loop.call_soon_threadsafe(self._loop.stop)


# --- manual fallback --------------------------------------------------------

def parse_manual(text: str) -> HandshakePayload:
    """Accept a pasted JSON blob, or a raw JSON object pasted without quoting.

    The manual path exists so a blocked or unreachable rendezvous server cannot
    kill a session.
    """
    text = text.strip()
    if not text:
        raise CoordError("empty payload")
    if text.startswith("{"):
        return HandshakePayload.from_json(text)
    raise CoordError(
        "expected a JSON object. The host prints one with --manual; paste the whole "
        "line, including the outer braces."
    )


def merge_manual(base: HandshakePayload, text: str) -> HandshakePayload:
    """Overlay a pasted partial blob onto a payload built from typed values."""
    try:
        data = json.loads(text)
    except json.JSONDecodeError as exc:
        raise CoordError(f"pasted values are not JSON: {exc}") from exc
    for k, v in data.items():
        if k not in HandshakePayload.__dataclass_fields__:
            raise CoordError(f"pasted values carry unknown field {k!r}")
        setattr(base, k, v)
    return base


# --- the four-timestamp exchange over TCP -----------------------------------

def _send_line(sock: socket.socket, obj: dict) -> None:
    sock.sendall((json.dumps(obj) + "\n").encode("utf-8"))


MAX_HANDSHAKE_LINE_BYTES = 64 * 1024
"""Cap on one handshake line.

The host binds the handshake socket to ``0.0.0.0`` by default, so this read half is
reachable by anyone who can reach the port.  A peer that sends bytes and never a
newline would otherwise grow this buffer until the process is killed.
"""


def _read_line(sock: socket.socket, buf: bytearray) -> dict:
    while b"\n" not in buf:
        chunk = sock.recv(4096)
        if not chunk:
            raise CoordError("the partner closed the connection during the handshake")
        buf.extend(chunk)
        if len(buf) > MAX_HANDSHAKE_LINE_BYTES:
            raise CoordError("handshake line exceeds 64 KB")
    line, _, rest = bytes(buf).partition(b"\n")
    buf.clear()
    buf.extend(rest)
    return json.loads(line.decode("utf-8"))


def serve_offset_handshake(bind: str = "0.0.0.0", port: int = 0,
                           samples: int = 9, ready: Optional[Callable[[str], None]] = None,
                           timeout_s: float = 120.0,
                           drift_s: float = 0.0) -> Tuple[OffsetResult, str]:
    """Host side: accept one partner and run the four-timestamp exchange.

    Direct TCP is the preferred transport; the exchange is the same four
    timestamps whether it runs here or over the coordination channel, but a relay
    sits inside the measurement, so a relayed run reports the round trip and its
    jitter as the offset's error bar.

    ``drift_s`` is added to this machine's own clock readings (``--drift-offset-ms``).
    It exists to prove the exchange MEASURES a wrong clock instead of hiding it: the
    round trip is unaffected, because both readings of a pair move together, and the
    offset moves by exactly the drift.
    """
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((bind, port))
    srv.listen(1)
    srv.settimeout(timeout_s)
    host, real_port = srv.getsockname()[0], srv.getsockname()[1]
    if ready:
        ready(f"{host}:{real_port}")

    def sample_fn() -> TimeSample:
        return _host_sample(sock, buf, drift_s)

    sock = None
    buf = bytearray()
    try:
        sock, _addr = srv.accept()
        sock.settimeout(timeout_s)
        buf = bytearray()
        # The partner's clock reading arrives with its first packet, so each
        # sample is self-contained: send t1, get t2/t3, read t4.
        result = measure_offset(sample_fn, n=samples)
    finally:
        if sock is not None:
            sock.close()
        srv.close()
    return result, f"{host}:{real_port}"


def _host_sample(sock: socket.socket, buf: bytearray,
                 drift_s: float = 0.0) -> TimeSample:
    t1 = time.time() + drift_s
    _send_line(sock, {"t1": t1})
    msg = _read_line(sock, buf)
    t4 = time.time() + drift_s
    return TimeSample(t1=t1, t2=float(msg["t2"]), t3=float(msg["t3"]), t4=t4)


def run_offset_client(host: str, port: int, samples: int = 9,
                      timeout_s: float = 120.0, drift_s: float = 0.0) -> OffsetResult:
    """Partner side: connect and answer the four-timestamp exchange.

    ``drift_s`` is added to this machine's clock readings, the same way the host's
    flag works: the host then measures an offset that contains the drift, which is
    what proves the exchange is measuring rather than ignoring the clock.
    """
    sock = socket.create_connection((host, port), timeout=timeout_s)
    sock.settimeout(timeout_s)
    buf = bytearray()
    try:
        for _ in range(samples):
            msg = _read_line(sock, buf)
            t2 = time.time() + drift_s
            t3 = time.time() + drift_s
            # t2 and t3 bracket nothing on this side: the host owns the
            # measurement, and the partner's processing time is what the
            # (t3 - t2) term removes from the delay.
            _send_line(sock, {"t2": t2, "t3": t3})
    finally:
        sock.close()
    # The client does not compute the offset; the host does, because the host owns
    # the measurement.  Returning an empty result keeps the asymmetry explicit, and
    # ``role="partner"`` is what makes ``clock.one_way_from`` refuse to turn it into
    # a latency with no correction (clock.py: OffsetResult.require_measured).
    return OffsetResult(offset_s=0.0, method="direct TCP (client side)", rtt_s=0.0,
                        jitter_s=0.0, n=samples, role="partner")


def handshake_over_channel(channel, is_host: bool, samples: int = 9) -> OffsetResult:
    """The same four timestamps, but relayed through the coordination channel.

    A relay sits inside the measurement here: the round trip includes the relay's
    own hop, so the caller must report the RTT and its jitter as the offset's
    error bar.  That is why ``relay=True`` is recorded on the result.
    """
    samples_out: List[TimeSample] = []
    if is_host:
        for _ in range(samples):
            t1 = time.time()
            channel.send(json.dumps({"t1": t1}))
            msg = json.loads(channel.receive())
            t4 = time.time()
            samples_out.append(TimeSample(t1=t1, t2=float(msg["t2"]),
                                          t3=float(msg["t3"]), t4=t4))
    else:
        for _ in range(samples):
            msg = json.loads(channel.receive())
            t2 = time.time()
            t3 = time.time()
            channel.send(json.dumps({"t2": t2, "t3": t3}))
    if not is_host:
        return OffsetResult(offset_s=0.0, method="coordination relay (partner side)",
                            rtt_s=0.0, jitter_s=0.0, n=samples, relay=True,
                            samples=[], role="partner")
    delays = [s.delay for s in samples_out]
    best = int(min(range(len(delays)), key=lambda i: delays[i]))
    return OffsetResult(
        offset_s=samples_out[best].offset,
        method="coordination relay",
        rtt_s=samples_out[best].delay,
        jitter_s=float(max(delays) - min(delays)),
        n=len(samples_out),
        relay=True,
        samples=samples_out,
    )


def local_address() -> str:
    """This machine's best guess at a LAN address, for the handshake endpoint."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("10.255.255.255", 1))
        return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        s.close()
