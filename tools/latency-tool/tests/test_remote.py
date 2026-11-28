"""The arithmetic in :mod:`remote`, tested against a construction whose answer is known.

DESIGN.md section 1 calls the offset's sign "the single most dangerous line in the
tool" and asks for one function and one test for it.  This is that test, and it is
deliberately not a test of the probe: the probe's own ``--selftest`` already covers
``clock.one_way_from``'s sign.  What is tested here is **this tool's** formula,
``L(partner->host) = delta_host + offset`` and ``L(host->partner) = delta_partner -
offset``, on samples built from a known clock offset and a known latency.

A wrong sign here reports a figure out by twice the offset -- with the 123.4 ms
offset used below, a true 31 ms would read as 216.8 ms, which looks like a
plausible latency rather than an error.
"""

from __future__ import annotations

import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

import bootstrap  # noqa: E402

bootstrap.install()

import remote  # noqa: E402
from session import RemoteSample, SideSamples  # noqa: E402

OFFSET_MS = 123.4          # the partner's clock is this far AHEAD
LATENCY_MS = 31.0          # partner -> host, the truth both directions must recover
RAMP_HZ = 240.0


def _side(role: str, samples) -> SideSamples:
    side = SideSamples(role=role, samples=list(samples), ramp_hz=RAMP_HZ,
                       capture_seconds=10.0,
                       capture_window_start_utc_ms=1_700_000_000_000,
                       capture_window_end_utc_ms=1_700_000_010_000)
    side.frames_decoded = len(side.samples)
    return side


def _synthetic_pair(n: int = 40, step_ms: int = 50):
    """Host and partner samples from a known offset and a known latency.

    Built from the clocks, not from the formulas under test:

    * a host-captured frame reads its own pattern at ``t_ref`` on the host's clock
      and the partner's arrived pattern at ``t_ref - true + offset`` (the partner
      published it ``true`` before it arrived, and the partner's clock reads
      ``offset`` ahead);
    * a partner-captured frame reads its own pattern at ``tau = t_ref + offset``
      and the host's arrived pattern at ``tau - true - offset``.

    Putting those into ``delta = own - partner`` gives
    ``delta_host = true - offset`` and ``delta_partner = true + offset``, which is
    why the two formulas have opposite signs even though both must return ``true``.
    """
    host_rows = []
    partner_rows = []
    base = 1_700_000_000_000
    for i in range(n):
        t_ref = base + i * step_ms
        t_recv = t_ref - LATENCY_MS + OFFSET_MS
        host_rows.append(RemoteSample(
            i=i, counter_own=i, counter_partner=1000 + i,
            delta_ms=float(t_ref - t_recv), utc_own_ms=int(round(t_ref)),
            utc_partner_ms=int(round(t_recv)),
            phase_own=i % 4, phase_partner=(i + 1) % 4,
            captured_utc_ms=int(round(t_ref))))
        tau = t_ref + OFFSET_MS
        host_seen = tau - LATENCY_MS - OFFSET_MS
        partner_rows.append(RemoteSample(
            i=i, counter_own=(i + 3) % 65536, counter_partner=i,
            delta_ms=float(tau - host_seen), utc_own_ms=int(round(tau)),
            utc_partner_ms=int(round(host_seen)), phase_own=(i + 2) % 4,
            phase_partner=i % 4, captured_utc_ms=int(round(t_ref))))
    return _side("host", host_rows), _side("partner", partner_rows)


def _offset(uncertainty_ms: float = 0.5) -> remote.OffsetView:
    return remote.OffsetView(offset_ms=OFFSET_MS, method="direct TCP",
                             uncertainty_ms=uncertainty_ms, rtt_ms=1.0,
                             jitter_ms=0.3, spread_ms=0.2, n=9)


