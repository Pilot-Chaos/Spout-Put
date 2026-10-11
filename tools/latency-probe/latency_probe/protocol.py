"""Wire format for the glass-to-glass latency probe pattern.

Every published frame carries three values, all derived from the instant the
frame was actually published -- not a planned instant, so publisher jitter shows
up in the data:

1. **UTC wall clock**, seconds and milliseconds.  Carried twice: as human-readable
   digits on the block, and as bits in the grid (milliseconds-of-day, plus the
   UTC day number so the value is unambiguous years from now).
2. **A monotonic frame counter** (16-bit), with a fixed anti-symmetry partner.
   This is the local measurement and the drop detector, and it is immune to clock
   steps.
3. **A phase ramp**: 4 luma steps that advance every published frame wherever the
   sender can publish faster than the app samples.  Stepping the ramp more than
   once per app frame is what gives sub-frame resolution -- a captured frame's ramp
   value says which part of the 16.7 ms window the sample landed in.

Machine-readable cells are LUMA ONLY.  The picture runs
Spout BGRA -> SBS pack -> NV12 4:2:0 -> H.264 at 12 Mbps, roughly 0.04 bits per
pixel with an inconsistent colour triple, so saturated chroma does not survive
reliably.  Colour is for the coarse loop marker a human reads, nothing else.

Provenance constraint (see the Addendum in the brief, and ``publish_canvas``
below): the picture that reaches a viewer has been through the side-by-side
packed-alpha wire format and back, so the pattern lives in the COLOUR (left) half
of a 1920x1080 base frame, at full alpha, entirely inside the region a crop to
that half survives.  A pattern in the mask half, or one straddling the split, is
not a picture at all after the combine.

Grid: 32 columns x 18 rows of cells over the 960x540 block.

    rows  0..4      payload region 1 (between the top corner-head pair)
    rows  5..9      payload region 2 (between an interior marker pair)
    rows 10..12     payload region 3
    rows 13..17     payload region 4 (between the bottom corner-head pair)

    col  0..4       corner head, top-left  / interior head / bottom-left
    col  5..26      payload columns
    col 27..31      corner head, top-right / interior head / bottom-right

Payload rows:

    row 0   colour loop marker (human)
    row 1   calibration checkerboard
    row 2   frame counter, low byte
    row 3   frame counter, high byte
    row 4   phase ramp, 4 luma steps
    row 5   UTC milliseconds-of-day, bits 0..7
    row 6   UTC milliseconds-of-day, bits 8..15
    row 7   UTC milliseconds-of-day, bits 16..23
    row 8   UTC milliseconds-of-day, bits 24..26, then the checksum
    row 9   UTC day number since epoch, 12 bits
    row 10  counter high byte inverted (anti-symmetry partner)
    row 11  checksum, duplicated over two column groups, with a divider
    row 12  UTC human-readable digits: seconds within the minute, BCD
"""

from __future__ import annotations

import itertools
import math
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

import numpy as np

PROTOCOL_VERSION = "latency-probe/1"

# --- geometry ---------------------------------------------------------------

GRID_COLS = 32
GRID_ROWS = 18
BLOCK_W = 960
BLOCK_H = 540
CELL_W = BLOCK_W // GRID_COLS  # 30
CELL_H = BLOCK_H // GRID_ROWS  # 30

CORNER_SPAN = 5  # cells per side of every registration mark

HEAD_TL = (0, 0)
HEAD_TR = (0, GRID_COLS - 5)
HEAD_ML = (5, 0)                 # interior pair, splits payload rows 5..9 from 10..12
HEAD_MR = (5, GRID_COLS - 5)
HEAD_BL = (13, 0)
HEAD_BR = (13, GRID_COLS - 5)

HEAD_SLOTS = (HEAD_TL, HEAD_TR, HEAD_ML, HEAD_MR, HEAD_BL, HEAD_BR)

PAY_COL0 = 5
PAY_COL1 = 27  # exclusive
PAY_N = PAY_COL1 - PAY_COL0  # 22

SATURATED = 255
FLOOR = 0

# --- luma levels ------------------------------------------------------------

BLACK = 0
WHITE = 255
# Four monotone steps.  0/85/170/255 are only 2 bits apart at 8-bit precision,
# which is thin for 12 Mbps H.264, so the ramp spends the same 4 values but the
# decision is a rank fit against the known level set rather than a fixed
# threshold.
RAMP_LEVELS = (0, 72, 152, 255)

COLOUR_LOOP = 16

# Colour loop, read left to right by a human: r-g-b start, c-y-m-k-b-g-r run,
# end sequence, then loop.
COLOUR_SEQUENCE = [
    (255, 0, 0), (0, 255, 0), (0, 0, 255),                 # r g b   (start)
    (0, 255, 255), (255, 255, 0), (255, 0, 255), (0, 0, 0),
    (0, 0, 255), (0, 255, 0), (255, 0, 0),                 # c y m k b g r (run)
    (255, 128, 0), (0, 128, 255), (128, 0, 255), (128, 128, 128),
    (255, 255, 255), (60, 60, 60),                         # end sequence
]

# --- timing -----------------------------------------------------------------

# The loop period must not be an integer multiple of the frame period.  At 60 fps
# the frame grid is 16.667 ms; a 1000 ms loop locks to exactly 60 frames and
# every sample lands on the same phase, which blinds the measurement while
# looking perfectly stable.  997 ms visits a new phase each loop.
LOOP_MS = 997

COUNTER_BITS = 16
COUNTER_MOD = 1 << COUNTER_BITS
MS_MOD = 86_400_000
# Days since 1970 in 16 bits: good to the year 2149, which is the point.  The day
# number is in the grid so a decoded instant is unambiguous without any side
# channel, which is what remote work needs.
DAY_BITS = 16


# --- registration marks -----------------------------------------------------
#
# A mark is a 5x5-cell block.  It carries a 9-bit codeword over its top row
# (cells (0,0)..(4,0), bits 0..4 left to right) and its left column (cells
# (0,1)..(0,4), bits 5..8 top to bottom).  The interior is inert.
#
# Nine bits rather than five because a mark must survive two hostile things at
# once: the codec, and losing its far side to a crop, which leaves only the five
# top-row cells readable.  The codeword set is searched for the largest minimum
# Hamming distance, and the five-bit prefixes are kept unambiguous as well.

CODEWORD_BITS = 9
PREFIX_BITS = CORNER_SPAN  # 5 readable cells when the far side is cropped


def _int_bits(sig: int, n: int) -> List[int]:
    return [(sig >> i) & 1 for i in range(n)]


def _top_row(sig: int) -> List[int]:
    return _int_bits(sig, CORNER_SPAN)


def _left_col(sig: int) -> List[int]:
    return [(sig >> (CORNER_SPAN + i)) & 1 for i in range(CORNER_SPAN - 1)]


def _hamming(a: int, b: int) -> int:
    return bin(a ^ b).count("1")


def _prefix(sig: int) -> int:
    """The five top-row cells as an integer: what a cropped mark still shows."""
    return sig & ((1 << PREFIX_BITS) - 1)


