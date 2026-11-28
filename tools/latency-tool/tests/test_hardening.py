"""The remote payload, the generated names, the guest's handshake and the reply.

Every case here is a bug with a sentence attached:

* a **gzip bomb** pasted or received from the remote partner, decompressed with no
  cap, which turns a 27 KB paste into gigabytes of memory;
* a **declared** chunk count and byte count that were never looked at, so a peer
  could ask this side to wait for a billion chunks;
* VDO.Ninja names derived from ``strftime("%m%d%H%M")`` alone, with the password
  equal to the room, so every name was predictable from the clock;
* the **guest** branch of the offset worker calling ``require_measured()``, which by
  ``clock.py``'s own design always refuses there: the guest reported "offset
  handshake failed" forever and could never arm a run;
* ``--drift-offset-ms``, documented as a way to prove the handshake measures a wrong
  clock instead of hiding it, and never applied;
* ``cmd_host`` and the invite allocator receiving the partner's payload and never
  answering it, so ``join --code`` could never obtain the stream URL or the start
  instant.

No real room names, codes or GUIDs appear here: the strings are placeholders, and
the generated ones are produced at run time and never written to a file.
"""

from __future__ import annotations

import base64
import gzip
import io
import json
import os
import sys
import threading
import time
import unittest
from contextlib import redirect_stdout
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL_DIR = os.path.dirname(HERE)
sys.path.insert(0, TOOL_DIR)

import bootstrap  # noqa: E402

bootstrap.install()

import session as sess  # noqa: E402
import ui  # noqa: E402
from latency_probe import cli as probe_cli  # noqa: E402
from latency_probe import coord  # noqa: E402
from latency_probe.clock import OffsetResult, TimeSample  # noqa: E402
from latency_probe.coord import run_offset_client, serve_offset_handshake  # noqa: E402

PLACEHOLDER_URL = "https://vdo.ninja/?view=PLACEHOLDER-STREAM&room=PLACEHOLDER-ROOM"


class _Channel:
    """A channel that records what was sent and replays a script."""

    code = "0-placeholder-code"

    def __init__(self, messages=(), reply=None):
        self.messages = list(messages)
        self.sent = []
        self.closed = False
        self._reply = reply

    def allocate(self, timeout=30.0):
        return self.code

    def set_code(self, code, timeout=30.0):
        self.code = code

    def receive(self, timeout=120.0):
        if self.messages:
            return self.messages.pop(0)
        if self._reply is not None:
            return self._reply
        raise RuntimeError("the script had no further messages")

    def send(self, text, timeout=60.0):
        self.sent.append(text)

    def close(self):
        self.closed = True


class _Events:
    def __init__(self):
        self.items = []

    def put(self, item):
        self.items.append(item)


def _partner_payload_json(role="partner") -> str:
    probe = sess.build_probe_payload(role, PLACEHOLDER_URL, ramp_hz=240.0,
                                     channel="manual")
    return sess.SessionPayload(
        session={
            "role": role,
            "room": "PLACEHOLDER-ROOM",
            "stream": "PLACEHOLDER-STREAM",
            "password": "PLACEHOLDER-PASSWORD",
            "own_view_url": PLACEHOLDER_URL,
            "canvas": [1920, 1080],
            "ramp_hz": 240.0,
            "sender": "latency-tool",
            "location": "PLACEHOLDER-CITY",
        },
        probe=json.loads(probe.to_json()),
    ).to_json()


# --- B1: the blob the remote partner sends ----------------------------------

