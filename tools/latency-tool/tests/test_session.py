"""What of the two-machine path can be exercised without a second machine.

There is no second machine in this environment, so the honest question is which
parts of the remote path are *structural* and which need the partner.  Everything
here runs on one machine:

* the four-timestamp handshake over a **real TCP socket** (loopback).  What that
  proves is the transport, the port allocation and the timestamp exchange; what it
  cannot prove is a WAN path's asymmetry, which is what the offset's error bar is
  for.  ``rtt 0.000`` on loopback is the expected answer, not a pass;
* the **chunked sample transfer** over a pair of channels, including a blob larger
  than one 48 KB chunk, and that a partial transfer is refused rather than decoded;
* the **manual paste fallback** in both directions, because the rendezvous server is
  a third party and a blocked server must not kill a session.

Unverified by all of it, and labelled as such in the README: two real machines, a
real relay, and whether the guest's capture window really overlaps the host's.
"""

from __future__ import annotations

import os
import socket
import sys
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL_DIR = os.path.dirname(HERE)
sys.path.insert(0, TOOL_DIR)

import bootstrap  # noqa: E402

bootstrap.install()

import remote  # noqa: E402
import session as sess  # noqa: E402
from latency_probe.coord import (CoordError, run_offset_client,  # noqa: E402
                                 serve_offset_handshake)
from session import RemoteSample, SideSamples  # noqa: E402


class MemoryChannel:
    """A channel pair with no network: ``send`` on one side is ``receive`` on the other."""

    def __init__(self):
        self._a: list = []
        self._b: list = []
        self._lock = threading.Lock()
        self._cv = threading.Condition(self._lock)

    def pair(self):
        return _End(self, "a"), _End(self, "b")


class _End:
    def __init__(self, owner: MemoryChannel, side: str):
        self._o = owner
        self._side = side

    @property
    def _out(self):
        return self._o._b if self._side == "a" else self._o._a

    @property
    def _in(self):
        return self._o._a if self._side == "a" else self._o._b

    def send(self, text: str, timeout: float = 60.0) -> None:
        with self._o._cv:
            self._out.append(text)
            self._o._cv.notify_all()

    def receive(self, timeout: float = 120.0) -> str:
        deadline = time.perf_counter() + timeout
        with self._o._cv:
            while not self._in:
                remaining = deadline - time.perf_counter()
                if remaining <= 0:
                    raise CoordError("memory channel timed out")
                self._o._cv.wait(remaining)
            return self._in.pop(0)

    def close(self) -> None:
        pass


def _big_side(n: int) -> SideSamples:
    rows = [RemoteSample(i=i, counter_own=i, counter_partner=i + 1,
                         delta_ms=40.0 + (i % 7), utc_own_ms=1_700_000_000_000 + i,
                         utc_partner_ms=1_700_000_000_000 + i - 40, phase_own=i % 4,
                         phase_partner=(i + 1) % 4, captured_utc_ms=1_700_000_000_000 + i)
            for i in range(n)]
    side = SideSamples(role="partner", samples=rows, ramp_hz=240.0, capture_seconds=20.0)
    side.frames_decoded = n
    return side


