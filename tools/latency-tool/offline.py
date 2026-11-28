"""Run the whole measurement path with no GUI: this is the tool's own gate.

It builds the same :class:`CaptureService` the window uses, captures, decodes both
halves in the two decoder threads, merges, and writes the report -- so the capture,
decode, accounting, offset arithmetic and export code all execute, and their output
is a file that can be inspected.

Three sources:

``--source file``
    A synthetic clip.  Nothing about it is a measurement: it exercises the path and
    its known delay is the only ground truth available without a live scene.
``--source device``
    The real thing, for one machine: the OBS virtual camera through ffmpeg's
    DirectShow input.  The left half needs this machine's own pattern, which means
    the tool's Spout sender and OBS; without them the halves do not decode and the
    report says which edge is missing.
``--fake-partner``
    Makes up the OTHER machine's samples from a known clock offset and a known
    latency, so the two-machine merge, the sign of the offset and the refusal rule
    are all exercised end to end.  It is labelled as synthetic in the report.

Usage::

    python offline.py --source file --file artifacts/fixture.mp4 --seconds 6 \
        --fake-partner --fake-offset-ms 123.4 --fake-true-ms 31

    python offline.py --source device --device "OBS Virtual Camera" --seconds 10
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import bootstrap  # noqa: E402

bootstrap.install()

from latency_probe import protocol  # noqa: E402

import capture_service as cs  # noqa: E402
import remote  # noqa: E402
from session import RemoteSample, SideSamples  # noqa: E402


def default_out_dir() -> str:
    return os.path.join(os.environ.get("USERPROFILE", os.path.expanduser("~")),
                        "Documents", "LatencyTool", "runs")


def pick_out_dir(preferred: str) -> tuple:
    """The reports folder, or a fallback that actually exists and is writable.

    ``Documents`` is not writable for every account on every machine (measured on
    this host: ``Access is denied`` creating ``Documents\\LatencyTool``), and a
    report that cannot be written is worse than one written somewhere else.  The
    fallback is ``runs`` beside the tool, and the caller is told which was used.
    """
    candidates = [preferred, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                          "runs")]
    errors = []
    for path in candidates:
        try:
            os.makedirs(path, exist_ok=True)
            probe = os.path.join(path, ".write-probe")
            with open(probe, "w", encoding="utf-8") as fh:
                fh.write("ok")
            os.remove(probe)
            note = "" if path == preferred else (
                f"could not write into {preferred!r} ({'; '.join(errors)}); reports are "
                f"going to {path!r} instead")
            return path, note
        except OSError as exc:
            errors.append(f"{type(exc).__name__}: {exc}")
    raise SystemExit("no writable folder for the report: " + "; ".join(errors))


def parse_args(argv=None):
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description="latency-tool offline runner")
    ap.add_argument("--source", choices=("file", "device"), default="file")
    ap.add_argument("--file", default=os.path.join(here, "artifacts", "fixture.mp4"))
    ap.add_argument("--device", default="OBS Virtual Camera")
    ap.add_argument("--seconds", type=float, default=6.0)
    ap.add_argument("--width", type=int, default=cs.DEFAULT_CAPTURE_WIDTH)
    ap.add_argument("--height", type=int, default=cs.DEFAULT_CAPTURE_HEIGHT)
    ap.add_argument("--fps", type=int, default=cs.DEFAULT_CAPTURE_FPS)
    ap.add_argument("--ramp-hz", type=float, default=240.0)
    ap.add_argument("--sender", default="latency-tool")
    ap.add_argument("--decoders", type=int, default=2)
    ap.add_argument("--opencv", action="store_true",
                    help="capture with cv2.VideoCapture instead of the ffmpeg pipe")
    ap.add_argument("--realtime", action="store_true",
                    help="pace a --source file clip at its own frame rate (a live "
                         "camera's behaviour). Off by default so a long validation "
                         "run finishes quickly; the achieved rate is reported anyway")
    ap.add_argument("--fake-partner", action="store_true",
                    help="synthesize the other machine's samples from a known offset "
                         "and a known latency, so the merge and the offset's sign are "
                         "exercised end to end (labelled synthetic in the report)")
    ap.add_argument("--fake-offset-ms", type=float, default=123.4,
                    help="the partner clock's deliberate offset from this one: "
                         "partner = host + offset")
    ap.add_argument("--fake-true-ms", type=float, default=31.0,
                    help="the latency the fake partner's samples are built from, for "
                         "one direction")
    ap.add_argument("--out-dir", default=default_out_dir())
    ap.add_argument("--location", default="",
                    help="free text about where this run is happening: typed by hand, "
                         "never derived from an IP address or anything else the machine "
                         "knows. It is recorded in the report")
    ap.add_argument("--partner-location", default="",
                    help="the same, for the other end. With --fake-partner it is the "
                         "synthetic partner's location")
    ap.add_argument("--tag", default="")
    return ap.parse_args(argv)


def fake_partner(host: SideSamples, offset_ms: float, true_ms: float,
                 partner_location: str = "") -> SideSamples:
    """The other machine's samples, built so the answer is known in advance.

    ``offset_ms`` is ``partner_clock - host_clock`` (the partner's clock is this far
    ahead) and ``true_ms`` is the one-way latency both directions must recover.

    The construction, worked from the clocks rather than from the formula, because
    the sign is the whole point:

    * **host-captured frame.**  The host's own pattern reads the host's clock now,
      ``t_ref``.  The partner's pattern arrived ``true_ms`` of transit after it was
      published, and its publish instant read ``offset`` ahead on the partner's
      clock, so the host decodes it at ``t_recv = (t_ref - true) + offset``.  Hence
      ``delta_host = t_ref - t_recv = true - offset``, and the design's formula
      ``delta_host + offset = true`` recovers the latency.
    * **partner-captured frame.**  Pick the instant the partner's own pattern reads
      its own clock, ``tau = t_ref + offset`` (the same instant as the host's
      ``t_ref``, expressed on the partner's clock).  The host's pattern visible in
      that frame was published ``true`` earlier on the host's clock and therefore
      reads ``(tau - offset) - true`` on the host's clock, which is
      ``host_seen = tau - true - offset``.  Hence
      ``delta_partner = tau - host_seen = true + offset``, and the design's formula
      ``delta_partner - offset = true`` recovers the latency.

    Both are asserted numerically in ``tests/test_remote.py``, which manufactures its
    own samples the same way instead of calling this function, so a change here
    cannot silently agree with a change there.
    """
    out = SideSamples(role="partner", capture_label="SYNTHETIC partner (--fake-partner)",
                      geometry=host.geometry, frame_size=list(host.frame_size),
                      ref_xy=list(host.ref_xy), recv_xy=list(host.recv_xy),
                      ramp_hz=host.ramp_hz, sender=host.sender,
                      location=partner_location,
                      capture_window_start_utc_ms=host.capture_window_start_utc_ms,
                      capture_window_end_utc_ms=host.capture_window_end_utc_ms,
                      capture_seconds=host.capture_seconds)
    samples = []
    for n, s in enumerate(host.samples):
        tau = int(round(s.utc_own_ms + offset_ms))
        host_seen = int(round(tau - true_ms - offset_ms))
        samples.append(RemoteSample(
            i=n,
            counter_own=(s.counter_own + 3) % protocol.COUNTER_MOD,
            counter_partner=s.counter_partner,
            delta_ms=float(tau - host_seen),
            utc_own_ms=tau,
            utc_partner_ms=host_seen,
            phase_own=(s.phase_own + 2) % 4,
            phase_partner=s.phase_partner,
            captured_utc_ms=s.captured_utc_ms,
        ))
    out.samples = samples
    out.frames_decoded = len(samples)
    return out


def main(argv=None) -> int:
    args = parse_args(argv)
    if args.source == "file":
        source = cs.file_source(args.file, args.width, args.height,
                                realtime=args.realtime)
    elif args.opencv:
        source = cs.OpenCvSource(args.device, args.width, args.height, args.fps)
    else:
        source = cs.dshow_source(args.device, args.width, args.height, args.fps)
    print(f"source: {source.label}")
    if isinstance(source, cs.FfmpegSource):
        print("command: " + " ".join(source.command))

    service = cs.CaptureService()
    t0 = time.perf_counter()
    try:
        service.open(source)
    except Exception as exc:
        print(f"FAILED to open the source: {type(exc).__name__}: {exc}")
        return 2
    geometry = service.probe_geometry(timeout_s=10.0)
    print(f"geometry: {geometry.name} frame {geometry.frame_size} "
          f"ref {geometry.ref_xy} recv {geometry.recv_xy}")
    if geometry.detail:
        print("detail: " + geometry.detail)
    if not geometry.probed:
        print("NOTE: neither hypothesis decoded on the first frames. The run continues "
              "and will report the decoder's own rejection reasons.")
    if service.static_warning:
        print("WARNING: " + service.static_warning)

    def progress(state):
        print(f"  {state['elapsed_s']:>5.1f}s  samples {state['samples']:<5} "
              f"decoded {state['frames_decoded']:<6} rejected {state['rejected']}")

    side = service.capture_session(args.seconds, mode="partner", ramp_hz=args.ramp_hz,
                                   sender=args.sender, decoders=args.decoders,
                                   location=args.location, progress=progress)
    service.close()
    print(f"captured and decoded in {time.perf_counter() - t0:.1f}s: "
          f"{len(side.samples)} samples, {side.frames_read} frames read, "
          f"{side.frames_dropped_by_decoder} dropped by the decoder, "
          f"{side.rejected} rejected"
          + (f" ({side.stop_reason})" if side.stop_reason else ""))

    offset = remote.OffsetView(
        offset_ms=args.fake_offset_ms,
        method="SYNTHETIC (offline.py --fake-offset-ms)" if args.fake_partner
        else "none: offline single-machine run",
        # Zero uncertainty so the offline run reports a figure; a real run's
        # uncertainty comes from the handshake's minimum-delay RTT and its jitter.
        uncertainty_ms=0.0, rtt_ms=0.0, jitter_ms=0.0, spread_ms=0.0,
        n=9 if args.fake_partner else 1, relay=False,
        at_utc_ms=side.capture_window_start_utc_ms)
    partner = fake_partner(side, args.fake_offset_ms, args.fake_true_ms,
                           args.partner_location) \
        if args.fake_partner else None

    report = remote.merge_report(side, partner, offset)
    text = remote.format_text(report)
    print()
    print(text)

    out_dir, out_note = pick_out_dir(args.out_dir)
    if out_note:
        print("NOTE: " + out_note)
    tag = args.tag or time.strftime("%Y%m%d-%H%M%S")
    payload = report.to_dict()
    payload["synthetic"] = bool(args.fake_partner)
    payload["run"] = {
        "source": source.label,
        "command": getattr(source, "command", None),
        "seconds": args.seconds,
        "ramp_hz": args.ramp_hz,
        "started_utc_ms": side.capture_window_start_utc_ms,
        "synthetic_partner_offset_ms": args.fake_offset_ms if args.fake_partner else None,
        "synthetic_true_ms": args.fake_true_ms if args.fake_partner else None,
    }
    payload["samples"] = {
        "host": [s.to_list() for s in side.samples],
        "partner": [s.to_list() for s in partner.samples] if partner else None,
    }
    json_path = os.path.join(out_dir, f"offline-{tag}.json")
    txt_path = os.path.join(out_dir, f"offline-{tag}.txt")
    with open(json_path, "w", encoding="utf-8") as fh:
        json.dump(payload, fh, indent=2)
        fh.write("\n")
    with open(txt_path, "w", encoding="utf-8") as fh:
        fh.write(text)
    print(f"wrote {json_path}")
    print(f"wrote {txt_path}")
    return 0 if side.samples else 1


if __name__ == "__main__":
    raise SystemExit(main())