class TestBlobDecode(unittest.TestCase):
    def test_a_gzip_bomb_is_refused_before_it_is_expanded(self):
        """27 KB of paste must not become gigabytes of heap.

        The compressed payload here inflates to 40 MB, which is over the cap and
        cheap to write: the point is that the size is known before the bytes are
        materialised, not after.
        """
        bomb = base64.b64encode(gzip.compress(b"x" * (40 * 1024 * 1024), 9)).decode()
        self.assertLess(len(bomb), 1024 * 1024, "the fixture itself must be small")
        with self.assertRaises(sess.SessionError) as ctx:
            sess.blob_decode(bomb)
        self.assertIn("refusing to decompress", str(ctx.exception))

    def test_a_declared_chunk_count_beyond_the_cap_is_refused(self):
        head = json.dumps({"type": "samples-head", "chunks": 10 ** 9,
                           "role": "partner", "bytes": 64})
        with self.assertRaises(sess.SessionError) as ctx:
            sess.receive_samples(_Channel([head]))
        self.assertIn("chunks", str(ctx.exception))

    def test_a_declared_byte_count_beyond_the_cap_is_refused(self):
        head = json.dumps({"type": "samples-head", "chunks": 1,
                           "role": "partner", "bytes": 10 ** 9})
        with self.assertRaises(sess.SessionError) as ctx:
            sess.receive_samples(_Channel([head]))
        self.assertIn("bytes", str(ctx.exception))

    def test_the_received_total_is_capped_even_when_the_head_lies(self):
        """The declaration is not trusted: the running total is capped too."""
        head = json.dumps({"type": "samples-head", "chunks": 2,
                           "role": "partner", "bytes": 100})
        chunks = [json.dumps({"type": "samples-chunk", "n": n, "data": "A" * 60000})
                  for n in range(2)]
        end = json.dumps({"type": "samples-end", "chunks": 2})
        with mock.patch.object(sess, "MAX_BLOB_BYTES", 100 * 1024):
            with self.assertRaises(sess.SessionError) as ctx:
                sess.receive_samples(_Channel([head] + chunks + [end]))
        self.assertIn("more than", str(ctx.exception))


# --- B2: the generated VDO.Ninja names --------------------------------------

class TestGeneratedNames(unittest.TestCase):
    def test_the_names_are_not_predictable_from_the_minute(self):
        """Two invites made back to back must not share a name.

        The old names were ``strftime("%m%d%H%M")`` and nothing else, so anyone who
        knew roughly when a session started knew the room, the stream and the
        password -- which were also all the same string.
        """
        first = ui.make_vdo_names()
        second = ui.make_vdo_names()
        self.assertNotEqual(first["room"], second["room"])
        self.assertNotEqual(first["stream"], second["stream"])
        self.assertNotEqual(first["password"], second["password"])
        self.assertEqual(len({first["room"], first["stream"], first["password"]}), 3,
                         "room, stream and password are three names, not one")
        self.assertIn(first["stream"], first["view_url"])


# --- B3: the guest answers the handshake and must not call it a failure -----

class _App:
    """The attributes ``ui.App``'s workers touch, with no Tk anywhere."""

    def __init__(self, channel):
        self.channel = channel
        self.events = _Events()
        self.offset = None
        self.partner_payload = None


class TestGuestOffsetHandshake(unittest.TestCase):
    def test_the_guest_answering_the_handshake_is_not_an_error(self):
        """``clock.py:96``: a partner-role result is not a measurement, by design.

        The guest only answers the host's four timestamps, so asking it for a
        measured offset always raised ``OffsetError`` -- and the guest reported
        "offset handshake failed" and could never arm a run.
        """
        channel = _Channel(reply=json.dumps({"t1": time.time()}))
        app = _App(channel)
        ui.App._offset_worker(app, "partner")
        errors = [e for e in app.events.items if e[0] == "error"]
        self.assertEqual(errors, [], "the guest answering the handshake is not a failure")
        self.assertEqual([e for e in app.events.items if e[0] == "offset"], [],
                         "the guest holds no measured offset and must not be given one")
        statuses = [str(e[1]) for e in app.events.items if e[0] == "status"]
        self.assertTrue(any("answered" in s.lower() for s in statuses), statuses)
        self.assertEqual(len(channel.sent), 9, "the guest answers nine exchanges")

    def test_the_host_still_produces_a_measured_offset(self):
        """The host owns the measurement; that half must keep working."""
        measured = OffsetResult(
            offset_s=0.010, method="placeholder direct TCP", rtt_s=0.001,
            jitter_s=0.0001, n=1,
            samples=[TimeSample(t1=1.0, t2=1.010, t3=1.010, t4=1.020)])

        def fake_serve(bind="0.0.0.0", port=0, samples=9, ready=None,
                       timeout_s=120.0, drift_s=0.0):
            if ready:
                ready("127.0.0.1:9")
            return measured, "127.0.0.1:9"

        app = _App(_Channel())
        with mock.patch.object(coord, "serve_offset_handshake", fake_serve):
            ui.App._offset_worker(app, "host")
        self.assertEqual([e for e in app.events.items if e[0] == "error"], [])
        views = [e[1] for e in app.events.items if e[0] == "offset"]
        self.assertEqual(len(views), 1)
        self.assertAlmostEqual(views[0].offset_ms, 10.0, places=3)


# --- B4: --drift-offset-ms --------------------------------------------------

