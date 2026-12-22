#!/usr/bin/env python3
"""Unit test for intra-module PLT and defined setjmp interception in recomp."""
from pathlib import Path
import sys
import types

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from recomp import nso, emit


def test_plt_imports_includes_defined_jump_slot():
    # Symbol 0 is empty placeholder; 1 is defined setjmp; 2 is imported setjmp.
    syms = [
        nso.Symbol(name="", value=0, size=0, type=0, bind=0, shndx=nso.SHN_UNDEF),
        nso.Symbol(name="setjmp", value=0x520FB4, size=0, type=nso.STT_FUNC, bind=1, shndx=1),
        nso.Symbol(name="setjmp", value=0, size=0, type=nso.STT_FUNC, bind=1, shndx=nso.SHN_UNDEF),
    ]
    assert not syms[1].imported
    assert syms[2].imported

    relocs = [
        # Intra-module JUMP_SLOT to defined setjmp: MUST be included.
        nso.Reloc(offset=0xC6A5C8, type=nso.R_AARCH64_JUMP_SLOT, sym=1, addend=0),
        # Imported JUMP_SLOT to setjmp: MUST be included.
        nso.Reloc(offset=0xC6A5D0, type=nso.R_AARCH64_JUMP_SLOT, sym=2, addend=0),
        # Defined non-JUMP_SLOT relocations: MUST be ignored.
        nso.Reloc(offset=0xC6A5D8, type=nso.R_AARCH64_ABS64, sym=1, addend=0),
        nso.Reloc(offset=0xC6A5E0, type=nso.R_AARCH64_GLOB_DAT, sym=1, addend=0),
        # Imported GLOB_DAT: MUST be included.
        nso.Reloc(offset=0xC6A5E8, type=nso.R_AARCH64_GLOB_DAT, sym=2, addend=0),
    ]

    mod = nso.Module(
        name="synthetic_sdk",
        image=bytearray(0x1000),
        text=(0, 0x1000),
        ro=(0, 0),
        data=(0, 0),
        bss=(0, 0),
        symbols=syms,
        relocs=relocs,
    )

    got = nso.plt_imports(mod)
    assert got.get(0xC6A5C8) == "setjmp", f"missing intra-module JUMP_SLOT: {got}"
    assert got.get(0xC6A5D0) == "setjmp", f"missing imported JUMP_SLOT: {got}"
    assert 0xC6A5D8 not in got, f"unexpected defined ABS64 in plt_imports: {got}"
    assert 0xC6A5E0 not in got, f"unexpected defined GLOB_DAT in plt_imports: {got}"
    assert got.get(0xC6A5E8) == "setjmp", f"missing imported GLOB_DAT: {got}"


def test_emitter_setjmp_addrs_includes_plt_and_names():
    fake_an = types.SimpleNamespace(
        module=None,
        functions=[],
        plt={
            0x575570: "setjmp",
            0x575580: "_setjmp",
            0x575590: "memcpy",
        },
        names={
            0x520FB4: "setjmp",
            0x520FC0: "__setjmp",
            0x520FD0: "strlen",
        },
    )
    e = emit.Emitter(fake_an, prefix="sdk")
    assert e.setjmp_addrs == {0x575570, 0x575580, 0x520FB4, 0x520FC0}, f"unexpected setjmp_addrs: {e.setjmp_addrs}"


if __name__ == "__main__":
    test_plt_imports_includes_defined_jump_slot()
    test_emitter_setjmp_addrs_includes_plt_and_names()
    print("recomp_setjmp_test: all checks passed")