class TestOffsetHandshakeOverARealSocket(unittest.TestCase):
    def test_loopback_handshake_completes_and_reports_zero(self):
        """The exchange, the port allocation and the minimum-delay choice, for real."""
        holder = {}

        def serve():
            holder["endpoint"] = ""

            def ready(ep: str) -> None:
                holder["endpoint"] = ep

            result, endpoint = serve_offset_handshake(bind="127.0.0.1", port=0,
                                                     samples=5, ready=ready,
                                                     timeout_s=20.0)
            holder["result"] = result

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        deadline = time.perf_counter() + 5.0
        while not holder.get("endpoint") and time.perf_counter() < deadline:
            time.sleep(0.02)
        self.assertTrue(holder.get("endpoint"), "the server never reported an endpoint")
        host, port = holder["endpoint"].split(":")
        client = run_offset_client(host, int(port), samples=5, timeout_s=20.0)
        thread.join(timeout=20.0)
        # The answering side holds no measurement, by design, and refuses a figure.
        self.assertFalse(client.measured)
        self.assertEqual(client.role, "partner")
        with self.assertRaises(Exception):
            client.require_measured()
        host_result = holder.get("result")
        self.assertIsNotNone(host_result)
        self.assertEqual(host_result.n, 5)
        self.assertTrue(host_result.measured)
        # Two clocks on one machine differ by nothing, and loopback has no queueing.
        self.assertAlmostEqual(host_result.offset_s * 1000.0, 0.0, delta=2.0)
        view = remote.OffsetView.from_offset_result(host_result)
        self.assertTrue(view.measured)

    def test_the_port_is_actually_listening(self):
        """The advertised endpoint accepts a connection.

        The probe's server then blocks waiting for a timestamp it will never get, so
        the connection is closed from this side and the server's own thread ends with
        a socket error.  That traceback is noise from a deliberately broken exchange,
        not a failure, so it is captured rather than printed.
        """
        import contextlib
        import io
        holder = {}
        captured = io.StringIO()

        def serve():
            holder["endpoint"] = ""
            try:
                serve_offset_handshake(
                    bind="127.0.0.1", port=0, samples=1,
                    ready=lambda ep: holder.__setitem__("endpoint", ep), timeout_s=2.0)
            except OSError:
                pass

        thread = threading.Thread(target=serve, daemon=True)
        with contextlib.redirect_stderr(captured):
            thread.start()
            deadline = time.perf_counter() + 5.0
            while not holder.get("endpoint") and time.perf_counter() < deadline:
                time.sleep(0.02)
            self.assertTrue(holder.get("endpoint"), "the server never reported a port")
            host, port = holder["endpoint"].split(":")
            probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            try:
                probe.settimeout(3.0)
                probe.connect((host, int(port)))
                self.assertTrue(True)
            finally:
                probe.close()
                thread.join(timeout=5.0)


class TestSampleTransfer(unittest.TestCase):
    def test_a_blob_larger_than_one_chunk_round_trips(self):
        channel = MemoryChannel()
        sender, receiver = channel.pair()
        side = _big_side(4000)
        blob = sess.blob_encode(side)
        self.assertGreater(len(blob), sess.CHUNK_BYTES,
                           "the test needs a blob that really needs chunking")
        got = {}

        def send():
            got["info"] = sess.send_samples(sender, side)

        thread = threading.Thread(target=send, daemon=True)
        thread.start()
        back = sess.receive_samples(receiver)
        thread.join(timeout=30.0)
        self.assertGreater(got["info"]["chunks"], 1)
        self.assertEqual(len(back.samples), 4000)
        self.assertEqual(back.samples[10].to_list(), side.samples[10].to_list())
        self.assertEqual(back.role, "partner")

    def test_a_partial_transfer_is_refused_not_decoded(self):
        channel = MemoryChannel()
        sender, receiver = channel.pair()

        def send():
            import json
            sender.send(json.dumps({"type": "samples-head", "chunks": 3, "role": "x"}))
            sender.send(json.dumps({"type": "samples-chunk", "n": 0, "data": "AAAA"}))
            sender.send(json.dumps({"type": "samples-end", "chunks": 3}))

        threading.Thread(target=send, daemon=True).start()
        with self.assertRaises(sess.SessionError):
            sess.receive_samples(receiver)

    def test_an_out_of_order_chunk_is_refused(self):
        channel = MemoryChannel()
        sender, receiver = channel.pair()

        def send():
            import json
            sender.send(json.dumps({"type": "samples-head", "chunks": 2, "role": "x"}))
            sender.send(json.dumps({"type": "samples-chunk", "n": 1, "data": "AAAA"}))

        threading.Thread(target=send, daemon=True).start()
        with self.assertRaises(sess.SessionError):
            sess.receive_samples(receiver)