class TestSignOfTheOffset(unittest.TestCase):
    def test_partner_to_host_recovers_the_known_latency(self):
        host, partner = _synthetic_pair()
        report = remote.merge_report(host, partner, _offset())
        d = report.directions[remote.DIRECTION_PARTNER_TO_HOST]
        self.assertEqual(d.n, 40)
        self.assertAlmostEqual(d.p50_ms, LATENCY_MS, places=3)

    def test_host_to_partner_recovers_the_same_known_latency(self):
        host, partner = _synthetic_pair()
        report = remote.merge_report(host, partner, _offset())
        d = report.directions[remote.DIRECTION_HOST_TO_PARTNER]
        self.assertEqual(d.n, 40)
        self.assertAlmostEqual(d.p50_ms, LATENCY_MS, places=3)

    def test_the_wrong_sign_is_twice_the_offset_away(self):
        """The failure this test exists for, stated as a number."""
        host, partner = _synthetic_pair()
        flipper = remote.OffsetView(offset_ms=-OFFSET_MS, method="deliberately wrong",
                                    uncertainty_ms=0.0, n=9)
        report = remote.merge_report(host, partner, flipper)
        d = report.directions[remote.DIRECTION_PARTNER_TO_HOST]
        self.assertAlmostEqual(d.p50_ms, LATENCY_MS - 2 * OFFSET_MS, places=3)
        self.assertNotAlmostEqual(d.p50_ms, LATENCY_MS, places=3)

    def test_apply_is_exactly_the_two_formulas(self):
        offset = _offset()
        self.assertAlmostEqual(
            offset.apply(10.0, remote.DIRECTION_PARTNER_TO_HOST), 10.0 + OFFSET_MS)
        self.assertAlmostEqual(
            offset.apply(10.0, remote.DIRECTION_HOST_TO_PARTNER), 10.0 - OFFSET_MS)
        with self.assertRaises(remote.RemoteError):
            offset.apply(10.0, "sideways")

    def test_a_zero_offset_measures_only_the_unbiased_delta(self):
        host, partner = _synthetic_pair()
        zero = remote.OffsetView(offset_ms=0.0, method="deliberate zero",
                                 uncertainty_ms=0.0, n=9)
        report = remote.merge_report(host, partner, zero)
        self.assertAlmostEqual(
            report.directions[remote.DIRECTION_PARTNER_TO_HOST].p50_ms,
            LATENCY_MS - OFFSET_MS, places=3)


class TestRefusal(unittest.TestCase):
    def test_offset_swamping_the_figure_refuses_it(self):
        host, partner = _synthetic_pair()
        big = _offset(uncertainty_ms=LATENCY_MS)  # >= p50 / 2
        report = remote.merge_report(host, partner, big)
        d = report.directions[remote.DIRECTION_PARTNER_TO_HOST]
        self.assertFalse(d.usable)
        self.assertIn("NOT USABLE AS A LATENCY", d.refuse_reason)
        self.assertIn("not usable", report.headline().lower())

    def test_a_tight_offset_lets_the_figure_through(self):
        host, partner = _synthetic_pair()
        report = remote.merge_report(host, partner, _offset(uncertainty_ms=1.0))
        d = report.directions[remote.DIRECTION_PARTNER_TO_HOST]
        self.assertTrue(d.usable)
        self.assertIn("31.0", report.headline())

    def test_the_boundary_is_half_the_p50(self):
        self.assertEqual(remote.refuse_when_offset_swamps(100.0, _offset(49.99)), "")
        self.assertNotEqual(remote.refuse_when_offset_swamps(100.0, _offset(50.0)), "")

    def test_the_figure_is_refused_when_the_figure_is_negative(self):
        """A negative one-way latency is not a latency, and the rule still fires."""
        offset = _offset(uncertainty_ms=1.0)
        reason = remote.refuse_when_offset_swamps(-100.0, offset)
        self.assertNotEqual(reason, "")
        self.assertIn("reversed offset sign", reason)

    def test_no_samples_is_a_refusal_not_a_zero(self):
        host = _side("host", [])
        report = remote.merge_report(host, None, _offset())
        self.assertEqual(report.directions[remote.DIRECTION_PARTNER_TO_HOST].n, 0)
        self.assertFalse(report.directions[remote.DIRECTION_PARTNER_TO_HOST].usable)
        self.assertIn("no usable figure", report.headline())


class TestMissingPartner(unittest.TestCase):
    def test_the_host_half_survives_without_the_partner(self):
        host, _ = _synthetic_pair()
        report = remote.merge_report(host, None, _offset())
        self.assertTrue(report.directions[remote.DIRECTION_PARTNER_TO_HOST].usable)
        missing = report.directions[remote.DIRECTION_HOST_TO_PARTNER]
        self.assertFalse(missing.usable)
        self.assertIn("never arrived", missing.refuse_reason)
        self.assertIsNone(report.accounting["partner"])
        self.assertFalse(report.accounting["window_overlap"]["checked"])

    def test_no_measured_offset_refuses_before_any_arithmetic(self):
        host, _ = _synthetic_pair()
        unmeasured = remote.OffsetView(offset_ms=0.0, method="never ran",
                                       uncertainty_ms=0.0, n=0)
        with self.assertRaises(remote.RemoteError):
            remote.merge_report(host, None, unmeasured)


