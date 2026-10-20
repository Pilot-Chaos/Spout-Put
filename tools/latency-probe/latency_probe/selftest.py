"""``--selftest``: prove the pattern and the decoder on their own.

No OBS, no Spout receiver, no network, no camera.  Every check either passes or
fails loudly; a field that is misread is a failure, not a warning.

The checks are:

1.  encode -> decode round trip over a sweep of counters and ramp phases, with
    every field compared to what was drawn;
2.  ramp phase recovery, including the sub-frame resolution claim;
3.  checksum rejection of a deliberately corrupted block;
4.  drop detection on a deliberately skipped counter;
5.  rejection of a mirrored block;
6.  rejection of a scaled block (the anti-scaling guard);
7.  an in-process end-to-end pass: render, apply a mild lossy transform, decode;
8.  the publisher's loop, which must produce strictly increasing counters and
    ramp values that follow the publish instant;
9.  Mode A's frame accounting, across a partial wrap, a FULL wrap and a repeated
    capture, and a sample that spans midnight UTC;
10. the ramp's step reaching ``delta_ms``;
11. the capture bundle surviving a write and read;
12. the offset handshake correcting a wrong clock, and a result that was not
    measured on this side refusing to produce a one-way figure;
13. the offset handshake's read half refusing a line that never ends, which is
    reachable from 0.0.0.0 by anyone on the network;
14. Mode A's capture pass stopping at its byte budget, and a capture asked for
    no duration and no frame cap refusing instead of looping forever.
"""

from __future__ import annotations

import io
import time
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional, Tuple

import numpy as np

from . import protocol
from .sender import DryRunSink, Publisher, publish_loop

EPOCH_MS = 1_760_000_000_000  # a fixed instant: the selftest is deterministic


@dataclass
class Check:
    name: str
    ok: bool
    detail: str = ""


@dataclass
class Report:
    checks: List[Check] = field(default_factory=list)
    versions: Dict[str, str] = field(default_factory=dict)

    def add(self, name: str, ok: bool, detail: str = "") -> None:
        self.checks.append(Check(name, ok, detail))

    @property
    def ok(self) -> bool:
        return all(c.ok for c in self.checks)

    def render(self, verbose: bool = False) -> str:
        lines = []
        for k, v in sorted(self.versions.items()):
            lines.append(f"  {k}: {v}")
        lines.append("")
        for c in self.checks:
            mark = "PASS" if c.ok else "FAIL"
            lines.append(f"  [{mark}] {c.name}")
            if c.detail and (verbose or not c.ok):
                for ln in c.detail.splitlines():
                    lines.append(f"         {ln}")
        failed = [c for c in self.checks if not c.ok]
        lines.append("")
        lines.append(
            f"  {len(self.checks) - len(failed)}/{len(self.checks)} checks passed"
        )
        return "\n".join(lines)


def _versions() -> Dict[str, str]:
    import platform
    import sys

    out = {
        "python": sys.version.split()[0],
        "platform": platform.platform(),
        "protocol": protocol.PROTOCOL_VERSION,
        "signature_min_hamming": str(protocol.SIG_MIN_DISTANCE),
    }
    try:
        import numpy

        out["numpy"] = numpy.__version__
    except ImportError:  # pragma: no cover
        out["numpy"] = "MISSING"
    try:
        import cv2

        out["opencv"] = cv2.__version__
    except ImportError:  # pragma: no cover
        out["opencv"] = "MISSING (offline decode only)"
    for mod, label in (("SpoutGL", "SpoutGL"), ("wormhole", "magic-wormhole"),
                       ("pygrabber", "pygrabber"), ("dxcam", "dxcam"),
                       ("OpenGL", "PyOpenGL"), ("win32gui", "pywin32")):
        try:
            __import__(mod)
            out[label] = "installed"
        except ImportError:
            out[label] = "MISSING"
    return out


def run_selftest(verbose: bool = False) -> Report:
    rep = Report(versions=_versions())
    _check_roundtrip(rep)
    _check_ramp(rep)
    _check_checksum_rejection(rep)
    _check_drop_detection(rep)
    _check_mirror_rejection(rep)
    _check_scale_rejection(rep)
    _check_lossy_path(rep)
    _check_publisher_loop(rep)
    _check_packed_canvas(rep)
    _check_mode_a_accounting(rep)
    _check_accounting_across_wrap(rep)
    _check_bundle_roundtrip(rep)
    _check_offset_correction(rep)
    _check_offset_refusal(rep)
    _check_full_wrap_span(rep)
    _check_duplicate_captures(rep)
    _check_midnight_rollover(rep)
    _check_delta_uses_the_ms_field(rep)
    _check_handshake_line_cap(rep)
    _check_mode_a_byte_budget(rep)
    _check_frame_budget_guard(rep)
    return rep


# --- individual checks ------------------------------------------------------