class TestDriftOffset(unittest.TestCase):
    def test_a_client_clock_drift_is_measured_not_hidden(self):
        """A clock 50 ms fast must show up as a 50 ms offset, not be corrected away.

        Loopback, so the path contributes under a millisecond and the figure is the
        injected drift. This is what the flag is for: proving the handshake
        *measures* a wrong clock instead of hiding it.
        """
        box = {}

        def serve():
            box["result"], _ = serve_offset_handshake(
                bind="127.0.0.1", port=0, samples=5, timeout_s=30.0,
                ready=lambda addr: box.__setitem__("addr", addr))

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        for _ in range(300):
            if "addr" in box:
                break
            time.sleep(0.01)
        self.assertIn("addr", box, "the handshake never started listening")
        host, _, port = box["addr"].partition(":")
        run_offset_client(host, int(port), samples=5, timeout_s=30.0, drift_s=0.050)
        thread.join(30.0)
        self.assertIn("result", box, "the host never finished the exchange")
        self.assertAlmostEqual(box["result"].offset_s, 0.050, delta=0.020)

    def test_cmd_offset_passes_the_drift_to_the_handshake(self):
        measured = OffsetResult(
            offset_s=0.250, method="placeholder direct TCP", rtt_s=0.001,
            jitter_s=0.0001, n=1,
            samples=[TimeSample(t1=1.0, t2=1.250, t3=1.250, t4=1.020)])
        seen = {}

        def fake_serve(bind="0.0.0.0", port=0, samples=9, ready=None,
                       timeout_s=120.0, drift_s=0.0):
            seen["drift_s"] = drift_s
            return measured, "127.0.0.1:9"

        out = io.StringIO()
        with mock.patch.object(coord, "serve_offset_handshake", fake_serve):
            with redirect_stdout(out):
                probe_cli.main(["offset", "--host", "--drift-offset-ms=-250"])
        self.assertEqual(seen.get("drift_s"), -0.250)
        printed = out.getvalue()
        payload = json.loads(printed[printed.index("{"):])
        self.assertAlmostEqual(payload["value_ms"], 250.0, places=3)


# --- B5: the host must answer the invitation --------------------------------

class TestHostReply(unittest.TestCase):
    def test_cmd_host_answers_the_partner_and_still_falls_back_to_manual(self):
        """``join --code`` sends its payload and waits for one back.

        Without a reply the guest got nothing: no start instant, no stream URL, no
        handshake endpoint. The manual fallback that prints the payload to read out
        has to keep working when the channel refuses.
        """
        partner = coord.HandshakePayload(role="partner").to_json()
        sent_by_host = _Channel([partner])
        with mock.patch.object(coord, "WormholeChannel", lambda *a, **k: sent_by_host):
            with redirect_stdout(io.StringIO()):
                rc = probe_cli.main(["host"])
        self.assertEqual(rc, 0)
        self.assertEqual(len(sent_by_host.sent), 1,
                         "the host received the partner's payload and never replied")
        reply = json.loads(sent_by_host.sent[0])
        self.assertEqual(reply["role"], "host")
        self.assertGreater(reply["start_utc_ms"], 0)
        self.assertIn("offsets", reply)

        # The manual fallback is what a blocked rendezvous server leaves the user
        # with; a reply that fails to send must not remove it.
        def _refuse(*a, **k):
            raise coord.CoordError("placeholder: rendezvous server unreachable")

        broken = _Channel([partner])
        broken.receive = _refuse
        out = io.StringIO()
        with mock.patch.object(coord, "WormholeChannel", lambda *a, **k: broken):
            with redirect_stdout(out):
                rc = probe_cli.main(["host"])
        self.assertEqual(rc, 0)
        manual = out.getvalue()
        printed = json.loads(manual[manual.index("{"):])
        self.assertEqual(printed["role"], "host")
        self.assertGreater(printed["start_utc_ms"], 0)

    def test_the_invite_allocator_answers_the_partner(self):
        """``_allocate_worker`` is the GUI's ``cmd_host``: it must reply too."""
        channel = _Channel([_partner_payload_json()])
        app = _App(channel)
        host_blob = _partner_payload_json(role="host")
        with mock.patch.object(ui, "new_channel", lambda: channel):
            ui.App._allocate_worker(app, host_blob)
        self.assertEqual([e for e in app.events.items if e[0] == "error"], [])
        self.assertEqual(len(channel.sent), 1,
                         "the allocator received the partner's payload and never "
                         "replied")
        reply = json.loads(channel.sent[0])
        self.assertEqual(reply["probe"]["role"], "host")


if __name__ == "__main__":
    unittest.main()