class TestDriftAndAccounting(unittest.TestCase):
    def test_offset_movement_across_the_run_is_reported(self):
        host, partner = _synthetic_pair()
        before = _offset()
        after = remote.OffsetView(offset_ms=OFFSET_MS + 4.0, method="direct TCP",
                                  uncertainty_ms=0.5, n=9)
        report = remote.merge_report(host, partner, before, offset_after=after)
        self.assertAlmostEqual(before.movement_ms(after), 4.0, places=6)
        self.assertTrue(any("drift" in n or "movement" in n for n in report.notes))

    def test_per_side_spans_stay_on_one_machine(self):
        host, partner = _synthetic_pair(n=40, step_ms=50)
        account = remote.side_accounting(host)
        self.assertEqual(account["counter_span_own"], 39)
        self.assertEqual(account["counter_span_partner_as_seen_here"], 39)
        self.assertEqual(account["counter_span_difference"], 0)
        self.assertIn("noise", account["note"])

    def test_cross_machine_counter_difference_is_not_a_drop_count(self):
        """The probe's routing-delay cross-check must NOT be computed here."""
        host, partner = _synthetic_pair()
        report = remote.merge_report(host, partner, _offset())
        text = remote.format_text(report)
        self.assertIn("deliberately_not_computed", str(report.accounting.keys()))
        self.assertNotIn("routing_delay_frames:", text)
        self.assertNotIn("dropped_total", text)


class TestLocations(unittest.TestCase):
    """The operator's free-text location, and what it is not."""

    def test_the_report_names_both_places_and_the_route(self):
        host, partner = _synthetic_pair()
        host.location = "Berlin, DE"
        partner.location = "rural Ontario"
        report = remote.merge_report(host, partner, _offset())
        self.assertEqual(report.host_location, "Berlin, DE")
        self.assertEqual(report.partner_location, "rural Ontario")
        text = remote.format_text(report)
        self.assertIn("rural Ontario  ->  Berlin, DE", text)
        self.assertIn("where:", text)

    def test_the_headline_carries_the_route_so_a_figure_is_never_placeless(self):
        host, partner = _synthetic_pair()
        host.location = "Berlin, DE"
        partner.location = "rural Ontario"
        line = remote.merge_report(host, partner, _offset()).headline()
        self.assertIn("rural Ontario  ->  Berlin, DE", line)
        self.assertIn("p50", line)

    def test_a_missing_location_says_so_rather_than_guessing_one(self):
        host, partner = _synthetic_pair()
        report = remote.merge_report(host, partner, _offset())
        self.assertIn("location not given", report.route())
        self.assertNotIn("http", report.route())

    def test_the_json_records_that_the_location_was_typed_by_hand(self):
        host, partner = _synthetic_pair()
        host.location = "somewhere"
        payload = remote.merge_report(host, partner, _offset()).to_dict()
        note = payload["locations"]["note"]
        self.assertIn("typed", note)
        self.assertIn("Not derived", note)
        self.assertIn("IP address", note)

    def test_the_location_survives_the_samples_wire_format(self):
        side = _side("partner", [])
        side.location = "Oslo, NO"
        import session as sess
        back = sess.SideSamples.from_json(side.to_json())
        self.assertEqual(back.location, "Oslo, NO")


class TestTextReport(unittest.TestCase):
    def test_the_text_report_carries_the_offset_and_never_a_mean(self):
        host, partner = _synthetic_pair()
        report = remote.merge_report(host, partner, _offset(uncertainty_ms=2.5))
        text = remote.format_text(report)
        self.assertIn("offset +123.400 ms", text)
        self.assertIn("+-2.500 ms", text)
        self.assertIn("p50", text)
        self.assertNotIn("mean", text.lower())
        self.assertTrue(text.isascii())

    def test_relayed_handshake_is_named_in_the_report(self):
        host, partner = _synthetic_pair()
        relayed = remote.OffsetView(offset_ms=OFFSET_MS, method="coordination relay",
                                    uncertainty_ms=40.0, rtt_ms=80.0, jitter_ms=70.0,
                                    n=9, relay=True)
        report = remote.merge_report(host, partner, relayed)
        self.assertTrue(any("relay" in n for n in report.notes))
        self.assertFalse(report.directions[
            remote.DIRECTION_PARTNER_TO_HOST].usable)


if __name__ == "__main__":
    unittest.main(verbosity=2)