def _search_codewords() -> Tuple[Tuple[int, ...], int]:
    """Six 9-bit codewords: maximum minimum Hamming distance, distinct prefixes.

    Deterministic.  Candidates are enumerated in ascending order and ties are
    broken by the lowest value, so every build and every machine derives the same
    codewords -- what is on screen must not depend on which Python ran the sender.
    The search is a greedy farthest-point walk over the candidate set rather than
    an exhaustive 512-choose-6, which would not terminate.

    Candidates need at least three set bits, at least one of them on the left
    column: a mark with no left-column cell mirrors onto itself and could not be
    located under a flip, and a mark of one or two bright cells correlates too
    weakly to be found reliably.
    """
    universe = [v for v in range(1 << CODEWORD_BITS)
                if bin(v).count("1") >= 3 and any(_left_col(v))]
    best: Optional[Tuple[int, ...]] = None
    best_min = -1

    def prefixes_distinct(combo: Tuple[int, ...]) -> bool:
        return len({_prefix(s) for s in combo}) == len(combo)

    for seed in universe:
        chosen: List[int] = [seed]
        while len(chosen) < len(HEAD_SLOTS):
            ranked = sorted(
                (cand for cand in universe if cand not in chosen),
                key=lambda cand: (-min(_hamming(cand, c) for c in chosen), cand),
            )
            nxt = next((c for c in ranked
                        if prefixes_distinct(tuple(sorted(chosen + [c])))), None)
            if nxt is None:
                break
            chosen.append(nxt)
        if len(chosen) != len(HEAD_SLOTS):
            continue
        combo = tuple(sorted(chosen))
        if not prefixes_distinct(combo):
            continue
        d = min(_hamming(a, b) for a, b in itertools.combinations(combo, 2))
        if d > best_min:
            best, best_min = combo, d
        if d >= 5:
            break
    if best is None:  # pragma: no cover - the space always contains such a set
        raise RuntimeError("no safe registration codeword set")
    return best, best_min


def _verify_codewords(sigs: Tuple[int, ...]) -> int:
    if len(set(sigs)) != len(HEAD_SLOTS):
        raise RuntimeError("registration codewords are not distinct")
    if len({_prefix(s) for s in sigs}) != len(HEAD_SLOTS):
        raise RuntimeError("registration codewords share a five-bit prefix")
    return min(_hamming(a, b) for a, b in itertools.combinations(sigs, 2))


# The codeword set is searched once at import and then verified.  The verification
# is what is load bearing: a search that weakened the set would fail loudly here
# rather than ship a decoder that confuses two marks.
_CODEWORDS, SIG_MIN_DISTANCE = _search_codewords()
SIG_MIN_DISTANCE = _verify_codewords(_CODEWORDS)
TL, TR, ML, MR, BL, BR = _CODEWORDS
CORNER_SIGS = _CODEWORDS
HEAD_NAMES = ("TL", "TR", "ML", "MR", "BL", "BR")


def mark_template(sig: int) -> np.ndarray:
    """The mark's 5x5 binary cell pattern, for both rendering and correlation."""
    t = np.zeros((CORNER_SPAN, CORNER_SPAN), dtype=np.uint8)
    for i, b in enumerate(_top_row(sig)):
        t[0, i] = b
    for i, b in enumerate(_left_col(sig)):
        t[i + 1, 0] = b
    return t


def codeword_cells(sig: int) -> List[Tuple[int, int]]:
    """The nine (row, col) cells a codeword occupies, in bit order."""
    cells = [(0, i) for i in range(CORNER_SPAN)]
    cells += [(i + 1, 0) for i in range(CORNER_SPAN - 1)]
    return cells


def identify(readings: List[int], n_bits: int) -> Optional[Tuple[str, float]]:
    """Name the mark from its edge readings, or reject.

    ``n_bits`` is how many cells were actually readable.  A full nine-cell read
    matches on minimum Hamming distance and refuses a tie; a cropped five-cell
    read must match a codeword's prefix exactly.  Either way an ambiguous or
    unrecognised reading is a rejection, not a vote.
    """
    if n_bits < PREFIX_BITS:
        return None
    if n_bits == PREFIX_BITS:
        cands = [i for i, s in enumerate(CORNER_SIGS) if _prefix(s) == readings[0]]
        if len(cands) != 1:
            return None
        return HEAD_NAMES[cands[0]], 1.0
    if n_bits != CODEWORD_BITS:
        return None
    value = sum(b << i for i, b in enumerate(readings))
    dists = sorted((_hamming(value, s), i) for i, s in enumerate(CORNER_SIGS))
    if dists[0][0] > 1:
        return None
    if len(dists) > 1 and dists[1][0] == dists[0][0]:
        return None
    return HEAD_NAMES[dists[0][1]], 1.0 - dists[0][0] / CODEWORD_BITS


# --- field layout -----------------------------------------------------------

COLOUR_ROW = 0
CAL_ROW = 1
COUNTER_LO_ROW = 2
COUNTER_HI_ROW = 3
PHASE_ROW = 4
UTC_ROW0 = 5          # bits 0..7
UTC_ROW1 = 6          # bits 8..15
UTC_ROW2 = 7          # bits 16..23
UTC_ROW3 = 8          # bits 24..26 then the checksum
UTC_HI_BITS = 3
UTC_HI_COLS = (PAY_COL0, PAY_COL0 + UTC_HI_BITS)
UTC_CHK_COLS = (PAY_COL0 + 4, PAY_COL0 + 9)   # 5 bits of the checksum, same row
DAY_ROW = 9
DAY_COLS = (PAY_COL0, PAY_COL0 + 16)
MIRROR_ROW = 10
MIRROR_COLS = (PAY_COL0, PAY_COL0 + 8)
CHECK_ROW = 11
CHECK_COLS = (PAY_COL0, PAY_COL0 + 8)
# Two BCD digits of the seconds within the minute, written twice.  Ten columns
# each: bits 0..7 are the ones-and-tens nibble, bits 8..9 are the top two bits of
# the tens nibble, and the remaining columns are a fixed low level.
SEC_ROW = 12
SEC_COLS = (PAY_COL0, PAY_COL0 + 10)
SEC_DUP = 10
PHASE_COLS = (PAY_COL0, PAY_COL0 + 4)
PHASE_MARK_COL = PAY_COL0 + 4    # always white: gives the ramp row its on-cluster


def row_bits(value: int, bit0: int, n: int) -> List[int]:
    return [(value >> (bit0 + i)) & 1 for i in range(n)]


def field_bytes(counter: int, phase: int, utc_ms_of_day: int, day: int) -> bytes:
    """The machine-readable field values as bytes, ready for the error check."""
    return bytes((
        counter & 0xFF, (counter >> 8) & 0xFF,
        phase & 0x0F,
        utc_ms_of_day & 0xFF, (utc_ms_of_day >> 8) & 0xFF,
        (utc_ms_of_day >> 16) & 0xFF, (utc_ms_of_day >> 24) & 0x0F,
        day & 0xFF, (day >> 8) & 0xFF,
    ))


def _crc8_table() -> Tuple[int, ...]:
    table = []
    for byte in range(256):
        crc = byte
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xFF if crc & 0x80 else (crc << 1) & 0xFF
        table.append(crc)
    return tuple(table)


_CRC8_TABLE = _crc8_table()


def crc8(data: bytes, init: int = 0x00) -> int:
    """CRC-8/ATM (polynomial 0x07) over the field values.

    A plain XOR or additive sum has collisions that fall exactly on single-bit
    changes -- an even number of them cancels -- so a corrupted frame can decode
    to a *different* wall clock and still satisfy the check.  A CRC does not have
    that structure, which is why it is the check here.
    """
    crc = init & 0xFF
    for byte in data:
        crc = _CRC8_TABLE[(crc ^ byte) & 0xFF]
    return crc


def checksum(counter: int, phase: int, utc_ms_of_day: int, day: int) -> int:
    """8-bit error check over every machine-readable field."""
    return crc8(field_bytes(counter, phase, utc_ms_of_day, day))


# --- per-frame field values -------------------------------------------------

