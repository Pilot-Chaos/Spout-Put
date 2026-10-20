"""Command line for the latency probe.

    python -m latency_probe --selftest
    python -m latency_probe sender --name latency-probe --seconds 600
    python -m latency_probe measure --mode A --capture virtualcam --reference 0,0 --received 960,0

Run ``python -m latency_probe <command> --help`` for the rest.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time
from typing import List, Optional, Tuple

# Allow ``python latency_probe/cli.py`` as well as ``python -m latency_probe``.
if __package__ in (None, ""):  # pragma: no cover - convenience path
    sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    from latency_probe import capture as capture_mod
    from latency_probe import coord, modes, protocol
    from latency_probe import selftest as selftest_mod
    from latency_probe import sender as sender_mod
else:
    from . import capture as capture_mod
    from . import coord, modes, protocol
    from . import selftest as selftest_mod
    from . import sender as sender_mod


def _xy(text: str) -> Tuple[int, int]:
    try:
        x, y = (int(v) for v in text.replace(" ", "").split(","))
    except Exception:
        raise argparse.ArgumentTypeError(f"expected 'x,y', got {text!r}")
    return x, y


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="latency-probe",
        description="Glass-to-glass latency probe: a pattern that encodes the instant "
                    "it was drawn, read back from a capture source.",
    )
    p.add_argument("--selftest", action="store_true",
                   help="prove the pattern and the decoder with no OBS, no Spout and "
                        "no network")
    p.add_argument("--verbose", action="store_true", help="show passing check detail too")
    sub = p.add_subparsers(dest="command")

    s = sub.add_parser("sender", help="publish the pattern (Spout, window or dry run)")
    s.add_argument("--name", default=sender_mod.SENDER_DEFAULT)
    s.add_argument("--seconds", type=float, default=600.0)
    s.add_argument("--fps", type=float, default=60.0)
    s.add_argument("--ramp-hz", type=float, default=240.0,
                   help="how fast the phase ramp advances; 240 = one 4-step cycle "
                        "per 60 Hz app frame")
    s.add_argument("--sink", choices=("spout", "window", "dry-run"), default="spout")
    s.add_argument("--canvas", default="",
                   help="WxH BASE frame to publish; the wire picture is 2W x H and the "
                        "pattern is drawn in its colour (left) half, fully opaque. "
                        "Empty publishes the 960x540 block alone (packed to 1920x540)")
    s.add_argument("--block-at", default="0,0",
                   help="where the block sits in the colour half of a --canvas base frame")
    s.add_argument("--json", default="", help="write the publish stats here")

    m = sub.add_parser("measure", help="measure latency from a capture source")
    m.add_argument("--mode", choices=("A", "B", "C"), default="A")
    m.add_argument("--capture", choices=("virtualcam", "window", "file"),
                   default="virtualcam")
    m.add_argument("--device", default="OBS Virtual Camera",
                   help="DirectShow device NAME (indices shift between sessions)")
    m.add_argument("--window", default="OBS", help="window title substring for --capture window")
    m.add_argument("--rect", default="", help="window rect x,y,w,h; empty finds it by title")
    m.add_argument("--file", default="", help="video file for --capture file")
    m.add_argument("--reference", type=_xy, default=(0, 0),
                   help="where the reference block starts in the captured frame")
    m.add_argument("--received", type=_xy, default=(960, 0),
                   help="where the received block starts in the captured frame")
    m.add_argument("--protocol-version", default=protocol.PROTOCOL_VERSION,
                   help="refuse to measure a peer whose pattern version differs")
    m.add_argument("--seconds", type=float, default=30.0)
    m.add_argument("--ramp-hz", type=float, default=240.0,
                   help="the publisher's ramp rate, folded into delta. The phase "
                        "field carries the step, not the rate, so it cannot be "
                        "decoded: say it here. One ramp step is 1000/ramp-hz ms, "
                        "which is finer than the UTC field's 1 ms only above "
                        "1000 Hz")
    m.add_argument("--max-frames", type=int, default=0)
    m.add_argument("--sample-every", type=int, default=1,
                   help="decode one captured frame in every N. The decoder is pure "
                        "Python and does not keep up with 60 fps; the achieved rate "
                        "is reported rather than assumed.")
    m.add_argument("--json", default="", help="write the summary here")
    m.add_argument("--blob", default="",
                   help="Mode C: the coordination payload, pasted (manual fallback)")
    m.add_argument("--offset-host", default="",
                   help="Mode C: host:port of a direct-TCP offset handshake to run first")
    m.add_argument("--timeout", type=float, default=120.0)

    h = sub.add_parser("host", help="start coordination: print a code, then the payload")
    h.add_argument("--seconds", type=float, default=600.0)
    h.add_argument("--stream-url", default="")
    h.add_argument("--ramp-hz", type=float, default=240.0)
    h.add_argument("--manual", action="store_true",
                   help="skip magic wormhole and print the payload to read out")
    h.add_argument("--start-in", type=float, default=30.0,
                   help="seconds from now for the agreed start instant")
    h.add_argument("--offset-port", type=int, default=0,
                   help="TCP port for the offset handshake; 0 picks a free one")
    # ``cmd_host`` reads this for both halves of the exchange, and it was never
    # declared: every non-manual ``host`` run died with AttributeError as soon as the
    # partner's payload was awaited, so the reply could never be sent either.
    h.add_argument("--timeout", type=float, default=180.0)

    j = sub.add_parser("join", help="join coordination with a code or a pasted payload")
    j.add_argument("--code", default="", help="the spoken code, e.g. 7-crossover-clockwork")
    j.add_argument("--blob", default="", help="a pasted payload (manual fallback)")
    j.add_argument("--timeout", type=float, default=180.0)

    o = sub.add_parser("offset", help="run the four-timestamp exchange")
    o.add_argument("--host", action="store_true", help="serve; prints host:port")
    o.add_argument("--client", default="", help="connect to host:port")
    o.add_argument("--samples", type=int, default=9)
    o.add_argument("--timeout", type=float, default=120.0)
    o.add_argument("--drift-offset-ms", type=float, default=0.0,
                   help="add this to this machine's clock reading, to prove the "
                        "handshake corrects an offset instead of hiding it")
    o.add_argument("--json", default="")

    c = sub.add_parser("capture", help="pass one: store the composited frames, no decoding")
    c.add_argument("--capture", choices=("virtualcam", "window", "file"), default="virtualcam")
    c.add_argument("--device", default="OBS Virtual Camera")
    c.add_argument("--window", default="OBS")
    c.add_argument("--rect", default="")
    c.add_argument("--file", default="")
    c.add_argument("--seconds", type=float, default=20.0)
    c.add_argument("--ramp-hz", type=float, default=240.0,
                   help="the publisher's ramp rate; it travels in the bundle "
                        "because the phase field carries the step, not the rate")
    c.add_argument("--max-frames", type=int, default=0)
    c.add_argument("--sample-every", type=int, default=1,
                   help="keep one captured frame in every N")
    c.add_argument("--reference", type=_xy, default=(0, 0),
                   help="where the reference block sits in the captured frame")
    c.add_argument("--received", type=_xy, default=(960, 0),
                   help="where the received block sits in the captured frame")
    c.add_argument("--out", required=True,
                   help="where to write the capture bundle (.npz plus frames)")

    a = sub.add_parser("analyse", help="pass two: decode a capture bundle and report")
    a.add_argument("--bundle", required=True)
    a.add_argument("--reference", type=_xy, default=None)
    a.add_argument("--received", type=_xy, default=None)
    a.add_argument("--ramp-hz", type=float, default=None,
                   help="override the publisher's ramp rate recorded in the bundle. "
                        "Needed for a bundle written before the ramp rate travelled "
                        "in it, or when the capture was taken with the wrong one")
    a.add_argument("--json", default="")

    d = sub.add_parser("demo-video", help="write a synthetic two-up clip for offline testing")
    d.add_argument("--out", required=True)
    d.add_argument("--frames", type=int, default=240)
    d.add_argument("--delay-ms", type=float, default=33.3,
                   help="what the received half lags the reference half by")
    d.add_argument("--fps", type=float, default=60.0)
    d.add_argument("--quality", type=int, default=70,
                   help="JPEG quality applied to the received half only")
    d.add_argument("--ramp-hz", type=float, default=None,
                   help="override the ramp rate. The default 240 Hz is one full "
                        "4-step cycle per 60 Hz frame, which is right when the "
                        "publisher runs at 240 Hz but ALIASES against a 60 Hz "
                        "publisher: every frame then shows the same ramp step. Use "
                        "something that is not an integer multiple of the frame rate "
                        "(for example 230) to exercise sub-frame resolution in a "
                        "60 fps clip.")
    d.add_argument("--drop-every", type=int, default=0,
                   help="skip a PUBLISH every N frames: the file simply has fewer "
                        "frames, and a correct drop detector still reports zero")
    d.add_argument("--recv-drop-every", type=int, default=0,
                   help="lose a frame on the RECEIVED path every N frames: the "
                        "received counter jumps by two, which is what the drop "
                        "detector must catch")

    return p


# --- commands ---------------------------------------------------------------

def cmd_selftest(args) -> int:
    rep = selftest_mod.run_selftest(verbose=args.verbose)
    print("latency-probe --selftest")
    print(rep.render(verbose=args.verbose))
    return 0 if rep.ok else 1


def _canvas(text: str) -> Tuple[int, int]:
    if not text:
        return 0, 0
    try:
        w, h = (int(v) for v in text.lower().split("x"))
    except Exception:
        raise SystemExit(f"--canvas expects WxH, got {text!r}")
    return w, h


def cmd_sender(args) -> int:
    cw, chh = _canvas(args.canvas)
    pub = sender_mod.Publisher(
        name=args.name, fps=args.fps, ramp_hz=args.ramp_hz,
        canvas_w=cw, canvas_h=chh, block_at=args.block_at_arg,
    )
    sink = None
    try:
        if args.sink == "spout":
            w = cw or protocol.BLOCK_W
            h = chh or protocol.BLOCK_H
            sink = sender_mod.SpoutSink(args.name, w, h)
        elif args.sink == "window":
            sink = sender_mod.WindowSink()
        else:
            sink = sender_mod.DryRunSink(verify=False)
        print(f"publishing {args.ramp_hz:g} Hz ramp, fps={args.fps:g}, "
              f"sink={args.sink}, name={args.name!r}")
        stats = sender_mod.publish_loop(pub, args.seconds, sink)
        summary = stats.summary()
        print(json.dumps(summary, indent=2))
        if args.json:
            modes.json_dump(summary, args.json)
    finally:
        if sink is not None and hasattr(sink, "close"):
            sink.close()
    return 0


def _open_capture(args):
    kw = {}
    if args.capture == "virtualcam":
        kw = {"name": args.device}
    elif args.capture == "window":
        if args.rect:
            x, y, w, h = (int(v) for v in args.rect.split(","))
            kw = {"title": args.window, "region": (x, y, x + w, y + h)}
        else:
            kw = {"title": args.window}
    else:
        kw = {"path": args.file}
    return capture_mod.open_source(args.capture, **kw)


def _frame_budget(seconds: float, max_frames: int, what: str) -> Optional[int]:
    """The frame cap for a capture loop, refusing a pair that cannot end.

    ``--max-frames 0`` means "no cap" and a zero duration is falsy in the capture
    loops, so ``--seconds 0 --max-frames 0`` leaves ``while True:`` with nothing to
    break on.  That is a capture that runs until the process is killed, so it is
    refused before a capture source is opened rather than after.
    """
    if seconds <= 0 and not max_frames:
        raise SystemExit(
            f"refusing to {what}: --seconds 0 with --max-frames 0 has no stopping "
            "condition, so the capture would run until the process is killed. Give a "
            "positive --seconds, or a positive --max-frames."
        )
    return max_frames or None


def cmd_measure(args) -> int:
    if args.protocol_version != protocol.PROTOCOL_VERSION:
        raise SystemExit(
            f"refusing to measure: this build speaks {protocol.PROTOCOL_VERSION!r}, "
            f"--protocol-version says {args.protocol_version!r}"
        )
    max_frames = _frame_budget(args.seconds, args.max_frames, "measure")
    src = _open_capture(args)
    try:
        if args.mode == "A":
            res = modes.run_mode_a(
                src, args.reference, args.received, args.seconds,
                max_frames=max_frames,
                progress=_progress,
                stop_on_null=args.capture in ("file",),
                sample_every=args.sample_every,
                ramp_hz=args.ramp_hz,
            )
            summary = res.summary()
        elif args.mode == "B":
            res = modes.run_mode_b(src, args.received, args.seconds)
            summary = res.summary()
        else:
            offset = _mode_c_offset(args)
            try:
                res = modes.run_mode_c(src, args.received, args.seconds, offset)
            except modes.OffsetError as exc:
                raise SystemExit(str(exc)) from exc
            summary = res.summary()
    finally:
        src.release()
    print(json.dumps(summary, indent=2))
    if args.json:
        modes.json_dump(summary, args.json)
    return 0


def _progress(n: int, read: int) -> None:
    if n % 60 == 0 and n:
        print(f"  {n} samples from {read} frames", file=sys.stderr)


def _mode_c_offset(args):
    if args.blob:
        payload = coord.parse_manual(args.blob)
        print(f"offset: using the pasted payload ({payload.channel or 'manual'})",
              file=sys.stderr)
        endpoint = payload.offsets.get("endpoint") if isinstance(payload.offsets, dict) else None
        if endpoint:
            host, _, port = str(endpoint).partition(":")
            return coord.run_offset_client(host, int(port or 0), timeout_s=args.timeout)
    if args.offset_host:
        host, _, port = args.offset_host.partition(":")
        result = coord.run_offset_client(host, int(port or 0), timeout_s=args.timeout)
        # The host computes the offset and sends it back over the same channel in a
        # real session; a bare client run can only report the round trip.
        print("offset: client side completed; the host owns the offset figure",
              file=sys.stderr)
        return result
    raise SystemExit(
        "Mode C needs the offset handshake first: pass --offset-host host:port, or "
        "--blob with the payload the host printed. Refusing to print a one-way figure "
        "without an offset."
    )


def cmd_host(args) -> int:
    payload = coord.HandshakePayload(
        role="host",
        start_utc_ms=int((time.time() + args.start_in) * 1000),
        epoch_ms=int(time.time() * 1000),
        ramp_hz=args.ramp_hz,
        stream_url=args.stream_url,
        channel="manual" if args.manual else "magic-wormhole",
    )
    endpoint_holder: List[str] = []

    def ready(addr: str) -> None:
        endpoint_holder.append(addr)
        payload.offsets["endpoint"] = addr
        print(f"offset handshake listening on {addr}", file=sys.stderr)

    if args.manual:
        print("manual coordination: read this payload to the partner")
        print(payload.to_json())
        return 0

    channel = coord.WormholeChannel()
    try:
        code = channel.allocate()
        print(f"code: {code}")
        print("tell the partner to run: python -m latency_probe join --code " + code)
        text = channel.receive(timeout=args.timeout)
        partner = coord.HandshakePayload.from_json(text)
        print(f"partner joined as {partner.role!r}")
        payload.offsets["partner"] = partner.offsets
        payload.channel = "magic-wormhole"
        # The partner sent its payload and is waiting for this one: without a reply
        # ``join --code`` gets nothing -- no start instant, no stream URL and no
        # handshake endpoint -- and hangs until its timeout.  Sent before anything is
        # printed so a refused send falls into the same manual fallback below.
        channel.send(payload.to_json(), timeout=args.timeout)
        print("payload:")
        print(payload.to_json())
    except coord.CoordError as exc:
        print(f"magic wormhole unavailable: {exc}", file=sys.stderr)
        print("falling back to manual coordination; read this payload to the partner")
        print(payload.to_json())
        return 0
    finally:
        channel.close()
    return 0


def cmd_join(args) -> int:
    if args.blob:
        payload = coord.parse_manual(args.blob)
        print(f"joined from a pasted payload ({payload.channel or 'manual'})")
        print(payload.to_json())
        return 0
    if not args.code:
        raise SystemExit("give --code (from the host) or --blob (the manual fallback)")
    channel = coord.WormholeChannel()
    try:
        channel.set_code(args.code, timeout=args.timeout)
        mine = coord.HandshakePayload(role="partner")
        channel.send(mine.to_json(), timeout=args.timeout)
        text = channel.receive(timeout=args.timeout)
        payload = coord.HandshakePayload.from_json(text)
        print("joined")
        print(payload.to_json())
    except coord.CoordError as exc:
        raise SystemExit(f"coordination failed: {exc}") from exc
    finally:
        channel.close()
    return 0


def cmd_offset(args) -> int:
    drift_s = args.drift_offset_ms / 1000.0
    if args.host:
        result, addr = coord.serve_offset_handshake(samples=args.samples, ready=None,
                                                    drift_s=drift_s)
        print(f"offset host listening on {addr}")
        out = modes._offset_dict(result)
        print(json.dumps(out, indent=2))
        if args.json:
            modes.json_dump(out, args.json)
        return 0
    if not args.client:
        raise SystemExit("pass --host to serve, or --client host:port to connect")
    host, _, port = args.client.partition(":")
    coord.run_offset_client(host, int(port or 0), samples=args.samples,
                            timeout_s=args.timeout, drift_s=drift_s)
    print("client side done")
    return 0


def cmd_capture(args) -> int:
    """Pass one: read frames as fast as the source gives them and store them."""
    from . import bundle

    max_frames = _frame_budget(args.seconds, args.max_frames, "capture")
    src = _open_capture(args)
    try:
        run = modes.run_mode_a_capture(
            src, args.reference, args.received, args.seconds,
            max_frames=max_frames,
            stop_on_null=args.capture in ("file",),
            sample_every=args.sample_every,
            ramp_hz=args.ramp_hz,
        )
    finally:
        src.release()
    info = bundle.save(args.out, run)
    print(json.dumps(info, indent=2))
    return 0


def cmd_analyse(args) -> int:
    """Pass two: decode a capture bundle.  Nothing here is time-critical."""
    from . import bundle

    run = bundle.load(args.bundle, ref_xy=args.reference, recv_xy=args.received)
    if args.ramp_hz is not None:
        run.ramp_hz = float(args.ramp_hz)
    res = modes.run_mode_a_decode(run, progress=_progress)
    summary = res.summary()
    print(json.dumps(summary, indent=2))
    if args.json:
        modes.json_dump(summary, args.json)
    return 0


def cmd_demo_video(args) -> int:
    from .demo import write_demo_video

    # The clip publishes at one frame per output frame, so the ramp must not be an
    # integer multiple of that rate or every frame shows the same ramp step.
    ramp_hz = args.ramp_hz if args.ramp_hz else _non_aliasing_ramp(args.fps)
    info = write_demo_video(
        args.out, frames=args.frames, delay_ms=args.delay_ms, fps=args.fps,
        quality=args.quality, drop_every=args.drop_every, ramp_hz=ramp_hz,
        recv_drop_every=args.recv_drop_every,
    )
    print(json.dumps(info, indent=2))
    return 0


def _non_aliasing_ramp(fps: float, want_steps_per_frame: float = 4.0) -> float:
    """A ramp rate near ``want_steps_per_frame`` per frame that does not alias.

    Publishing at ``fps`` with a ramp at ``fps * 4`` advances exactly four steps
    -- one whole cycle -- per frame, so every frame in a 60 fps clip shows the
    same ramp step and the ramp carries no information.  Nudging the rate off the
    exact multiple makes each frame land on the next step.
    """
    target = fps * want_steps_per_frame
    return target - fps / 16.0


def main(argv: Optional[List[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.selftest:
        return cmd_selftest(args)
    if not args.command:
        parser.print_help()
        return 2
    args.block_at_arg = _xy(getattr(args, "block_at", "0,0"))
    handler = {
        "sender": cmd_sender,
        "measure": cmd_measure,
        "capture": cmd_capture,
        "analyse": cmd_analyse,
        "host": cmd_host,
        "join": cmd_join,
        "offset": cmd_offset,
        "demo-video": cmd_demo_video,
    }[args.command]
    return handler(args)


if __name__ == "__main__":  # pragma: no cover
    sys.exit(main())
