# tests/backscreen/test_host_rate_gate.py
"""Per-picture rate limiting (``link_picture_gate`` in ``link_proto.c``).

The phone pushes one picture as 6 bands of 40 rows, all within a couple of
milliseconds, then the next picture ~230 ms later. Before this gate existed the
firmware applied ``link_rate_allow`` to *every* band, so at the default cap only
the first band of each picture was ever admitted and the rest of the panel never
updated.

These tests pin the intended contract through the C implementation:

* the cap counts **pictures**, not bands;
* when a picture is rejected, every one of its bands is rejected too;
* a band whose ``y0`` is not greater than the previous band's starts a new
  picture (the phone may send a single full-height band, or rewind);
* a cap of 0 pauses streaming entirely (low battery).
"""

from __future__ import annotations

import sys
from pathlib import Path

_HERE = Path(__file__).resolve().parent
if str(_HERE) not in sys.path:
    sys.path.insert(0, str(_HERE))

from hostkit import needs_cc, run  # noqa: E402  (shared kit, see hostkit.py)

# One picture as the web page sends it: bands at y0 = 20, 60, ... 220 (6 x 40 rows).
PICTURE = [20 + 40 * i for i in range(6)]


def _bands(link_runner, cap, spec):
    """``spec`` is a list of ``(y0, dt_ms)``; returns [(admitted, new_picture)]."""
    out = run(link_runner, "bands", str(cap), *[f"{y0}:{dt}" for y0, dt in spec])
    tokens = out.split()
    assert len(tokens) == len(spec), out
    result = []
    for token in tokens:
        assert len(token) == 2 and token[0] in "AR" and token[1] in "N-", token
        result.append((token[0] == "A", token[1] == "N"))
    return result


def _picture(gap_ms):
    """Bands of one picture; the first band is ``gap_ms`` after the previous one."""
    return [(y0, gap_ms if i == 0 else 2) for i, y0 in enumerate(PICTURE)]


@needs_cc
def test_whole_picture_passes_at_default_cap(link_runner):
    # 8 pictures per second is under the 10 fps cap: everything must get through.
    spec = []
    for i in range(3):
        spec += _picture(0 if i == 0 else 125)
    result = _bands(link_runner, 10, spec)
    assert all(admitted for admitted, _ in result)
    assert [new for _, new in result].count(True) == 3


@needs_cc
def test_rejected_picture_drops_every_band(link_runner):
    # Two pictures only 20 ms apart at a 10 fps cap: the second must vanish whole.
    spec = _picture(0) + _picture(20)
    result = _bands(link_runner, 10, spec)
    admitted = [a for a, _ in result]
    assert admitted[: len(PICTURE)] == [True] * len(PICTURE)
    assert admitted[len(PICTURE):] == [False] * len(PICTURE), result


@needs_cc
def test_cap_counts_pictures_not_bands(link_runner):
    # 20 pictures 125 ms apart = 8 fps, i.e. 280 bands in ~2.5 s. A band-counting
    # limiter would admit only ~25 bands here; a picture-counting one admits all 20.
    spec = []
    for i in range(20):
        spec += _picture(0 if i == 0 else 125)
    result = _bands(link_runner, 10, spec)
    assert all(admitted for admitted, _ in result)
    assert sum(1 for _, new in result if new) == 20


@needs_cc
def test_single_band_pictures_are_rate_limited(link_runner):
    # A full-height band (one band per picture) must still respect the cap. The
    # gate holds the pending slot, so a rejected probe does not push it back:
    # t=0 admit (next slot 100 ms), t=40 reject, t=80 reject, t=120 admit.
    spec = [(20, 0), (20, 40), (20, 40), (20, 40)]
    result = _bands(link_runner, 10, spec)
    assert [a for a, _ in result] == [True, False, False, True], result


@needs_cc
def test_rewind_starts_a_new_picture(link_runner):
    # Overlapping/descending y0 means a new frame even if it looks like a tail band.
    spec = [(200, 0), (220, 2), (20, 2)]
    result = _bands(link_runner, 10, spec)
    assert [new for _, new in result] == [True, False, True], result
    assert [a for a, _ in result] == [True, True, False], result


@needs_cc
def test_cap_zero_pauses_streaming(link_runner):
    result = _bands(link_runner, 0, _picture(0))
    assert not any(admitted for admitted, _ in result)


@needs_cc
def test_picture_gate_matches_reference_pacing(link_runner):
    # 12 pictures 100 ms apart at 10 fps: every picture is exactly on the boundary
    # and must be admitted (the gate advances by the interval, not by "now").
    spec = []
    for i in range(12):
        spec += _picture(0 if i == 0 else 100)
    result = _bands(link_runner, 10, spec)
    assert all(admitted for admitted, _ in result)
