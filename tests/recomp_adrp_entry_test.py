#!/usr/bin/env python3
"""Unit test for _adrp_add_code_pointers() in recomp/analysis.py."""

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from recomp import analysis


class _FakeAnalysis:
    def __init__(self, insns, plt=None):
        self.insns = insns
        self.plt = plt or {}


def test_adrp_add_code_pointers():
    t0 = 0x1000
    text_end = 0x2000
    insns = {
        # Case 1: valid adrp+add forming a function pointer to leaf at 0x1040
        0x1000: ("adrp", "x1, #0x1000"),
        0x1004: ("add", "x1, x1, #0x40"),
        0x1008: ("bl", "#0x1080"),
        # Case 2: adrp+add followed by jump-table add (sxtw #2) -> must NOT seed 0x1050
        0x1010: ("adrp", "x2, #0x1000"),
        0x1014: ("add", "x2, x2, #0x50"),
        0x1018: ("add", "x8, x2, w0, sxtw #2"),
        0x101c: ("br", "x8"),
        # Case 3: adrp+add followed by ldr from [x3] -> must NOT seed 0x1060
        0x1020: ("adrp", "x3, #0x1000"),
        0x1024: ("add", "x3, x3, #0x60"),
        0x1028: ("ldr", "x4, [x3]"),
        # Case 4: adrp clobbered before add -> must NOT seed 0x1070
        0x1030: ("adrp", "x5, #0x1000"),
        0x1034: ("mov", "x5, x0"),
        0x1038: ("add", "x5, x5, #0x70"),
        # Target instructions
        0x1040: ("ldp", "x8, x9, [x1, #8]"),
        0x1044: ("ret", ""),
        0x1050: ("nop", ""),
        0x1060: ("nop", ""),
        0x1070: ("nop", ""),
        0x1080: ("ret", ""),
    }
    an = _FakeAnalysis(insns)
    got = analysis._adrp_add_code_pointers(an, insns, t0, text_end)
    assert 0x1040 in got, f"expected 0x1040 in {sorted(hex(x) for x in got)}"
    assert 0x1050 not in got, f"unexpected jump-table anchor 0x1050 in {sorted(hex(x) for x in got)}"
    assert 0x1060 not in got, f"unexpected data-load target 0x1060 in {sorted(hex(x) for x in got)}"
    assert 0x1070 not in got, f"unexpected clobbered target 0x1070 in {sorted(hex(x) for x in got)}"
    print(f"[PASS] _adrp_add_code_pointers -> {[hex(x) for x in sorted(got)]}")


if __name__ == "__main__":
    test_adrp_add_code_pointers()
    print("ALL RECOMP ADRP ENTRY TESTS PASSED")