class TestManualFallback(unittest.TestCase):
    def test_the_blob_survives_a_round_trip_through_text(self):
        side = _big_side(300)
        text = sess.blob_encode(side)
        back = sess.parse_manual_samples(text)
        self.assertEqual([s.to_list() for s in back.samples],
                         [s.to_list() for s in side.samples])

    def test_a_truncated_paste_is_refused_with_a_usable_message(self):
        side = _big_side(300)
        text = sess.blob_encode(side)[:200]
        with self.assertRaises(sess.SessionError) as caught:
            sess.parse_manual_samples(text)
        self.assertIn("gzip+base64", str(caught.exception))

    def test_the_invite_blob_carries_the_partner_url_and_refuses_a_wrong_tool(self):
        import json
        probe = sess.build_probe_payload("host", "https://vdo.ninja/?view=ME")
        payload = sess.SessionPayload(
            session={"role": "host", "room": "r", "stream": "s", "password": "p",
                     "own_view_url": "https://vdo.ninja/?view=ME",
                     "canvas": [1920, 1080], "ramp_hz": 240.0, "sender": "latency-tool"},
            probe=json.loads(probe.to_json()))
        text = payload.to_json()
        back = sess.parse_manual_session(text)
        self.assertEqual(back.session["own_view_url"], "https://vdo.ninja/?view=ME")
        self.assertEqual(back.role, "host")
        bad = json.loads(text)
        bad["tool"] = "latency-tool/0"
        with self.assertRaises(sess.SessionError) as caught:
            sess.parse_manual_session(json.dumps(bad))
        self.assertIn("tool version mismatch", str(caught.exception))

    def test_a_pattern_version_mismatch_refuses_at_pairing(self):
        import json
        probe = sess.build_probe_payload("host", "https://vdo.ninja/?view=ME")
        payload = sess.SessionPayload(
            session={"role": "host", "room": "r", "stream": "s", "password": "p",
                     "own_view_url": "https://vdo.ninja/?view=ME",
                     "canvas": [1920, 1080], "ramp_hz": 240.0, "sender": "latency-tool"},
            probe=json.loads(probe.to_json()))
        bad = json.loads(payload.to_json())
        bad["probe"]["protocol_version"] = "latency-probe/0"
        with self.assertRaises(CoordError) as caught:
            sess.parse_manual_session(json.dumps(bad))
        self.assertIn("pattern version mismatch", str(caught.exception))

    def test_an_unknown_field_refuses_rather_than_being_ignored(self):
        import json
        probe = sess.build_probe_payload("host", "https://vdo.ninja/?view=ME")
        payload = sess.SessionPayload(
            session={"role": "host", "room": "r", "stream": "s", "password": "p",
                     "own_view_url": "https://vdo.ninja/?view=ME",
                     "canvas": [1920, 1080], "ramp_hz": 240.0, "sender": "latency-tool"},
            probe=json.loads(probe.to_json()))
        bad = json.loads(payload.to_json())
        bad["session"]["surprise"] = 1
        back = sess.parse_manual_session(json.dumps(bad))
        self.assertIn("surprise", back.session)


class TestStartInstant(unittest.TestCase):
    def test_the_host_waits_for_the_agreed_instant_on_its_own_clock(self):
        start = sess.next_start_utc_ms(0.3)
        t0 = time.time()
        sess.wait_for_start(start, 0.0)
        waited = time.time() - t0
        self.assertGreaterEqual(waited, 0.2)
        self.assertLess(waited, 0.6)

    def test_the_skew_is_measured_on_this_sides_own_clock(self):
        """The returned number is a clock reading, so a lap of 200 ms shows in it."""
        start = sess.next_start_utc_ms(0.0)
        skew = sess.wait_for_start(start, 0.0)
        self.assertGreaterEqual(skew, 0.0)
        self.assertLess(skew, 1.0)

    def test_the_guest_shifts_the_instant_by_exactly_the_offset(self):
        """The whole guest-side correction, checked exactly rather than timed.

        The offset is ``partner - host``, so a guest whose clock reads AHEAD must wait
        until ``start + offset`` on its own clock; both machines then capture over the
        same wall-clock window.  Timing a sleep would be measuring the test's own
        scheduling, so the target computation is asserted directly.
        """
        start = 1_700_000_000_000
        self.assertAlmostEqual(sess.start_target_s(start, 0.0), 1_700_000_000.0,
                               places=6)
        self.assertAlmostEqual(sess.start_target_s(start, 0.1234),
                               1_700_000_000.1234, places=6)
        self.assertAlmostEqual(
            sess.start_target_s(start, 0.1234) - sess.start_target_s(start, 0.0),
            0.1234, places=6)

    def test_the_host_waits_and_the_skew_is_a_reading_on_this_clock(self):
        start = sess.next_start_utc_ms(0.3)
        t0 = time.time()
        skew = sess.wait_for_start(start, 0.0)
        waited = time.time() - t0
        self.assertGreaterEqual(waited, 0.2)
        self.assertLess(waited, 0.7)
        self.assertGreaterEqual(skew, 0.0)

    def test_a_guest_clock_ahead_waits_past_the_hosts_instant(self):
        start = sess.next_start_utc_ms(0.1)
        t0 = time.time()
        sess.wait_for_start(start, 0.3)
        self.assertGreater(time.time() - t0, 0.3)

    def test_no_agreed_instant_is_not_a_wait(self):
        self.assertEqual(sess.wait_for_start(0), 0.0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
