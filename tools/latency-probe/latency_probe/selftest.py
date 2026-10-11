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
    ramp values that follow the publish instant.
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
                             stop_on_null=True)
    before = run_mode_a_decode(run).summary()
    with tempfile.TemporaryDirectory() as tmp:
        info = bundle.save(os.path.join(tmp, "cap.npz"), run)
        loaded = bundle.load(info["bundle"])
        if len(loaded.frames) != len(run.frames):
            problems.append(f"stored {len(run.frames)} frames, read back "
                            f"{len(loaded.frames)}")
        for i, (a, b) in enumerate(zip(run.frames, loaded.frames)):
            if not np.array_equal(a, b):
                problems.append(f"frame {i} did not survive the round trip")
                break
        if loaded.captured_utc_ms != run.captured_utc_ms:
            problems.append("capture instants did not survive the round trip")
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
                     stop_on_null=True, sample_every=1)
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
    deltas = [s.delta_ms for s in res.samples]
    if not deltas or min(deltas) < 30 or max(deltas) > 34:
        problems.append(f"delta range {min(deltas) if deltas else None}.."
                        f"{max(deltas) if deltas else None} ms, expected 32 ms for a "
                        "two-frame lag at 60 Hz")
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