def _check_roundtrip(rep: Report) -> None:
    counters = [0, 1, 255, 256, 4095, 32768, 65534, 65535]
    phases = [0, 1, 2, 3]
    bad: List[str] = []
    n = 0
    for counter in counters:
        for phase in phases:
            utc = EPOCH_MS + counter * 4 + phase  # exercise the day/ms split too
            meta = protocol.meta_for(counter, utc, ramp_hz=1000.0)
            meta = protocol.FrameMeta(
                counter=counter, phase=phase, utc_ms=utc, day=meta.day,
                ms_of_day=meta.ms_of_day, loop=meta.loop,
                loop_phase_ms=meta.loop_phase_ms,
            )
            frame = protocol.canonical_frame(meta)
            try:
                got = protocol.decode(frame)
            except protocol.PatternError as exc:
                bad.append(f"counter={counter} phase={phase}: {exc}")
                continue
            n += 1
            if got.counter != counter:
                bad.append(f"counter {got.counter} != {counter}")
            if got.phase != phase:
                bad.append(f"phase {got.phase} != {phase} (counter={counter})")
            if got.utc_ms != utc:
                bad.append(f"utc {got.utc_ms} != {utc}")
            if got.ms_of_day != utc % protocol.MS_MOD:
                bad.append(f"ms_of_day {got.ms_of_day} != {utc % protocol.MS_MOD}")
            if got.day != utc // protocol.MS_MOD:
                bad.append(f"day {got.day} != {utc // protocol.MS_MOD}")
            if got.seconds_bcd != (utc // 1000) % 60:
                bad.append(f"seconds {got.seconds_bcd} != {(utc // 1000) % 60}")
            if not got.mirror_ok:
                bad.append("counter mirror read as false")
            if not got.check_doubled_ok:
                bad.append("checksum copies disagreed")
    rep.add(
        f"round trip: {len(counters)}x{len(phases)} frames, every field == what was drawn",
        not bad and n == len(counters) * len(phases),
        "\n".join(bad[:12]) if bad else f"{n} frames decoded, all fields matched",
    )


def _check_ramp(rep: Report) -> None:
    """A captured frame's ramp value must recover the ramp step that was drawn."""
    bad: List[str] = []
    # Sweep the published instant across a full ramp cycle: 4 steps at 240 Hz is
    # 16.667 ms, i.e. exactly one 60 Hz app frame.
    span_ms = 1000.0 / 240.0 * 4
    for i in range(96):
        t_ms = i * span_ms / 96.0
        utc = EPOCH_MS + int(round(t_ms))
        phase = protocol.phase_for(utc, 240.0)
        meta = protocol.meta_for(7, utc, ramp_hz=240.0)
        frame = protocol.canonical_frame(meta)
        try:
            got = protocol.decode(frame)
        except protocol.PatternError as exc:
            bad.append(f"t={t_ms:.2f}ms: {exc}")
            continue
        if got.phase != phase:
            bad.append(f"t={t_ms:.2f}ms: phase {got.phase} != {phase}")
    # The ramp must visit all four steps across that span, or it carries no
    # sub-frame information at all.
    seen = {protocol.phase_for(EPOCH_MS + int(round(i * span_ms / 96.0)), 240.0)
            for i in range(96)}
    rep.add(
        "ramp phase recovery across a full cycle, all four steps exercised",
        not bad and seen == {0, 1, 2, 3},
        "\n".join(bad[:8]) if bad else
        f"96 instants, phases seen {sorted(seen)}, all recovered",
    )


FIELDS = (
    ("counter low byte", protocol.COUNTER_LO_ROW, 8, protocol.PAY_COL0),
    ("counter high byte", protocol.COUNTER_HI_ROW, 8, protocol.PAY_COL0),
    ("utc ms bits 0-7", protocol.UTC_ROW0, 8, protocol.PAY_COL0),
    ("utc ms bits 8-15", protocol.UTC_ROW1, 8, protocol.PAY_COL0),
    ("utc ms bits 16-23", protocol.UTC_ROW2, 8, protocol.PAY_COL0),
    ("utc ms bits 24-26", protocol.UTC_ROW3, 3, protocol.UTC_HI_COLS[0]),
    ("utc day", protocol.DAY_ROW, 16, protocol.DAY_COLS[0]),
    ("counter mirror", protocol.MIRROR_ROW, 8, protocol.MIRROR_COLS[0]),
    ("checksum", protocol.CHECK_ROW, 8, protocol.CHECK_COLS[0]),
    ("seconds digits", protocol.SEC_ROW, 10, protocol.SEC_COLS[0]),
)


def _flip_cell(img: np.ndarray, col: int, row: int) -> np.ndarray:
    """Invert one whole cell: black to white or the other way."""
    out = img.copy()
    x0, y0 = protocol.cell_origin(col, row)
    out[y0:y0 + protocol.CELL_H, x0:x0 + protocol.CELL_W] = (
        protocol.WHITE - out[y0:y0 + protocol.CELL_H, x0:x0 + protocol.CELL_W]
    )
    return out


def _check_checksum_rejection(rep: Report) -> None:
    """Every single-cell corruption must be either rejected or read unchanged.

    The failure this catches is a corruption that decodes to a *different* value
    and is accepted: the picture looks right, the number is wrong.  A corruption
    that leaves the decoded value untouched is harmless and is counted
    separately, so the check does not demand rejection where it is not needed.
    """
    rejected = 0
    unchanged = 0
    wrong: List[str] = []
    attempted = 0
    for counter in (0, 31337, 65535):
        for phase in (0, 2):
            utc = EPOCH_MS + 12_345 + phase
            m0 = protocol.meta_for(counter, utc, ramp_hz=240.0)
            meta = protocol.FrameMeta(
                counter=counter, phase=phase, utc_ms=utc, day=m0.day,
                ms_of_day=m0.ms_of_day, loop=m0.loop, loop_phase_ms=m0.loop_phase_ms,
            )
            base = protocol.canonical_frame(meta)
            for label, row, n, col0 in FIELDS:
                for bit in range(n):
                    attempted += 1
                    try:
                        got = protocol.decode(_flip_cell(base, col0 + bit, row))
                    except protocol.PatternError:
                        rejected += 1
                        continue
                    if (got.counter, got.phase, got.utc_ms) == (counter, phase, utc):
                        unchanged += 1
                    else:
                        wrong.append(
                            f"{label} cell {bit}: accepted counter={got.counter} "
                            f"phase={got.phase} utc={got.utc_ms} (drawn counter={counter} "
                            f"utc={utc})"
                        )
    rep.add(
        f"every single-cell corruption is rejected or read unchanged "
        f"({attempted} corruptions over {len(FIELDS)} fields)",
        not wrong and rejected > 0,
        "\n".join(wrong[:10]) if wrong else
        f"{rejected} rejected, {unchanged} left the decoded value untouched, "
        f"{len(wrong)} accepted a WRONG value",
    )


def _check_drop_detection(rep: Report) -> None:
    """A skipped counter must be reported as the frames the path lost."""
    detail: List[str] = []
    ok = True
    # A clean sequence: every step is one frame.
    prev = 100
    for nxt in range(101, 140):
        d = protocol.drop_count(prev, nxt)
        if d != 1:
            ok = False
            detail.append(f"clean step {prev}->{nxt} reported {d}, expected 1")
        prev = nxt
    # A deliberately skipped counter: three frames lost.
    d = protocol.drop_count(1000, 1004)
    detail.append(f"skip 1000 -> 1004 reported {d} frames between, i.e. {d - 1} dropped")
    ok = ok and d == 4
    # A duplicate: the capture handed back the same frame.
    d_dup = protocol.drop_count(2000, 2000)
    detail.append(f"duplicate 2000 -> 2000 reported {d_dup}")
    ok = ok and d_dup == 0
    # A wrap.
    d_wrap = protocol.drop_count(65534, 1)
    detail.append(f"wrap 65534 -> 1 reported {d_wrap}")
    ok = ok and d_wrap == 3
    # And the same through the pattern: draw counter 1000, then 1004, and confirm a
    # receiver counting decoded frames sees the gap.
    utc = EPOCH_MS + 5000
    frames = [protocol.canonical_frame(protocol.meta_for(c, utc + c, ramp_hz=240.0))
              for c in (999, 1000, 1004)]
    seen = []
    for f in frames:
        try:
            seen.append(protocol.decode(f).counter)
        except protocol.PatternError as exc:
            ok = False
            detail.append(f"decode failed on the drop sequence: {exc}")
    if seen == [999, 1000, 1004]:
        gaps = [protocol.drop_count(a, b) for a, b in zip(seen, seen[1:])]
        detail.append(f"decoded counters {seen} -> gaps {gaps}")
        ok = ok and gaps == [1, 4]
    else:
        ok = False
        detail.append(f"decoded counters {seen}, expected [999, 1000, 1004]")
    rep.add("drop detector fires on a deliberately skipped counter", ok, "\n".join(detail))


def _check_mirror_rejection(rep: Report) -> None:
    meta = protocol.meta_for(4242, EPOCH_MS + 777, ramp_hz=240.0)
    base = protocol.canonical_frame(meta)
    flipped = base[:, ::-1].copy()
    try:
        got = protocol.decode(flipped)
    except protocol.PatternError as exc:
        rep.add("a mirrored block is rejected, not decoded", True, f"rejected -- {exc}")
        return
    rep.add(
        "a mirrored block is rejected, not decoded",
        False,
        f"accepted a mirror and reported counter={got.counter} utc={got.utc_ms} "
        f"(the true values were counter={meta.counter} utc={meta.utc_ms})",
    )


def _check_scale_rejection(rep: Report) -> None:
    import cv2

    meta = protocol.meta_for(2468, EPOCH_MS + 999, ramp_hz=240.0)
    base = protocol.canonical_frame(meta)
    cases = []
    for factor, label in ((0.5, "half"), (2.0, "double")):
        scaled = cv2.resize(base, None, fx=factor, fy=factor,
                            interpolation=cv2.INTER_LINEAR)
        canvas = np.full((max(scaled.shape[0], protocol.BLOCK_H),
                          max(scaled.shape[1], protocol.BLOCK_W), 3), 128, dtype=np.uint8)
        canvas[:scaled.shape[0], :scaled.shape[1]] = scaled
        try:
            got = protocol.decode(canvas)
        except protocol.PatternError as exc:
            cases.append(f"{label} scale: rejected -- {exc}")
            continue
        cases.append(f"{label} scale: ACCEPTED counter={got.counter} "
                     f"cell={got.cell_px:.2f}px -- the anti-scaling guard did not fire")
    ok = all("rejected" in c for c in cases)
    rep.add("a scaled block is rejected, not decoded", ok, "\n".join(cases))


def _check_lossy_path(rep: Report) -> None:
    """Render, push through a compressible lossy transform, decode.

    The transform is a dynamic-range compression plus JPEG, standing in for what
    the stream does to the picture.  It is deliberately mild: the point of the
    check is that the decode survives a real codec at all, not that it survives
    an arbitrarily hostile one.  The README states the limit.
    """
    import cv2

    bad: List[str] = []
    n = 0
    for i in range(40):
        utc = EPOCH_MS + 20_000 + i * 7
        meta = protocol.meta_for(900 + i, utc, ramp_hz=240.0)
        frame = protocol.canonical_frame(meta)
        compressed = _lossy_transform(frame, quality=60)
        try:
            got = protocol.decode(compressed)
        except protocol.PatternError as exc:
            bad.append(f"i={i} counter={meta.counter}: {exc}")
            continue
        n += 1
        if got.counter != meta.counter or got.phase != meta.phase or got.utc_ms != utc:
            bad.append(f"i={i}: counter {got.counter}/{meta.counter} phase "
                       f"{got.phase}/{meta.phase} utc {got.utc_ms}/{utc}")
    rep.add(
        f"lossy path: {n}/40 frames decoded correctly after range compression + JPEG",
        not bad and n == 40,
        "\n".join(bad[:10]) if bad else
        "40 frames, every field correct after the transform",
    )


def _lossy_transform(frame: np.ndarray, quality: int = 60) -> np.ndarray:
    """What the stream does, in miniature: 4:2:0 chroma, limited range, JPEG."""
    import cv2

    ycrcb = cv2.cvtColor(frame, cv2.COLOR_BGR2YCrCb)
    y = ycrcb[:, :, 0].astype(np.float32)
    y = 16.0 + y * (219.0 / 255.0)          # studio swing, as the encoder tags it
    ycrcb[:, :, 0] = np.clip(y, 0, 255).astype(np.uint8)
    # 4:2:0: halve the chroma planes and back.
    h, w = ycrcb.shape[:2]
    small = cv2.resize(ycrcb, (w // 2, h // 2), interpolation=cv2.INTER_AREA)
    ycrcb = cv2.resize(small, (w, h), interpolation=cv2.INTER_LINEAR)
    ok, buf = cv2.imencode(".jpg", ycrcb, [int(cv2.IMWRITE_JPEG_QUALITY), quality])
    if not ok:
        raise RuntimeError("JPEG encode failed")
    decoded = cv2.imdecode(buf, cv2.IMREAD_COLOR)
    return cv2.cvtColor(decoded, cv2.COLOR_YCrCb2BGR)


def _check_publisher_loop(rep: Report) -> None:
    """The publish loop must count published frames and stamp each real instant."""
    pub = Publisher(fps=200.0, ramp_hz=240.0)
    sink = DryRunSink(verify=False)
    stats = publish_loop(pub, seconds=1.0, sink=sink, counter_start=1000)
    counters = [m.counter for m in stats.frames]
    times = [m.utc_ms for m in stats.frames]
    problems: List[str] = []
    if len(counters) < 50:
        problems.append(f"only {len(counters)} frames published in 1 s at 200 Hz")
    for a, b in zip(counters, counters[1:]):
        if b != (a + 1) % protocol.COUNTER_MOD:
            problems.append(f"counter gap {a} -> {b}")
            break
    for a, b in zip(times, times[1:]):
        if b < a:
            problems.append(f"publish instants went backwards: {a} -> {b}")
            break
    phases = {m.phase for m in stats.frames}
    if len(phases) < 3:
        problems.append(f"the ramp only visited phases {sorted(phases)}; it is not "
                        "tracking the publish instant")
    rep.add(
        f"publisher loop: {len(counters)} frames, strictly increasing counters, "
        f"ramp phases {sorted(phases)}",
        not problems,
        "\n".join(problems) if problems else
        f"rate {stats.summary()['rate_hz']} Hz, late ticks {stats.late_ticks}, "
        f"max counter gap {stats.max_gap_ms} ms",
    )


def _check_packed_canvas(rep: Report) -> None:
    """The published canvas must still decode after the SBS pack and combine.

    The wire format is side-by-side packed alpha: the picture the receiving OBS
    shows is the combined RGBA, so a pattern that the mask half discards is not a
    measurement.  This carries one frame through publish -> pack -> combine and
    decodes the result, and confirms a pattern placed in the mask half is refused
    rather than silently discarded.
    """
    import cv2

    problems: List[str] = []
    details: List[str] = []
    for i in range(8):
        utc = EPOCH_MS + 40_000 + i * 13
        meta = protocol.meta_for(700 + i, utc, ramp_hz=240.0)
        canvas = protocol.publish_canvas(meta)
        combined = protocol.combine_packed(protocol.canvas_mask_of(canvas))
        try:
            got = protocol.decode(combined[:, :, :3])
        except protocol.PatternError as exc:
            problems.append(f"i={i}: {exc}")
            continue
        if (got.counter, got.phase, got.utc_ms) != (meta.counter, meta.phase, utc):
            problems.append(
                f"i={i}: counter {got.counter}/{meta.counter} phase "
                f"{got.phase}/{meta.phase} utc {got.utc_ms}/{utc}"
            )
    details.append(f"{8 - len(problems)}/8 frames decoded after pack + combine")
    alpha = protocol.publish_canvas(protocol.meta_for(1, EPOCH_MS, 240.0))[:, :, 3]
    if alpha.max() != 255 or alpha.min() != 0:
        problems.append(f"canvas alpha range is {alpha.min()}..{alpha.max()}, expected "
                        "0 outside the block and 255 inside it")
    try:
        protocol.publish_canvas(protocol.meta_for(1, EPOCH_MS, 240.0), at=(960, 0))
        problems.append("a block placed in the mask half was accepted; the combine "
                        "would discard it")
    except ValueError:
        details.append("a block placed in the mask half is refused")
    rep.add(
        "published canvas survives the SBS pack and combine",
        not problems,
        "\n".join(problems) if problems else "; ".join(details),
    )


def _check_bundle_roundtrip(rep: Report) -> None:
    """A capture bundle must survive being written and read back.

    The two-pass flow exists so the capture loop never waits on the decoder.  If
    a bundle lost its frames, order or capture instants, the second pass would
    silently measure the wrong thing -- so this writes one to a temporary file and
    compares what comes back.
    """
    import os
    import tempfile

    from . import bundle
    from .capture import SyntheticSource
    from .modes import run_mode_a_capture, run_mode_a_decode

    problems: List[str] = []
    frames = []
    for i in range(6):
        utc = EPOCH_MS + 60_000 + i * 16
        frame = np.full((540, 1920, 3), 128, dtype=np.uint8)
        frame[0:540, 0:960] = protocol.canonical_frame(
            protocol.meta_for(i, utc, ramp_hz=230.0))
        if i >= 2:
            frame[0:540, 960:1920] = protocol.canonical_frame(
                protocol.meta_for(i - 2, utc - 32, ramp_hz=230.0))
        frames.append(frame)
    run = run_mode_a_capture(SyntheticSource(frames), (0, 0), (960, 0), 0.0,
                             stop_on_null=True, ramp_hz=230.0)
    before = run_mode_a_decode(run).summary()
    with tempfile.TemporaryDirectory() as tmp:
        info = bundle.save(os.path.join(tmp, "cap.npz"), run)
        loaded = bundle.load(info["bundle"])
        if len(loaded.frames) != len(run.frames):
            problems.append(f"stored {len(run.frames)} frames, read back "
                            f"{len(loaded.frames)}")
        if loaded.ramp_hz != run.ramp_hz:
            problems.append(f"the publisher's ramp rate did not survive the round "
                            f"trip: {run.ramp_hz} -> {loaded.ramp_hz}")
        for i, (a, b) in enumerate(zip(run.frames, loaded.frames)):
            if not np.array_equal(a, b):
                problems.append(f"frame {i} did not survive the round trip")
                break
        if loaded.captured_utc_ms != run.captured_utc_ms:
            problems.append("capture instants did not survive the round trip")
        if loaded.stop_reason != run.stop_reason:
            problems.append(
                f"why the capture ended did not survive the round trip: "
                f"{run.stop_reason!r} -> {loaded.stop_reason!r}. A truncated capture "
                "reopened later would claim the full duration ran"
            )
        after = run_mode_a_decode(loaded).summary()
        for key in ("n", "rejected"):
            if after.get(key) != before.get(key):
                problems.append(f"{key} differs after a round trip: "
                                f"{before.get(key)} -> {after.get(key)}")
        if (before.get("delta_ms") or {}).get("p50") != (after.get("delta_ms") or {}).get("p50"):
            problems.append(
                f"delta p50 differs after a round trip: "
                f"{(before.get('delta_ms') or {}).get('p50')} -> "
                f"{(after.get('delta_ms') or {}).get('p50')}"
            )
    rep.add(
        "capture bundle survives being written and read back",
        not problems,
        "\n".join(problems) if problems else
        f"{len(run.frames)} frames, identical pixels, identical instants, "
        f"identical result (n={before.get('n')}, p50="
        f"{(before.get('delta_ms') or {}).get('p50')} ms)",
    )


def _check_offset_correction(rep: Report) -> None:
    """A partner clock 100 ms off must still yield the correct latency.

    This is the acceptance test that proves the handshake CORRECTS the offset
    rather than hiding it, and it is the one that catches a sign error: with the
    offset applied the wrong way round, a 100 ms offset produces a figure 200 ms
    away from the truth, which still looks like a plausible latency.
    """
    from .clock import TimeSample, measure_offset
    from .modes import run_mode_c

    problems: List[str] = []
    details: List[str] = []
    OFF = 0.100          # the partner's clock reads 100 ms fast
    FWD, BACK, EPT = 0.010, 0.030, 0.0002
    t1 = 1000.0
    # t2/t3 are the PARTNER's clock; t1/t4 are the host's.  The receive instant is
    # computed from the host clock, not by adding to t3.
    samples = [
        TimeSample(t1=t1 + i * 0.05,
                   t2=t1 + i * 0.05 + FWD + OFF,
                   t3=t1 + i * 0.05 + FWD + EPT + OFF,
                   t4=t1 + i * 0.05 + FWD + EPT + BACK)
        for i in range(9)
    ]
    pool = list(samples)
    result = measure_offset(lambda: pool.pop(0), n=9, min_gap_s=0)
    details.append(
        f"handshake on a 10/30 ms asymmetric path with a +100 ms clock: offset "
        f"{result.offset_s * 1000:+.3f} ms, rtt {result.rtt_s * 1000:.3f} ms, "
        f"uncertainty +-{result.uncertainty_s * 1000:.3f} ms"
    )
    if abs(result.offset_s - OFF) > 0.011:      # half the 20 ms asymmetry
        problems.append(
            f"offset estimate {result.offset_s * 1000:+.3f} ms is further than half "
            f"the path asymmetry (10 ms) from the true {OFF * 1000:+.1f} ms"
        )
    one_way, label = result.one_way_from(t1, t1 + FWD + OFF)
    details.append(f"one-way from the corrected pair: {one_way * 1000:.3f} ms "
                   f"(true {FWD * 1000:.3f}); {label}")
    if abs(one_way - FWD) > 0.011:
        problems.append(
            f"one-way figure {one_way * 1000:.3f} ms differs from the true "
            f"{FWD * 1000:.3f} ms by more than half the path asymmetry"
        )

    # The same correction, through Mode C.  The frames are frozen at one instant,
    # so their age grows as the loop runs: what this asserts is that every reading
    # sits within a narrow band above the true delay.  A sign error would put the
    # whole band ~200 ms out, which no amount of growth explains.
    host_now = time.time()
    true_delay_ms = 1000.0
    frames = []
    for i in range(6):
        partner_utc = int(round((host_now - true_delay_ms / 1000.0 + OFF) * 1000))
        base = protocol.meta_for(i, EPOCH_MS, ramp_hz=240.0)
        meta = protocol.FrameMeta(
            counter=i, phase=base.phase, utc_ms=partner_utc,
            day=partner_utc // protocol.MS_MOD,
            ms_of_day=partner_utc % protocol.MS_MOD,
            loop=base.loop, loop_phase_ms=base.loop_phase_ms,
        )
        frames.append(protocol.canonical_frame(meta))
    from .capture import SyntheticSource
    # A positive duration: Mode C loops until the duration expires, so 0.0 would
    # measure nothing.
    mode_c = run_mode_c(SyntheticSource(frames), (0, 0), 0.5, result)
    if mode_c.latency_ms:
        low, high = min(mode_c.latency_ms), max(mode_c.latency_ms)
        details.append(
            f"Mode C through the same offset: {len(mode_c.latency_ms)} readings in "
            f"{low:.1f}..{high:.1f} ms against a true {true_delay_ms:.0f} ms plus the "
            "loop's own elapsed time"
        )
        if low < true_delay_ms - 20.0:
            problems.append(
                f"Mode C reported {low:.1f} ms, below the true {true_delay_ms:.0f} ms: "
                "the offset is not being applied correctly"
            )
        if high > true_delay_ms + 600.0:
            problems.append(
                f"Mode C reported up to {high:.1f} ms against a true "
                f"{true_delay_ms:.0f} ms: too far out to be the loop's growth"
            )
    else:
        problems.append("Mode C decoded no frames, so the correction is unproven")

    rep.add(
        "the offset handshake corrects a deliberately wrong clock",
        not problems,
        "\n".join(problems) if problems else "; ".join(details),
    )


def _check_mode_a_accounting(rep: Report) -> None:
    """A genuinely dropped frame must be counted, through the whole Mode A path.

    The two halves are rendered into one composite frame exactly as the OBS scene
    arranges them, the reference half carrying a *contiguous* counter and the
    received half skipping one -- so the received path really did lose a frame --
    and the runner is driven off an in-memory source.  No camera, no OBS, no
    network.
    """
    from .capture import SyntheticSource
    from .modes import run_mode_a

    ref_xy, recv_xy = (0, 0), (960, 0)
    frames = []
    n = 12
    drop_at = 6
    for i in range(n):
        utc = EPOCH_MS + i * 16
        ref_meta = protocol.meta_for(i, utc, ramp_hz=230.0)
        # The received half lags two publishes and never shows publish 4: the
        # interval between its samples widens there.
        idx = i - 2 - (1 if i - 2 >= drop_at else 0)
        frame = np.full((540, 1920, 3), 128, dtype=np.uint8)
        frame[0:540, 0:960] = protocol.canonical_frame(ref_meta)
        if i - 2 >= 0:
            recv_meta = protocol.meta_for(idx, utc - 32, ramp_hz=230.0)
            frame[0:540, 960:1920] = protocol.canonical_frame(recv_meta)
        frames.append(frame)

    res = run_mode_a(SyntheticSource(frames), ref_xy, recv_xy, 0.0,
                     stop_on_null=True, sample_every=1, ramp_hz=230.0)
    summary = res.summary()
    got = summary.get("frame_accounting", {})
    problems: List[str] = []
    if summary.get("n", 0) < n - 3:
        problems.append(f"only {summary.get('n')} of {n} frames decoded: "
                        f"{summary.get('reject_reasons')}")
    if got.get("dropped_total") != 1:
        problems.append(f"dropped_total reported {got.get('dropped_total')}, expected 1 "
                        f"(reference span {got.get('reference_span')}, received span "
                        f"{got.get('received_span')})")
    # The two halves are 32 ms apart, and delta_ms is the UTC field's difference, so
    # the figure is exact rather than merely within a ramp step of it.
    deltas = [s.delta_ms for s in res.samples]
    worst = max((abs(d - 32.0) for d in deltas), default=None)
    if not deltas or worst > 1e-9:
        problems.append(f"delta range {min(deltas) if deltas else None}.."
                        f"{max(deltas) if deltas else None} ms, expected exactly 32 ms")
    rep.add(
        "Mode A accounting: a lost frame is counted and the delta is recovered",
        not problems,
        "\n".join(problems) if problems else
        f"{summary['n']} samples, delta p50 {summary['delta_ms']['p50']} ms, "
        f"dropped_total {got.get('dropped_total')}, "
        f"reference span {got.get('reference_span')} vs received "
        f"{got.get('received_span')}",
    )


def _check_accounting_across_wrap(rep: Report) -> None:
    """The frame accounting must survive the 16-bit counter wrapping.

    ``reference_span - received_span`` is computed from a modular difference at
    each end, so it is not obviously safe across a wrap: if one counter has
    wrapped and the other has not, the two partial spans are measured on
    different arcs.  This drives the counter over the boundary with a known number
    of lost frames and checks the reported total.
    """
    from .capture import SyntheticSource
    from .modes import run_mode_a_decode, run_mode_a_capture

    problems: List[str] = []
    details: List[str] = []
    for start in (65530, 0, 65500):
        frames = []
        intended = 0
        for i in range(20):
            ref = (start + i) % protocol.COUNTER_MOD
            if i >= 6 and i % 4 == 0:
                intended += 1
            recv = (start + i - 2 - intended) % protocol.COUNTER_MOD
            utc = EPOCH_MS + 100_000 + i * 16
            ref_meta = protocol.meta_for(ref, utc, ramp_hz=230.0)
            recv_meta = protocol.meta_for(recv, utc - 32, ramp_hz=230.0)
            frame = np.full((540, 1920, 3), 128, dtype=np.uint8)
            frame[0:540, 0:960] = protocol.canonical_frame(ref_meta)
            frame[0:540, 960:1920] = protocol.canonical_frame(recv_meta)
            frames.append(frame)
        run = run_mode_a_capture(SyntheticSource(frames), (0, 0), (960, 0), 0.0,
                                 stop_on_null=True)
        got = run_mode_a_decode(run).summary().get("frame_accounting", {})
        details.append(
            f"start {start}: {got.get('dropped_total')} reported for {intended} "
            f"lost (reference span {got.get('reference_span')}, received "
            f"{got.get('received_span')})"
        )
        if got.get("dropped_total") != intended:
            problems.append(
                f"start {start}: reported {got.get('dropped_total')} lost frames, "
                f"expected {intended}"
            )
    rep.add(
        "frame accounting survives a 16-bit counter wrap",
        not problems,
        "\n".join(problems) if problems else "; ".join(details),
    )


def _two_up(ref_meta: protocol.FrameMeta, recv_meta: protocol.FrameMeta,
            w: int = 1920, h: int = 540) -> np.ndarray:
    """The OBS scene in miniature: reference block left, received block right."""
    frame = np.full((h, w, 3), 128, dtype=np.uint8)
    frame[0:protocol.BLOCK_H, 0:protocol.BLOCK_W] = protocol.canonical_frame(ref_meta)
    frame[0:protocol.BLOCK_H, 960:960 + protocol.BLOCK_W] = protocol.canonical_frame(recv_meta)
    return frame


def _check_offset_refusal(rep: Report) -> None:
    """A result that carries no measured offset must not yield a one-way figure.

    ``run_offset_client`` is the ANSWERING side: the host owns the measurement
    (``coord.serve_offset_handshake`` -> ``measure_offset``), so a partner-side
    result is ``offset_s=0.0`` with no samples.  A latency computed from it has no
    correction at all and still looks like a plausible number, which is the
    failure mode ``clock``'s own docstring forbids: a one-way figure is never
    produced without its offset, its method and its uncertainty.
    """
    from .capture import SyntheticSource
    from .clock import OffsetError, OffsetResult, TimeSample, measure_offset
    from .modes import run_mode_c

    problems: List[str] = []
    details: List[str] = []

    cases = [
        ("a result with no samples", dict(
            offset_s=0.0, method="direct TCP", rtt_s=0.0, jitter_s=0.0, n=0,
            samples=[])),
        ("the partner's answering side", dict(
            offset_s=0.0, method="direct TCP (client side)", rtt_s=0.0,
            jitter_s=0.0, n=5, samples=[], role="partner")),
    ]
    built: List[Tuple[str, object]] = []
    for label, kw in cases:
        try:
            built.append((label, OffsetResult(**kw)))
        except TypeError as exc:
            problems.append(f"{label}: the result cannot even carry the marker that "
                            f"says it holds no measurement: {exc}")
    for label, result in built:
        try:
            got, _label = result.one_way_from(1000.0, 1000.0)  # type: ignore[union-attr]
        except OffsetError as exc:
            details.append(f"{label}: refused -- {exc}")
        else:
            problems.append(
                f"{label}: one_way_from() returned {got * 1000:.3f} ms from a result "
                "that carries no measured offset"
            )

    # The refusal must not be so broad that a real measurement cannot be used.
    t1 = 1000.0
    pool = [
        TimeSample(t1=t1 + i * 0.05, t2=t1 + i * 0.05 + 0.010,
                   t3=t1 + i * 0.05 + 0.0102, t4=t1 + i * 0.05 + 0.040)
        for i in range(3)
    ]
    measured = measure_offset(lambda: pool.pop(0), n=3, min_gap_s=0)
    try:
        one_way, label = measured.one_way_from(t1, t1 + 0.010)
    except OffsetError as exc:
        problems.append(f"a measured offset was refused too: {exc}")
    else:
        details.append(f"a measured offset still yields {one_way * 1000:.3f} ms "
                       f"({label.splitlines()[0][:60]}...)")

    # The same refusal through Mode C, which is where a partner would meet it.
    frames = [protocol.canonical_frame(protocol.meta_for(i, EPOCH_MS, 240.0))
              for i in range(3)]
    if built:
        try:
            run_mode_c(SyntheticSource(frames), (0, 0), 0.2, built[0][1])  # type: ignore[arg-type]
        except OffsetError as exc:
            details.append(f"mode C: refused -- {exc}")
        else:
            problems.append(
                "mode C produced a one-way figure from a partner-side offset: no "
                "correction, and no complaint"
            )

    rep.add(
        "an offset that was not measured here cannot produce a one-way figure",
        not problems,
        "\n".join(problems) if problems else "; ".join(details),
    )


def _check_full_wrap_span(rep: Report) -> None:
    """A run long enough to wrap the counter completely must still count its losses.

    The span used to be one modular difference, ``drop_count(first, last)``, so a
    run longer than 65,536 published frames had a whole wrap cancel: the counter
    came back to where it started and the reported loss was zero.  The span is the
    SUM of the per-step differences instead, which cannot cancel.
    """
    from .modes import ModeAResult, Sample

    def mk(ref: int, recv: int) -> Sample:
        return Sample(index=0, delta_ms=0.0, counter_ref=ref, counter_recv=recv,
                      gap_frames=0, phase_ref=0, phase_recv=0, margin=0.0,
                      utc_ref_ms=0, utc_recv_ms=0)

    # The reference counter goes all the way round once; the received half lost 68
    # frames in the first half of the run and 68 in the second.
    res = ModeAResult(samples=[mk(0, 0), mk(32768, 32700), mk(0, 65400)])
    problems: List[str] = []
    if res.reference_span() != 65536:
        problems.append(f"reference_span reported {res.reference_span()}, expected "
                        "65536 (a full wrap) from counters 0 -> 32768 -> 0")
    if res.received_span() != 65400:
        problems.append(f"received_span reported {res.received_span()}, expected 65400")
    if res.counter_drops() != 136:
        problems.append(f"counter_drops reported {res.counter_drops()}, expected 136 "
                        "lost frames")
    rep.add(
        "frame accounting survives a FULL 16-bit counter wrap",
        not problems,
        "\n".join(problems) if problems else
        "reference span 65536, received span 65400, 136 drops reported",
    )


def _check_duplicate_captures(rep: Report) -> None:
    """A repeated capture is not a new measurement.

    A source that hands back the same picture twice produces a sample whose
    reference and received counters are both unchanged.  Counting it adds a
    measurement that was never taken, drags the percentiles and inflates the
    duplicate rate, so it is filtered out and counted on its own.
    """
    from .capture import SyntheticSource
    from .modes import run_mode_a

    distinct = []
    for i in range(1, 7):
        ref_utc = EPOCH_MS + 200_000 + i * 17
        distinct.append(_two_up(protocol.meta_for(i, ref_utc, 240.0),
                                protocol.meta_for(i - 1, ref_utc - 33, 240.0)))
    repeated = [distinct[0], distinct[0], distinct[1], distinct[2], distinct[2],
                distinct[2], distinct[3], distinct[4], distinct[4], distinct[5]]
    with_repeats = run_mode_a(SyntheticSource(repeated), (0, 0), (960, 0), 0.0,
                              stop_on_null=True).summary()
    clean = run_mode_a(SyntheticSource(distinct), (0, 0), (960, 0), 0.0,
                       stop_on_null=True).summary()
    problems: List[str] = []
    if clean.get("n") != 6:
        problems.append(f"the six distinct frames decoded to n={clean.get('n')}: "
                        f"{clean.get('reject_reasons')}")
    if with_repeats.get("n") != clean.get("n"):
        problems.append(
            f"n is {with_repeats.get('n')} when repeats were captured and "
            f"{clean.get('n')} without them: a repeated capture entered the samples"
        )
    if with_repeats.get("delta_ms") != clean.get("delta_ms"):
        problems.append("the delta statistics changed when repeats were captured: "
                        f"{with_repeats.get('delta_ms')} vs {clean.get('delta_ms')}")
    if with_repeats.get("duplicate_captures") != len(repeated) - len(distinct):
        problems.append(
            f"duplicate_captures reported {with_repeats.get('duplicate_captures')}, "
            f"expected {len(repeated) - len(distinct)}"
        )
    rep.add(
        "a repeated capture is counted separately, not used as a sample",
        not problems,
        "\n".join(problems) if problems else
        f"{len(repeated)} stored frames -> {clean.get('n')} samples, "
        f"{with_repeats.get('duplicate_captures')} repeated captures counted, "
        f"delta p50 {with_repeats.get('delta_ms', {}).get('p50')} ms either way",
    )


def _check_midnight_rollover(rep: Report) -> None:
    """A sample whose two instants straddle midnight UTC is valid.

    ``ref.day != recv.day`` refused every such frame, so a run across midnight
    silently dropped frames instead of measuring them.  The UTC fields carry the
    day, so the interval across midnight is a subtraction, not a rejection.
    """
    from .capture import SyntheticSource
    from .modes import run_mode_a

    day_ms = protocol.MS_MOD
    midnight = (EPOCH_MS // day_ms) * day_ms
    ramp = 240.0
    frames = []
    for i in range(6):
        # Both instants move back 5 ms per frame and stay 33 ms apart, so every
        # one of them crosses midnight: the received half before, the reference
        # half after.
        recv_utc = midnight - 5 - i * 5
        frames.append(_two_up(protocol.meta_for(i + 1, recv_utc + 33, ramp),
                              protocol.meta_for(i, recv_utc, ramp)))
    res = run_mode_a(SyntheticSource(frames), (0, 0), (960, 0), 0.0,
                     stop_on_null=True)
    summary = res.summary()
    problems: List[str] = []
    if summary.get("n") != len(frames):
        problems.append(
            f"{summary.get('n')} of {len(frames)} midnight-spanning frames were "
            f"measured (rejections: {summary.get('reject_reasons')})"
        )
    deltas = res.deltas()
    step = 1000.0 / ramp
    for d in deltas:
        if abs(d - 33.0) > step:
            problems.append(f"a midnight-spanning sample reported {d:.3f} ms against a "
                            f"true 33 ms (more than one {step:.3f} ms ramp step out)")
            break
    # The rollover must not swallow a genuine day-sized gap: the received instant
    # here is early on the PREVIOUS day and the reference is late on this one, so
    # the two are ~24.000 h apart and the sample is not a latency.
    stale = run_mode_a(
        SyntheticSource([_two_up(
            protocol.meta_for(1, midnight + 50_000, ramp),
            protocol.meta_for(0, midnight - day_ms + 10_000, ramp))]),
        (0, 0), (960, 0), 0.0, stop_on_null=True).summary()
    if stale.get("n") or "utc day mismatch" not in (stale.get("reject_reasons") or {}):
        problems.append(
            f"a reference late on one day against a received instant early on the "
            f"previous day was accepted: n={stale.get('n')}, "
            f"rejections={stale.get('reject_reasons')}"
        )
    rep.add(
        "a sample that spans midnight UTC is measured, not dropped",
        not problems,
        "\n".join(problems) if problems else
        f"{summary.get('n')} midnight-spanning samples, deltas "
        f"{[round(d, 3) for d in deltas]} ms against a true 33 ms; a ~24 h same-order "
        "gap is still refused",
    )


def _check_delta_uses_the_ms_field(rep: Report) -> None:
    """``delta_ms`` is the UTC field's difference, and the ramp is not folded in.

    A ramp step is ``1000 / ramp_hz`` ms - 4.233 ms at the demo's 236.25 Hz - which
    is coarser than the 1 ms the UTC field carries, so folding the phase in replaces
    a finer grid with a coarser one and quantises every figure onto it.  Measured on
    the 33.3 ms demo clip: folded p50 33.862 with a spread of 8.466 ms, against p50
    33.0 with a spread of 1.0 ms unfolded, the latter being exactly the clip's own
    per-frame integer difference.

    The phase is still decoded and still reported; it is a sampling-phase diagnostic,
    not a sub-millisecond clock.  This check fails on a tree that folds it back in.
    """
    from .capture import SyntheticSource
    from .modes import run_mode_a

    ramp = 236.25
    problems: List[str] = []
    details: List[str] = []

    ms = 1000.0 / 60.0
    frames = []
    for i in range(2, 40):
        frames.append(_two_up(
            protocol.meta_for(i, EPOCH_MS + int(round(i * ms)), ramp),
            protocol.meta_for(i - 2, EPOCH_MS + int(round((i - 2) * ms)), ramp)))
    res = run_mode_a(SyntheticSource(frames), (0, 0), (960, 0), 0.0,
                     stop_on_null=True, ramp_hz=ramp)
    deltas = [s.delta_ms for s in res.samples]
    if not deltas:
        problems.append(f"the clip decoded nothing: {res.summary()}")
    else:
        # Each sample is the difference of two decoded millisecond fields, so it is
        # a whole number of milliseconds.  A folded figure is not: it lands on the
        # 4.233 ms ramp grid instead, which is the regression this guards.
        off_grid = [d for d in deltas if abs(d - round(d)) > 1e-9]
        if off_grid:
            problems.append(
                f"{len(off_grid)} of {len(deltas)} deltas are not whole milliseconds "
                f"(e.g. {off_grid[0]!r}): the ramp phase is being folded into delta_ms, "
                "which quantises it onto a grid coarser than the field it replaces")
        spread = max(deltas) - min(deltas)
        details.append(f"n={len(deltas)} min={min(deltas)} "
                       f"p50={sorted(deltas)[len(deltas) // 2]} max={max(deltas)} "
                       f"spread={spread}")
        if spread > 1.0 + 1e-9:
            problems.append(f"spread {spread} ms over a clip whose own field difference "
                            "varies by at most 1 ms: the delta is being quantised")
        phases = {s.phase_ref for s in res.samples} | {s.phase_recv for s in res.samples}
        if not phases <= {0, 1, 2, 3}:
            problems.append(f"the ramp phase is not being decoded per half: {sorted(phases)}")
        else:
            details.append(f"phases still decoded: {sorted(phases)}")

    rep.add(
        "delta_ms is the UTC field's difference, the ramp is a diagnostic",
        not problems,
        "\n".join(problems) if problems else "; ".join(details),
    )




def _check_handshake_line_cap(rep: Report) -> None:
    """A handshake line that never ends must be refused, not buffered forever.

    ``coord._read_line`` is the read half of the offset handshake, and the host
    binds that socket to ``0.0.0.0`` by default: anyone who can reach the port can
    send bytes with no newline in them.  Without a cap the accumulated buffer grows
    until the process is killed, which is a denial of service on the host running
    the measurement.  The socket is faked here so the check needs no network.
    """
    from .coord import CoordError, _read_line

    class _Drip:
        """A socket that keeps handing back one chunk and never a newline."""

        def __init__(self, chunk: bytes) -> None:
            self.chunk = chunk
            self.calls = 0

        def recv(self, n: int) -> bytes:
            self.calls += 1
            if self.calls > 2000:      # ~8 MB: far past any legitimate line
                raise AssertionError(
                    f"_read_line read {self.calls} chunks with no newline and never "
                    "refused: there is no length cap on the handshake line"
                )
            return self.chunk

    problems: List[str] = []
    sock = _Drip(b"x" * 4096)
    try:
        _read_line(sock, bytearray())
        problems.append("a handshake line with no newline in it was accepted")
    except CoordError as exc:
        text = str(exc)
        if "exceeds 64 KB" not in text:
            problems.append(f"refused with the wrong reason: {text}")
        else:
            detail = f"refused after {sock.calls} x 4096-byte chunks: {text}"
    except AssertionError as exc:
        problems.append(str(exc))
    rep.add(
        "a handshake line longer than 64 KB is refused, not buffered forever",
        not problems,
        "\n".join(problems) if problems else detail,
    )


def _check_mode_a_byte_budget(rep: Report) -> None:
    """Mode A's capture pass must stop at a byte budget, not only at a duration.

    ``capture.capture_frames`` has had a ``max_bytes`` cap; ``run_mode_a_capture``
    appends every frame with no accounting at all, so a long or zero-duration
    capture grows until the machine runs out of memory.  The budget is checked
    after each stored frame, exactly as the other pass does it.
    """
    from .capture import SyntheticSource
    from .modes import run_mode_a_capture

    problems: List[str] = []
    details: List[str] = []
    frames = [np.zeros((540, 1920, 3), dtype=np.uint8) for _ in range(6)]
    frame_bytes = int(frames[0].nbytes)
    budget = frame_bytes * 3
    run = None
    try:
        run = run_mode_a_capture(SyntheticSource(frames), (0, 0), (960, 0), 0.0,
                                 stop_on_null=False, max_bytes=budget)
    except TypeError as exc:
        problems.append(f"run_mode_a_capture has no byte budget: {exc}")
    if run is not None:
        details.append(f"budget {budget} bytes over 6 frames of {frame_bytes} bytes; "
                       f"{len(run.frames)} stored, bytes_held {run.bytes_held}")
        if len(run.frames) != 3:
            problems.append(f"stored {len(run.frames)} frames against a budget of 3 "
                            f"frames' bytes: the pass ignored max_bytes")
        if run.bytes_held != budget:
            problems.append(f"bytes_held is {run.bytes_held}, not the {budget} the "
                            "stored frames actually cost")
        if not run.truncated:
            problems.append("the run does not say it was truncated by the byte budget")
        elif "byte" not in run.stop_reason:
            problems.append(f"stop_reason {run.stop_reason!r} does not name the byte "
                            "budget as the reason the capture ended")
    rep.add(
        "Mode A's capture pass stops at its byte budget",
        not problems,
        "\n".join(problems) if problems else "; ".join(details),
    )


def _check_frame_budget_guard(rep: Report) -> None:
    """``--seconds 0 --max-frames 0`` must refuse, not capture forever.

    The CLI turns ``--max-frames 0`` into ``None`` and a zero duration is falsy in
    the capture loops, so that pair leaves ``while True:`` with no exit at all.  The
    guard has to fire before a capture source is opened: opening a camera to then
    loop on it forever is the failure this refuses.
    """
    from unittest import mock

    from . import cli

    def _must_not_open(args):
        raise AssertionError(
            "the capture source was opened before the frame budget was checked: "
            "--seconds 0 --max-frames 0 has no stopping condition"
        )

    problems: List[str] = []
    details: List[str] = []
    for argv, name in ((["capture", "--out", "unused.npz"], "capture"),
                       (["measure"], "measure")):
        try:
            with mock.patch.object(cli, "_open_capture", _must_not_open):
                cli.main(argv + ["--seconds", "0", "--max-frames", "0"])
            problems.append(f"{name}: --seconds 0 --max-frames 0 was accepted")
        except SystemExit as exc:
            text = str(exc)
            if "--max-frames" not in text:
                problems.append(f"{name}: refused, but for another reason: {text}")
            else:
                details.append(f"{name}: {text}")
        except AssertionError as exc:
            problems.append(f"{name}: {exc}")
        except Exception as exc:  # noqa: BLE001 - any other failure is a failure
            problems.append(f"{name}: {type(exc).__name__}: {exc}")
    rep.add(
        "--seconds 0 --max-frames 0 refuses instead of capturing forever",
        not problems,
        "\n".join(problems) if problems else "; ".join(details),
    )