@dataclass(frozen=True)
class FrameMeta:
    """Everything one published frame carries, from its own publish instant."""

    counter: int
    phase: int               # 0..3, the ramp step index
    utc_ms: int              # publish instant, UTC epoch milliseconds
    day: int                 # UTC days since the Unix epoch
    ms_of_day: int           # milliseconds since 00:00 UTC
    loop: int                # colour-loop step index
    loop_phase_ms: int       # ms into the current loop period

    @property
    def check(self) -> int:
        return checksum(self.counter, self.phase, self.ms_of_day, self.day)

    @property
    def seconds_of_minute(self) -> int:
        return (self.ms_of_day // 1000) % 60

    @property
    def human_time(self) -> str:
        s = self.utc_ms // 1000
        return (
            f"{s // 86400 % 3652059:04d}d "
            f"{(s // 3600) % 24:02d}:{(s // 60) % 60:02d}:{s % 60:02d}."
            f"{self.utc_ms % 1000:03d}Z"
        )


def phase_for(elapsed_ms: float, ramp_hz: float) -> int:
    """Ramp step for a publish instant.

    ``ramp_hz`` is how fast the ramp advances, in steps per second.  The default
    is four times the app's 60 Hz sample rate, i.e. one full 4-step cycle per
    16.7 ms app frame, which is what gives sub-frame resolution.  It is a
    parameter rather than a constant because the OBS Spout source samples the
    published texture at up to 240 Hz too, and two grids that both advance every
    published frame alias against each other.
    """
    if ramp_hz <= 0:
        raise ValueError("ramp_hz must be positive")
    return int(elapsed_ms * ramp_hz / 1000.0) & 3


def meta_for(counter: int, utc_ms: int, ramp_hz: float = 240.0) -> FrameMeta:
    """Derive every published value from the actual publish instant.

    ``counter`` is the publisher's monotonic count of *published* frames.  The
    real instant is passed in, never snapped to a grid, so publisher jitter
    appears in the data.
    """
    if not 0 <= counter < COUNTER_MOD:
        raise ValueError(f"counter {counter} outside {COUNTER_BITS} bits")
    if utc_ms < 0:
        raise ValueError("publish instant must be a UTC epoch millisecond value")
    day = utc_ms // MS_MOD
    if day >= (1 << DAY_BITS):
        raise ValueError(f"UTC day {day} outside {DAY_BITS} bits")
    ms_of_day = utc_ms % MS_MOD
    loop = int(utc_ms // LOOP_MS) % COLOUR_LOOP
    return FrameMeta(
        counter=counter,
        phase=phase_for(utc_ms, ramp_hz),
        utc_ms=utc_ms,
        day=day,
        ms_of_day=ms_of_day,
        loop=loop,
        loop_phase_ms=int(utc_ms % LOOP_MS),
    )


def utc_from_counter(counter: int, epoch_ms: int, ms_per_tick: float) -> int:
    """The wall clock a decoded counter names, given the epoch both sides agreed.

    Both machines exchange the epoch in the coordination payload, so a remote
    receiver can put a UTC instant on a counter without ever synchronising
    clocks.
    """
    return int(round(epoch_ms + counter * ms_per_tick))


# --- rendering --------------------------------------------------------------

def cell_origin(col: int, row: int) -> Tuple[int, int]:
    return col * CELL_W, row * CELL_H


def _fill_cell(out: np.ndarray, col: int, row: int, value) -> None:
    x0, y0 = cell_origin(col, row)
    out[y0:y0 + CELL_H, x0:x0 + CELL_W] = value


def _bcd(value: int, digits: int) -> List[int]:
    """Little-endian BCD bits, one cell per bit: four bits per digit."""
    out: List[int] = []
    for i in range(digits):
        nib = (value // (10 ** i)) % 10
        out.extend([(nib >> b) & 1 for b in range(4)])
    return out


def seconds_cells(seconds: int) -> List[int]:
    """Ten cells for the seconds within the minute, two BCD digits.

    The human-readable digits are carried as bits so the decoder can check them
    against the milliseconds-of-day: the same instant written two ways is a free
    redundancy check, and a mismatch is a corrupted block rather than a number.
    """
    if not 0 <= seconds < 60:
        raise ValueError(f"seconds {seconds} outside 0..59")
    bits = _bcd(seconds, 2)
    return bits + [0] * (SEC_COLS[1] - SEC_COLS[0] - len(bits))


def seconds_from_cells(bits: List[int]) -> Optional[int]:
    """Two BCD digits from ten cells, or ``None`` if they are not valid BCD."""
    if len(bits) < 8:
        return None
    ones = sum(b << i for i, b in enumerate(bits[0:4]))
    tens = sum(b << i for i, b in enumerate(bits[4:8]))
    if ones > 9 or tens > 9:
        return None
    return tens * 10 + ones


def render_cells(base: np.ndarray, meta: FrameMeta) -> np.ndarray:
    """Draw the pattern into ``base`` in place; ``base`` is the canonical block.

    Only three values decide the machine-readable picture: the counter, the ramp
    phase and the UTC instant.  Everything else is calibration filler, a fixed
    registration mark, or the human-readable digits.
    """
    if base.shape[0] < BLOCK_H or base.shape[1] < BLOCK_W:
        raise ValueError(f"base must be at least {BLOCK_W}x{BLOCK_H}, got {base.shape}")
    if base.dtype != np.uint8:
        raise ValueError("base must be uint8")
    block = base[:BLOCK_H, :BLOCK_W]
    if not 0 <= meta.phase < len(RAMP_LEVELS):
        raise ValueError(f"phase {meta.phase} outside 0..{len(RAMP_LEVELS) - 1}")

    # --- registration marks -------------------------------------------------
    for (row, col), sig in zip(HEAD_SLOTS, CORNER_SIGS):
        tmpl = mark_template(sig)
        for y in range(CORNER_SPAN):
            for x in range(CORNER_SPAN):
                _fill_cell(block, col + x, row + y, WHITE if tmpl[y, x] else BLACK)

    # --- colour loop marker, human only -------------------------------------
    for i in range(COLOUR_LOOP):
        idx = (meta.loop + i) % COLOUR_LOOP
        x0, y0 = cell_origin(PAY_COL0 + i, COLOUR_ROW)
        block[y0:y0 + CELL_H, x0:x0 + CELL_W] = COLOUR_SEQUENCE[idx]

    # --- calibration checkerboard ------------------------------------------
    for i in range(PAY_N):
        _fill_cell(block, PAY_COL0 + i, CAL_ROW, WHITE if i % 2 == 0 else BLACK)

    # --- the fields ---------------------------------------------------------
    fields: List[Tuple[int, int, List[int]]] = [
        (COUNTER_LO_ROW, PAY_COL0, row_bits(meta.counter, 0, 8)),
        (COUNTER_HI_ROW, PAY_COL0, row_bits(meta.counter, 8, 8)),
        (UTC_ROW0, PAY_COL0, row_bits(meta.ms_of_day, 0, 8)),
        (UTC_ROW1, PAY_COL0, row_bits(meta.ms_of_day, 8, 8)),
        (UTC_ROW2, PAY_COL0, row_bits(meta.ms_of_day, 16, 8)),
        (UTC_ROW3, UTC_HI_COLS[0], row_bits(meta.ms_of_day, 24, UTC_HI_BITS)),
        (DAY_ROW, DAY_COLS[0], row_bits(meta.day, 0, DAY_BITS)),
        (MIRROR_ROW, MIRROR_COLS[0], row_bits(~(meta.counter >> 8) & 0xFF, 0, 8)),
    ]
    for row, col0, bits in fields:
        for i, bit in enumerate(bits):
            _fill_cell(block, col0 + i, row, WHITE if bit else BLACK)

    # UTC row 3 carries three high bits of milliseconds-of-day followed by five
    # bits of the checksum, so that row is dense and its two fields are split by
    # column.
    chk = meta.check
    fields.append((UTC_ROW3, UTC_CHK_COLS[0], row_bits(chk, 0, 5)))

    for row, col0, bits in fields:
        for i, bit in enumerate(bits):
            _fill_cell(block, col0 + i, row, WHITE if bit else BLACK)

    # --- phase ramp ---------------------------------------------------------
    for i in range(4):
        _fill_cell(block, PHASE_COLS[0] + i, PHASE_ROW,
                   RAMP_LEVELS[i] if i <= meta.phase else RAMP_LEVELS[0])
    # A fixed white cell ends the ramp run.  Without it the ramp row could be all
    # black (phase 0), which carries no contrast to classify against -- the marker
    # gives every row of this kind its own on-cluster.
    _fill_cell(block, PHASE_MARK_COL, PHASE_ROW, WHITE)
    for i in range(PHASE_MARK_COL - PAY_COL0 + 1, PAY_N):
        _fill_cell(block, PAY_COL0 + i, PHASE_ROW, RAMP_LEVELS[0])

    # --- duplicated checksum ------------------------------------------------
    for bit in range(8):
        v = WHITE if (chk >> bit) & 1 else BLACK
        _fill_cell(block, CHECK_COLS[0] + bit, CHECK_ROW, v)

    # --- human-readable seconds within the minute, BCD, written twice -------
    sec = seconds_cells(meta.seconds_of_minute)
    for copy in range(2):
        for i, bit in enumerate(sec):
            _fill_cell(block, SEC_COLS[0] + copy * SEC_DUP + i, SEC_ROW,
                       WHITE if bit else BLACK)

    return block


def canonical_frame(meta: FrameMeta) -> np.ndarray:
    """A full 960x540 block on a neutral field, for the decoder tests."""
    base = np.full((BLOCK_H, BLOCK_W, 3), 128, dtype=np.uint8)
    render_cells(base, meta)
    return base


# --- the published canvas: the colour half of the packed wire format ---------
#
# The wire format is side-by-side packed alpha (native-qt/include/versus/video/
# sbs_alpha_pack.h:82-101): a WxH BASE frame packs to 2W x H, LEFT half colour,
# RIGHT half R = G = B = the base pixel's alpha.  The receiving OBS restores
# transparency by COMBINING the two halves -- the SBS unpack runs as an OBS
# filter on the browser source (receiver/README.md:118, "Browser Source -> SBS
# Alpha Unpack -> crop") -- and the shader it runs is
# receiver/sbs-alpha-unpack.shader: alpha comes from the right half's red
# channel, and at alpha == 0 the shader returns (0,0,0,0) outright
# (receiver/sbs-alpha-unpack.shader:151-153).  So a pattern drawn in the colour
# half under a zero mask is discarded, not merely faded.
#
# Everything the probe publishes therefore goes in the colour half and is fully
# opaque, which covers both the mask half and the crop that follows it.

CANVAS_W = 1920                      # keeps the packed wire frame at 3840x1080
CANVAS_H = 1080


def publish_canvas(meta: FrameMeta, w: int = CANVAS_W, h: int = CANVAS_H,
                   at: Tuple[int, int] = (0, 0)) -> np.ndarray:
    """One publishable BASE frame: the pattern, opaque, in the colour half.

    Returns ``h x w`` BGRA.  The block carries the pattern at full alpha (255),
    so the pack writes 255 into the mask half and the combine cannot push a cell
    across a decode threshold; the rest of the frame is fully transparent black,
    which is what the packer would write for such a source anyway
    (nv12_kernel.h:196-212 forces colour to black under a zero alpha).

    Raises :class:`ValueError` when the block would not fit inside the colour
    half or would not land where the decoder is told to look.  A pattern that
    straddles the split is not a picture after the combine, so it is refused
    here rather than measured as latency.
    """
    if at[0] < 0 or at[1] < 0:
        raise ValueError(f"block origin {at} is off the canvas")
    if at[0] + BLOCK_W > w // 2:
        raise ValueError(
            f"block at {at} spans x={at[0]}..{at[0] + BLOCK_W} but the colour half "
            f"ends at x={w // 2}: the pattern must sit entirely inside the colour "
            "(left) half or the SBS unpack combine discards it"
        )
    if at[1] + BLOCK_H > h:
        raise ValueError(
            f"block at {at} spans y={at[1]}..{at[1] + BLOCK_H}, past the canvas "
            f"height {h}"
        )
    frame = np.zeros((h, w, 4), dtype=np.uint8)      # BGRA, fully transparent
    block = canonical_frame(meta)
    bgra = np.empty((BLOCK_H, BLOCK_W, 4), dtype=np.uint8)
    bgra[:, :, :3] = block
    bgra[:, :, 3] = 255                              # fully opaque: the whole point
    frame[at[1]:at[1] + BLOCK_H, at[0]:at[0] + BLOCK_W] = bgra
    return frame


def canvas_mask_of(frame_bgra: np.ndarray) -> np.ndarray:
    """The mask half the packer would write for a base frame: R=G=B=alpha.

    Not on the measurement path.  It exists so a test can prove the published
    canvas survives the combine: the shader reads the mask half, and if any
    pattern cell has alpha below 255 the combine scales that cell.
    """
    alpha = frame_bgra[:, :, 3]
    w = frame_bgra.shape[1]
    mask = np.empty((frame_bgra.shape[0], w, 4), dtype=np.uint8)
    mask[:, :, 0] = alpha
    mask[:, :, 1] = alpha
    mask[:, :, 2] = alpha
    mask[:, :, 3] = 255
    colour = frame_bgra.copy()
    colour[:, :, 3] = 255
    return np.concatenate([colour, mask], axis=1)


def combine_packed(packed_bgra: np.ndarray) -> np.ndarray:
    """The composited result the receiving OBS shows, in miniature.

    The shader's own arithmetic (receiver/sbs-alpha-unpack.shader:114-185): colour
    from the left half, alpha from the right half's red channel, and a fully
    transparent result wherever that alpha is zero.  This is the shader at its
    default alpha_gain 1.0 / alpha_lift 0.0: the shader's alpha_lift term is scaled
    by the mask's own coverage, so at lift 0 it contributes nothing here and this
    function needs no lift term of its own.  Used by the tests and by
    ``--selftest`` to prove a published canvas still decodes after the combine.
    """
    if packed_bgra.ndim != 3 or packed_bgra.shape[2] != 4:
        raise ValueError("expected a packed BGRA frame")
    w = packed_bgra.shape[1]
    if w % 2:
        raise ValueError(f"packed width {w} is not 2W")
    half = w // 2
    colour = packed_bgra[:, :half].astype(np.float32)
    alpha = packed_bgra[:, half:, 0].astype(np.float32)[:, :, None] / 255.0
    out = np.zeros((packed_bgra.shape[0], half, 4), dtype=np.uint8)
    visible = alpha[:, :, 0] > 0.0
    out[:, :, :3] = np.where(visible[:, :, None], colour[:, :, :3], 0.0).astype(np.uint8)
    out[:, :, 3] = (alpha[:, :, 0] * 255.0).round().astype(np.uint8)
    return out


def overlay_block(frame: np.ndarray, meta: FrameMeta, at: Tuple[int, int] = (0, 0),
                  scale: float = 1.0, put_text=None) -> None:
    """Draw the pattern, plus the human-readable UTC digits, into a frame.

    ``put_text`` is injected so this module does not depend on OpenCV.  The digits
    are the human half of requirement 1; the grid bits are the machine half.
    """
    x, y = at
    w = int(BLOCK_W * scale)
    h = int(BLOCK_H * scale)
    block = np.full((h, w, 3), 128, dtype=np.uint8)
    canonical = canonical_frame(meta)
    if scale == 1.0:
        block[:, :] = canonical
    else:
        import cv2

        block[:, :] = cv2.resize(canonical, (w, h), interpolation=cv2.INTER_NEAREST)
    frame[y:y + h, x:x + w] = block
    if put_text is not None:
        put_text(frame, meta.human_time, x + 8, y + h - 10)


# --- decoding ---------------------------------------------------------------

class PatternError(Exception):
    """The pattern could not be decoded.  Never recovered from silently."""


@dataclass
class Decoded:
    counter: int
    phase: int
    utc_ms: int
    day: int
    ms_of_day: int
    check: int
    seconds_bcd: Optional[int]
    mirror_ok: bool
    check_doubled_ok: bool
    seconds_doubled_ok: Optional[bool]
    origin_px: Tuple[float, float]
    cell_px: float
    marks: Tuple[str, ...]
    margin: float = 0.0
    colour: Optional[Tuple[int, int, int]] = None
    box_px: Tuple[int, int, int, int] = (0, 0, 0, 0)
    raw: Dict[str, object] = field(default_factory=dict)

    @property
    def human_time(self) -> str:
        s = self.utc_ms // 1000
        return (f"{(s // 3600) % 24:02d}:{(s // 60) % 60:02d}:{s % 60:02d}."
                f"{self.utc_ms % 1000:03d}Z")


def luma(img: np.ndarray) -> np.ndarray:
    """Rec.601 luma, float32.  Machine-readable cells are luma only."""
    if img.dtype != np.uint8:
        raise ValueError("expected uint8 image")
    if img.ndim == 2:
        return img.astype(np.float32)
    if img.shape[2] == 4:
        img = img[:, :, :3]
    if img.shape[2] != 3:
        raise ValueError("expected 1, 3 or 4 channels")
    b = img[:, :, 0].astype(np.float32)
    g = img[:, :, 1].astype(np.float32)
    r = img[:, :, 2].astype(np.float32)
    return 0.114 * b + 0.587 * g + 0.299 * r


def _box_mean(patch: np.ndarray, margin: float = 0.30) -> float:
    """Mean of a cell's central region.  The margin keeps cell edges out of it."""
    if patch.size == 0:
        raise PatternError("empty cell: the grid does not fit the image")
    h, w = patch.shape
    my = max(1, int(h * margin))
    mx = max(1, int(w * margin))
    core = patch[my:h - my, mx:w - mx]
    if core.size == 0:
        core = patch
    return float(core.mean())


class Reader:
    """Cell sampling plus evidence-carrying classification.

    Cells are classified against the two extremes found in their own row, never
    against a fixed RGB value.  Every cell's distance to the decision bound is
    tracked, so a marginal read is reported rather than silently trusted.
    """

    def __init__(self, lum: np.ndarray, ox: float, oy: float, cw: float, ch: float,
                 integral: Optional[np.ndarray] = None):
        self.lum = lum
        self.ox, self.oy, self.cw, self.ch = ox, oy, cw, ch
        # Precomputed cell means over the whole grid, filled on first use.  Each
        # cell mean then costs one lookup instead of a slice and a reduction, and
        # the decoder reads roughly 150 cells per frame.
        self._means: Optional[np.ndarray] = None
        self._integral = integral if integral is not None else _integral(lum)

    def _grid_means(self) -> np.ndarray:
        if self._means is None:
            self._means = _cell_means_grid(
                self._integral, self.lum.shape,
                int(round(self.ox)), int(round(self.oy)), 1, 1,
                max(1, int(round(self.cw))), max(1, int(round(self.ch))),
                GRID_ROWS, GRID_COLS,
            )
            if self._means is None:
                raise PatternError(
                    f"the grid at ({self.ox:.1f},{self.oy:.1f}) does not fit the image: "
                    "the block is cropped"
                )
            self._means = self._means[0, 0]
        return self._means

    def cell(self, col: int, row: int) -> float:
        return float(self._grid_means()[row, col])

    def cell_if_inside(self, col: int, row: int) -> Optional[float]:
        """The cell's level, or ``None`` when it falls outside the image.

        A mark that has been cropped simply reports fewer cells; the codeword
        still identifies it from what is left.
        """
        x0 = int(round(self.ox + col * self.cw))
        y0 = int(round(self.oy + row * self.ch))
        x1 = int(round(self.ox + (col + 1) * self.cw))
        y1 = int(round(self.oy + (row + 1) * self.ch))
        if x0 < 0 or y0 < 0 or x1 > self.lum.shape[1] or y1 > self.lum.shape[0]:
            return None
        if x1 <= x0 or y1 <= y0:
            return None
        return _box_mean(self.lum[y0:y1, x0:x1])

    def patch(self, col: int, row: int) -> np.ndarray:
        x0 = int(round(self.ox + col * self.cw))
        y0 = int(round(self.oy + row * self.ch))
        x1 = int(round(self.ox + (col + 1) * self.cw))
        y1 = int(round(self.oy + (row + 1) * self.ch))
        x0, y0 = max(0, x0), max(0, y0)
        x1 = min(self.lum.shape[1], x1)
        y1 = min(self.lum.shape[0], y1)
        if x1 <= x0 or y1 <= y0:
            raise PatternError("cell outside the image: the grid does not fit")
        return self.lum[y0:y1, x0:x1]

    def classify(self, values: List[float]) -> Tuple[List[int], float]:
        """Two-cluster split of one row of cells -> bits and the weakest margin.

        A binary field can legitimately be all zeros or all ones, so a row with no
        contrast is only an error when its level is far from *both* expected
        extremes.  A row that is uniformly near black or near white is a valid
        all-zero or all-one field, and is reported with a full margin.
        """
        arr = np.asarray(values, dtype=np.float64)
        if arr.size < 2:
            raise PatternError("need at least two cells to classify")
        spread = float(arr.max() - arr.min())
        if spread < 40.0:
            mid = float(arr.mean())
            near_black = abs(mid - BLACK)
            near_white = abs(mid - WHITE)
            if min(near_black, near_white) > self.LEVEL_TOLERANCE:
                raise PatternError(
                    f"row is uniformly at luma {mid:.1f}, which is neither the black "
                    f"nor the white level: the cells are not readable"
                )
            return [1 if near_white < near_black else 0] * arr.size, 1.0
        lo = arr[arr <= (arr.min() + arr.max()) / 2.0]
        hi = arr[arr > (arr.min() + arr.max()) / 2.0]
        lo_mean, hi_mean = float(lo.mean()), float(hi.mean())
        bound = (lo_mean + hi_mean) / 2.0
        half = (hi_mean - lo_mean) / 2.0
        bits = [1 if v > bound else 0 for v in values]
        return bits, min(abs(v - bound) / half for v in values)

    # How far a uniformly lit row may sit from black or white and still be read as
    # an all-zero or all-one field.  Codec ringing and range compression move the
    # levels; this is the budget allowed for that.
    LEVEL_TOLERANCE = 60.0


def _read_edges(reader: "Reader", hx: int, hy: int) -> Tuple[List[int], int, float]:
    """Read a mark's codeword cells, in bit order.

    Returns ``(bit values, number of cells read, margin)``.  Cells that fall
    outside the image are simply not read: a cropped mark still identifies itself
    from the five top-row cells, which is why the codeword set keeps those
    prefixes unambiguous.

    The top row and the left column are classified separately.  They are separate
    fields on separate edges, and a left column that happens to be all dark would
    otherwise be pulled into the top row's high cluster and read as all bright.
    """
    top: List[float] = []
    left: List[float] = []
    for i in range(CORNER_SPAN):
        top.append(reader.cell_if_inside(hx + i, hy))
    for i in range(1, CORNER_SPAN):
        left.append(reader.cell_if_inside(hx, hy + i))
    top = [v for v in top if v is not None]
    left = [v for v in left if v is not None]
    if len(top) < 2 and len(left) < 2:
        return [], 0, 0.0
    bits: List[int] = []
    margin = 1.0
    if len(top) >= 2:
        b, m = reader.classify(top)
        bits.extend(b)
        margin = min(margin, m)
    else:
        return [], 0, 0.0
    if len(left) >= 2:
        b, m = reader.classify(left)
        bits.extend(b)
        margin = min(margin, m)
    return bits, len(bits), margin


def _mark_template(sig: int) -> np.ndarray:
    """Zero-mean correlation kernel for a mark."""
    t = mark_template(sig).astype(np.float64) * 255.0
    return t - t.mean()


def _integral(lum: np.ndarray) -> np.ndarray:
    """Summed-area table for ``lum``, one extra row and column of zeros."""
    integral = np.zeros((lum.shape[0] + 1, lum.shape[1] + 1), dtype=np.float64)
    # The cumsum is assigned into the padded array rather than accumulated into
    # ``integral[1:, 1:]``: that slice is a strided view, and numpy's cumsum
    # refuses to write through one (it raises, or fills the wrong cells).
    integral[1:, 1:] = np.cumsum(np.cumsum(lum.astype(np.float64), axis=0), axis=1)
    return integral


def _cell_means_grid(integral: np.ndarray, shape: Tuple[int, int],
                     x0: int, y0: int, n_x: int, n_y: int,
                     cw: int, ch: int, rows: int, cols: int) -> Optional[np.ndarray]:
    """Mean luma of every ``cw x ch`` cell at every candidate origin in a range.

    ``n_x`` by ``n_y`` candidate origins start at ``(x0, y0)``; each covers a
    ``rows`` by ``cols`` block of cells.  Returns an array of shape
    ``(n_y, n_x, rows, cols)``, or ``None`` when the range does not fit the image.
    The summed-area table makes this one vectorised gather rather than a Python
    loop per candidate: the decoder runs on every captured frame, so the search
    has to be cheap.
    """
    h, w = shape
    if n_x <= 0 or n_y <= 0 or rows <= 0 or cols <= 0:
        return None
    # The last candidate origin plus its last cell must still be inside the image.
    if x0 < 0 or y0 < 0 or x0 + n_x - 1 + cols * cw > w or y0 + n_y - 1 + rows * ch > h:
        return None
    xs = x0 + np.arange(n_x)
    ys = y0 + np.arange(n_y)
    # Cell (r, c) at candidate origin (dy, dx) spans x in [dx + c*cw, dx + (c+1)*cw).
    xi = xs[None, :] + np.arange(cols)[:, None] * cw        # (cols, n_x)
    yi = ys[None, :] + np.arange(rows)[:, None] * ch        # (rows, n_y)
    sums = (
        integral[np.ix_((yi + ch).ravel(), (xi + cw).ravel())]
        - integral[np.ix_(yi.ravel(), (xi + cw).ravel())]
        - integral[np.ix_((yi + ch).ravel(), xi.ravel())]
        + integral[np.ix_(yi.ravel(), xi.ravel())]
    )
    sums = sums.reshape(rows, n_y, cols, n_x).transpose(1, 3, 0, 2)
    return sums / float(cw * ch)


def _block_means(lum: np.ndarray, k: int) -> np.ndarray:
    """Mean over every ``k x k`` block, ignoring any partial block at the edge.

    This is the coarse level the mark search runs on.  Locating a 150 px mark to
    a few pixels is all the search has to do -- the payload is read at full
    resolution afterwards -- so searching downsampled pixels is both exact enough
    and several times cheaper.
    """
    h = (lum.shape[0] // k) * k
    w = (lum.shape[1] // k) * k
    if h < k or w < k:
        return lum
    blocks = lum[:h, :w].reshape(h // k, k, w // k, k).mean(axis=(1, 3))
    return blocks.astype(np.float32)


def _locate_mark(integral: np.ndarray, shape: Tuple[int, int],
                 cw: float, ch: float, name: str, exp_x: float, exp_y: float,
                 search_px: int) -> Optional[Tuple[float, float, float]]:
    """Locate one registration mark near where the lattice expects it.

    ``integral``, ``shape`` and the returned origin are all in whatever pixel
    scale the caller is searching at; the caller converts back.
    """
    sig = CORNER_SIGS[HEAD_NAMES.index(name)]
    tmpl = _mark_template(sig)
    tnorm = float(np.sqrt((tmpl ** 2).sum())) or 1.0
    cw_i = max(1, int(round(cw)))
    ch_i = max(1, int(round(ch)))
    h, w = shape

    # The candidate origins are the top-left corners the mark could have.  The
    # window is clamped to the image and the mark's own extent is removed, so a
    # mark whose far edge runs off the image simply has fewer candidates rather
    # than a truncated patch.
    span_x = CORNER_SPAN * cw_i
    span_y = CORNER_SPAN * ch_i
    if w < span_x or h < span_y:
        return None
    x0 = max(0, int(exp_x - search_px))
    y0 = max(0, int(exp_y - search_px))
    x1 = min(w - span_x, int(exp_x + search_px))
    y1 = min(h - span_y, int(exp_y + search_px))
    if x1 < x0 or y1 < y0:
        return None

    grid = _cell_means_grid(integral, shape, x0, y0, x1 - x0 + 1, y1 - y0 + 1,
                            cw_i, ch_i, CORNER_SPAN, CORNER_SPAN)
    if grid is None or grid.size == 0:
        return None
    # Normalised correlation of the mark's own cell pattern against every origin.
    flat = grid.reshape(-1, CORNER_SPAN, CORNER_SPAN)
    centred = flat - flat.mean(axis=(1, 2), keepdims=True)
    denom = np.sqrt((centred ** 2).sum(axis=(1, 2)))
    denom[denom == 0] = 1.0
    scores = (centred * tmpl).sum(axis=(1, 2)) / denom / tnorm
    best = int(np.argmax(scores))
    by, bx = divmod(best, grid.shape[1])
    return float(scores[best]), float(x0 + bx), float(y0 + by)


def _field_bound(reader: "Reader", groups: List[List[float]]) -> float:
    """The luma level that separates black from white in this decode.

    Every cell that goes into this is known from the protocol structure to be
    drawn black or white, so the bound is absolute with respect to the drawing
    rather than relative to the field being read.  That distinction is what
    matters: a bound derived from the field's own values cannot notice the field
    being inverted wholesale, which is exactly how a corrupted block would hide.
    """
    vals = [v for group in groups for v in group]
    arr = np.asarray(vals, dtype=np.float64)
    lo = arr[arr <= (arr.min() + arr.max()) / 2.0]
    hi = arr[arr > (arr.min() + arr.max()) / 2.0]
    if lo.size == 0 or hi.size == 0:
        raise PatternError(
            "the calibration cells are all at one level: the pattern is not readable"
        )
    lo_mean, hi_mean = float(lo.mean()), float(hi.mean())
    if hi_mean - lo_mean < 40.0:
        raise PatternError(
            f"calibration contrast {hi_mean - lo_mean:.1f} is too low: the black and "
            "white cells are not distinguishable"
        )
    return (lo_mean + hi_mean) / 2.0


def _strict_bits(reader: "Reader", col0: int, row: int, n: int, bound: float,
                 margin_frac: float = 0.25) -> Tuple[List[int], float]:
    """Read ``n`` cells against the absolute bound, refusing a marginal cell.

    Returns the bits and the worst margin, as a fraction of the half-contrast.  A
    cell sitting too close to the bound is not guessed at: the block is reported
    unreadable instead.
    """
    vals = [reader.cell(col0 + i, row) for i in range(n)]
    arr = np.asarray(vals, dtype=np.float64)
    hi = float(arr.max())
    lo = float(arr.min())
    half = max(1.0, (hi - lo) / 2.0)
    bits = [1 if v > bound else 0 for v in vals]
    margin = min(abs(v - bound) / half for v in vals)
    if margin < margin_frac:
        raise PatternError(
            f"cells at row {row} columns {col0}..{col0 + n - 1} sit within "
            f"{margin * 100:.0f}% of the black/white bound ({vals} against "
            f"{bound:.1f}): the block is corrupted, blurred or partially covered"
        )
    return bits, margin


def _margin_of(values: List[float], bound: float) -> float:
    """How far the closest of ``values`` sits from the black/white bound."""
    if not values:
        return 0.0
    arr = np.asarray(values, dtype=np.float64)
    half = max(1.0, (float(arr.max()) - float(arr.min())) / 2.0)
    return float(np.min(np.abs(arr - bound)) / half)


def decode(img: np.ndarray, block_xy: Tuple[int, int] = (0, 0),
           search_px: int = 2 * CELL_W) -> Decoded:
    """Decode one captured frame's pattern block.

    ``block_xy`` is where the canonical block is expected to start.  The decoder
    still locates the grid from the registration marks and refines the origin and
    the cell size, so a source that has been scaled, cropped or letterboxed is
    reported instead of decoded into nonsense.

    Only the neighbourhood of ``block_xy`` is searched, so the cost does not grow
    with the size of the captured frame: a 1920x1080 canvas holding two 960x540
    blocks costs the same per block as decoding one on its own.

    Raises :class:`PatternError` on a missing, mirrored, rescaled, cropped or
    low-contrast block.  It never returns a number it could not verify.
    """
    if img.ndim == 3 and img.shape[2] == 4:
        img = img[:, :, :3]
    bx, by = block_xy
    if bx < 0 or by < 0:
        raise PatternError(f"block_xy ({bx},{by}) cannot be negative")
    if img.shape[0] < by + CELL_H * 4 or img.shape[1] < bx + CELL_W * 4:
        raise PatternError(
            f"image {img.shape[1]}x{img.shape[0]} is too small for a pattern block "
            f"at ({bx},{by})"
        )
    crop_margin = search_px + 2 * CELL_W
    x0 = max(0, bx - crop_margin)
    y0 = max(0, by - crop_margin)
    x1 = min(img.shape[1], bx + BLOCK_W + crop_margin)
    y1 = min(img.shape[0], by + BLOCK_H + crop_margin)
    lum = luma(img[y0:y1, x0:x1])
    # Origins stay in the full frame's coordinates; the crop offset is added back
    # before anything is reported.
    bx -= x0
    by -= y0
    cw, ch = float(CELL_W), float(CELL_H)

    margins: List[float] = []
    integral = _integral(lum)
    shape = lum.shape
    # One coarse level for the mark search: locating a 150 px mark needs a few
    # pixels of accuracy, and the payload is read at full resolution afterwards.
    # The coarse image must still hold a whole mark plus its search margin, or the
    # search falls back to full resolution.
    coarse_k = 1
    for k in (3, 2):
        coarse_min = min(shape) // k
        if coarse_min >= (CORNER_SPAN + 4) * CELL_H // k and coarse_min >= 4 * CORNER_SPAN:
            coarse_k = k
            break
    if coarse_k > 1:
        # The search runs on k-times downsampled pixels, so an origin carries at
        # most half a coarse pixel -- well under a pixel at full resolution, and
        # the payload is read from cell centres with a margin that tolerates a few
        # pixels of origin error.  No full-resolution search follows, which is what
        # keeps the decode affordable.
        coarse = _block_means(lum, coarse_k)
        coarse_integral = _integral(coarse)
        coarse_shape = coarse.shape
        coarse_cw = CELL_W / coarse_k
        coarse_ch = CELL_H / coarse_k
        coarse_search = max(4.0, search_px / coarse_k)
    else:
        coarse_integral, coarse_shape = integral, shape
        coarse_cw, coarse_ch = float(CELL_W), float(CELL_H)
        coarse_search = float(search_px)

    def locate(name: str, hx: int, hy: int) -> Optional[Tuple[float, float, float]]:
        """Locate a mark on the search level, returning a full-resolution origin."""
        if coarse_k > 1:
            exp_x = (bx + hx * CELL_W) / coarse_k
            exp_y = (by + hy * CELL_H) / coarse_k
            hit = _locate_mark(coarse_integral, coarse_shape, coarse_cw, coarse_ch,
                               name, exp_x, exp_y, int(coarse_search))
            if hit is None:
                return None
            return hit[0], hit[1] * coarse_k, hit[2] * coarse_k
        exp_x = bx + hx * CELL_W
        exp_y = by + hy * CELL_H
        return _locate_mark(integral, shape, coarse_cw, coarse_ch, name,
                            exp_x, exp_y, int(coarse_search))

    # Stage 1: locate the top-left and top-right marks.
    anchors: Dict[str, Tuple[float, float]] = {}
    for name, (hy, hx) in zip(("TL", "TR"), (HEAD_TL, HEAD_TR)):
        hit = locate(name, hx, hy)
        if hit is not None and hit[0] >= 0.55:
            anchors[name] = (hit[1], hit[2])
            margins.append(min(1.0, hit[0]))
    if "TL" not in anchors or "TR" not in anchors:
        raise PatternError(
            f"registration failed: found {sorted(anchors)} of the two top "
            "registration marks; the block is missing, cropped, mirrored or scaled"
        )

    # Stage 2: the two anchor origins give the cell width on the block's own
    # lattice.  A flip puts them on mutually inconsistent lattices, and a scaled
    # source puts the width far from canonical.
    span_cols = HEAD_TR[1] - HEAD_TL[1]
    cw_ref = (anchors["TR"][0] - anchors["TL"][0]) / span_cols
    if not math.isfinite(cw_ref) or cw_ref <= 1.0:
        raise PatternError(f"registration produced an implausible cell width {cw_ref:.2f} px")
    if abs(cw_ref - CELL_W) > 0.35 * CELL_W:
        raise PatternError(
            f"cell width {cw_ref:.2f} px is {100 * (cw_ref / CELL_W - 1):+.0f}% off the "
            f"canonical {CELL_W} px: the source is scaled, not 1:1"
        )

    # Stage 3: locate the rest of the marks and average the implied origins.
    # Every head slot is (row, col).
    for name, (hy, hx) in zip(HEAD_NAMES, HEAD_SLOTS):
        if name in anchors:
            continue
        exp_x = anchors["TL"][0] + (hx - HEAD_TL[1]) * cw_ref
        exp_y = anchors["TL"][1] + (hy - HEAD_TL[0]) * ch
        if coarse_k > 1:
            hit = _locate_mark(coarse_integral, coarse_shape, coarse_cw, coarse_ch,
                               name, exp_x / coarse_k, exp_y / coarse_k,
                               int(max(coarse_search, 3 * CELL_W / coarse_k)))
            if hit is not None:
                hit = (hit[0], hit[1] * coarse_k, hit[2] * coarse_k)
        else:
            hit = _locate_mark(integral, shape, cw_ref, ch, name, exp_x, exp_y,
                               max(search_px, 3 * CELL_W))
        if hit is None or hit[0] < 0.55:
            raise PatternError(
                f"registration failed: the {name} mark was not found; the block is "
                "cropped, letterboxed or partially covered"
            )
        anchors[name] = (hit[1], hit[2])
        margins.append(min(1.0, hit[0]))

    ox = float(np.mean([anchors[n][0] - HEAD_SLOTS[i][1] * cw_ref
                        for i, n in enumerate(HEAD_NAMES)]))
    oy = float(np.mean([anchors[n][1] - HEAD_SLOTS[i][0] * ch
                        for i, n in enumerate(HEAD_NAMES)]))

    # Stage 4: re-read every mark's signature at the resolved lattice and require
    # all six to identify themselves.  This is what rejects a mirror.
    reader = Reader(lum, ox, oy, cw_ref, ch, integral=integral)
    seen: List[str] = []
    for name, (hy, hx) in zip(HEAD_NAMES, HEAD_SLOTS):
        vals, n_bits, m = _read_edges(reader, hx, hy)
        margins.append(m)
        got = identify(vals, n_bits)
        if got is None or got[0] != name:
            raise PatternError(
                f"registration mark at {name} could not be read as itself: "
                f"{n_bits} of its {CODEWORD_BITS} codeword cells are inside the "
                f"image ({vals}), and they read as "
                f"{'nothing recognisable' if got is None else got[0]!r}. The block is "
                "mirrored, rotated, cropped, letterboxed or partially covered"
            )
        margins.append(got[1])
        seen.append(got[0])

    # Stage 5: the payload.
    #
    # The black/white bound is measured from cells the protocol fixes: the
    # calibration checkerboard, the counter's mirror row, and the seconds digits.
    # Those are then not re-read against their own values, so the bound is
    # independent of the fields it decides.  A relative bound would let an
    # inverted field read as self-consistent, which is how a corrupted block
    # survives a checksum.
    cal_vals = [reader.cell(PAY_COL0 + i, CAL_ROW) for i in range(PAY_N)]
    mirror_vals = [reader.cell(MIRROR_COLS[0] + i, MIRROR_ROW) for i in range(8)]
    sec_vals = [reader.cell(SEC_COLS[0] + i, SEC_ROW) for i in range(SEC_DUP)]
    dup_vals = [reader.cell(SEC_COLS[0] + SEC_DUP + i, SEC_ROW) for i in range(SEC_DUP)]
    bound = _field_bound(reader, [cal_vals, mirror_vals, sec_vals, dup_vals])

    def bits(col0: int, row: int, n: int) -> Tuple[int, float]:
        b, m = _strict_bits(reader, col0, row, n, bound)
        margins.append(m)
        return sum(bit << i for i, bit in enumerate(b)), m

    counter_lo, _ = bits(PAY_COL0, COUNTER_LO_ROW, 8)
    counter_hi, _ = bits(PAY_COL0, COUNTER_HI_ROW, 8)
    counter = counter_lo | (counter_hi << 8)

    mirror_bits, mirror_m = _strict_bits(reader, MIRROR_COLS[0], MIRROR_ROW, 8, bound)
    margins.append(mirror_m)
    mirror = sum(bit << i for i, bit in enumerate(mirror_bits))
    mirror_ok = mirror == ((~counter_hi) & 0xFF)

    utc_b0, _ = bits(PAY_COL0, UTC_ROW0, 8)
    utc_b1, _ = bits(PAY_COL0, UTC_ROW1, 8)
    utc_b2, _ = bits(PAY_COL0, UTC_ROW2, 8)
    utc_b3, _ = bits(UTC_HI_COLS[0], UTC_ROW3, UTC_HI_BITS)
    ms_of_day = utc_b0 | (utc_b1 << 8) | (utc_b2 << 16) | (utc_b3 << 24)
    if ms_of_day >= MS_MOD:
        raise PatternError(f"decoded milliseconds-of-day {ms_of_day} is not a valid day time")

    day, _ = bits(DAY_COLS[0], DAY_ROW, DAY_BITS)

    # Phase: the ramp row carries the four ladder cells, then a fixed white marker.
    # All five cells are read together: the marker is what guarantees the row has
    # an on-cluster, so phase 0 -- four dark cells -- is still a valid, decodable
    # state rather than an absence of signal.
    ramp_vals = [reader.cell(PAY_COL0 + i, PHASE_ROW) for i in range(4)]
    ramp_mark = reader.cell(PHASE_MARK_COL, PHASE_ROW)
    ramp = np.asarray(ramp_vals, dtype=np.float64)
    ramp_contrast = float(ramp_mark - ramp.min())
    if ramp_contrast < 12.0:
        raise PatternError(
            f"phase ramp contrast {ramp_contrast:.1f} is too low: the ramp cells and "
            "their marker are indistinguishable"
        )
    best_phase, best_err = 0, None
    for k in range(1, 5):
        pred = np.asarray(
            [RAMP_LEVELS[i] if i < k else RAMP_LEVELS[0] for i in range(4)]
            + [WHITE],
            dtype=np.float64,
        )
        a = np.vstack([pred, np.ones(5)]).T
        obs = np.append(ramp, ramp_mark)
        sol, *_ = np.linalg.lstsq(a, obs, rcond=None)
        err = float(np.abs(a @ sol - obs).max())
        if best_err is None or err < best_err:
            best_phase, best_err = k - 1, err
    phase = best_phase
    margins.append(min(1.0, ramp_contrast / 96.0))

    # The checksum lives in two places: five bits on the UTC high row, and the
    # full eight bits on its own row.  Both must agree with the decoded fields.
    chk_low, _ = bits(UTC_CHK_COLS[0], UTC_ROW3, 5)
    check, _ = bits(CHECK_COLS[0], CHECK_ROW, 8)
    expect_chk = checksum(counter, phase, ms_of_day, day)
    if not mirror_ok:
        raise PatternError(
            f"counter mirror mismatch at counter={counter}: the grid is mirrored"
        )
    if check != expect_chk or chk_low != (expect_chk & 0x1F):
        raise PatternError(
            f"checksum mismatch: grid says {check:#04x}/{chk_low:#04x}, decoded fields "
            f"give {expect_chk:#04x}: the block is corrupted"
        )

    # Human-readable seconds, written twice: a check on the milliseconds-of-day
    # that comes from a different part of the block.  These cells supplied the
    # bound, and the two copies are compared against each other instead.
    sec_bits = [1 if v > bound else 0 for v in sec_vals]
    dup_bits = [1 if v > bound else 0 for v in dup_vals]
    margins.append(min(1.0, _margin_of(sec_vals, bound)))
    margins.append(min(1.0, _margin_of(dup_vals, bound)))
    seconds_bcd = seconds_from_cells(sec_bits)
    seconds_dup = seconds_from_cells(dup_bits)
    if seconds_bcd is None or seconds_dup is None:
        raise PatternError(
            f"seconds digits are not valid BCD ({sec_bits} / {dup_bits}): the block is "
            "corrupted or partially covered"
        )
    if seconds_bcd != seconds_dup:
        raise PatternError(
            f"the two copies of the seconds digits disagree ({seconds_bcd} vs "
            f"{seconds_dup}): the block is corrupted or partially covered"
        )
    if seconds_bcd != (ms_of_day // 1000) % 60:
        raise PatternError(
            f"seconds digits say {seconds_bcd} but milliseconds-of-day {ms_of_day} "
            f"implies {(ms_of_day // 1000) % 60}: the block is corrupted"
        )

    # Everything above worked in the cropped neighbourhood's coordinates.  Shift
    # back once, here, so every reported position is in the captured frame's own
    # coordinates.
    ox += x0
    oy += y0

    colour = None
    if img.ndim == 3:
        src = img[:, :, :3]
        cx0 = int(round(ox + PAY_COL0 * cw_ref))
        cy0 = int(round(oy + COLOUR_ROW * ch))
        cx1 = min(src.shape[1], int(round(ox + (PAY_COL0 + 1) * cw_ref)))
        cy1 = min(src.shape[0], int(round(oy + (COLOUR_ROW + 1) * ch)))
        if cx1 > cx0 and cy1 > cy0:
            patch = src[cy0:cy1, cx0:cx1].reshape(-1, 3).astype(np.float64).mean(axis=0)
            colour = tuple(int(round(v)) for v in patch)

    return Decoded(
        counter=counter,
        phase=phase,
        utc_ms=day * MS_MOD + ms_of_day,
        day=day,
        ms_of_day=ms_of_day,
        check=check,
        seconds_bcd=seconds_bcd,
        mirror_ok=mirror_ok,
        check_doubled_ok=(chk_low == (expect_chk & 0x1F) and check == expect_chk),
        seconds_doubled_ok=seconds_bcd == seconds_dup,
        origin_px=(ox, oy),
        cell_px=cw_ref,
        marks=tuple(seen),
        margin=min(margins) if margins else 0.0,
        colour=colour,
        box_px=(int(round(ox)), int(round(oy)),
                int(round(ox + GRID_COLS * cw_ref)), int(round(oy + GRID_ROWS * ch))),
        raw={"ramp": [round(v, 1) for v in ramp_vals],
             "ramp_mark": round(ramp_mark, 1),
             "phase_fit_err": round(best_err or 0.0, 2),
             "counter_lo": counter_lo, "counter_hi": counter_hi,
             "day": day},
    )


def drop_count(prev: int, cur: int) -> int:
    """Frames between two decoded counters, with the 16-bit wrap handled.

    Zero means a duplicate (the capture handed back the same frame); greater than
    one means the path dropped ``n - 1`` frames.
    """
    return (cur - prev) % COUNTER_MOD
