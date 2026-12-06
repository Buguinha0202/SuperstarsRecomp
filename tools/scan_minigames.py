#!/usr/bin/env python3
"""Static scanner for Mario Party Superstars NRO modules (boards, modes, and 105 minigames).

Verifies:
  1. Every NRO's 16-byte build_id in romfs/nro/NX_Release/*.nro is compiled and registered in the
     NRO DLL/SO libraries (mps_nros / mps_minigames_*).
  2. Every undefined (imported) symbol in each NRO resolves to either an NX_HLE(...) handler in
     runtime/src/ or an exported symbol in ExeFS (rtld, main, subsdk0, subsdk1, sdk).
"""
import argparse
import collections
import glob
import os
import re
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, REPO)

from recomp import nso  # noqa: E402


def collect_hle_symbols(runtime_src_dir: str) -> set[str]:
    syms = set()
    pat = re.compile(r'NX_HLE\(\s*"([^"]+)"')
    for root, _, files in os.walk(runtime_src_dir):
        for fn in files:
            if not fn.endswith((".cpp", ".c", ".cc", ".h")):
                continue
            p = os.path.join(root, fn)
            try:
                txt = open(p, "r", encoding="utf-8", errors="ignore").read()
            except OSError:
                continue
            syms.update(pat.findall(txt))
    return syms


def collect_exefs_exports(exefs_dir: str) -> set[str]:
    exports = set()
    for name in ("rtld", "main", "subsdk0", "subsdk1", "sdk"):
        p = os.path.join(exefs_dir, name)
        if not os.path.isfile(p):
            continue
        mod = nso.load(p, name=name)
        for s in mod.symbols:
            if not s.imported and s.name:
                exports.add(s.name)
    return exports


def collect_compiled_nro_blobs(build_dir: str) -> list[tuple[str, bytes]]:
    blobs = []
    if not os.path.isdir(build_dir):
        return blobs
    pats = ("mps_nros.dll", "mps_minigames*.dll", "libmps_nros.so", "libmps_minigames*.so")
    seen = set()
    for pat in pats:
        for p in sorted(glob.glob(os.path.join(build_dir, pat))):
            if p in seen or not os.path.isfile(p):
                continue
            seen.add(p)
            blobs.append((os.path.basename(p), open(p, "rb").read()))
    return blobs


def main():
    default_exefs = os.path.join(REPO, "private", "mps", "extract", "exefs")
    default_romfs = os.path.join(REPO, "private", "mps", "extract", "romfs")
    default_build = r"C:\mps_build" if os.path.isdir(r"C:\mps_build") else os.path.join(REPO, "private", "mps", "game")

    ap = argparse.ArgumentParser(description="Static health check across all MPS NRO minigames & modules.")
    ap.add_argument("--exefs", default=default_exefs)
    ap.add_argument("--romfs", default=default_romfs)
    ap.add_argument("--build-dir", default=default_build)
    a = ap.parse_args()

    nro_dir = os.path.join(a.romfs, "nro", "NX_Release")
    nro_paths = sorted(glob.glob(os.path.join(glob.escape(nro_dir), "*.nro")))
    if not nro_paths:
        raise SystemExit(f"No .nro files found in {nro_dir}")

    hle_syms = collect_hle_symbols(os.path.join(REPO, "runtime", "src"))
    exefs_exports = collect_exefs_exports(a.exefs)
    known_syms = hle_syms | exefs_exports
    blobs = collect_compiled_nro_blobs(a.build_dir)

    print(f"HLE symbols registered : {len(hle_syms)}")
    print(f"ExeFS exported symbols : {len(exefs_exports)}")
    print(f"Compiled NRO libs found: {len(blobs)} ({', '.join(name for name, _ in blobs) or 'none'})")
    print(f"Scanning {len(nro_paths)} NROs in {nro_dir}...\n")

    missing_dll_nros = []
    missing_syms = collections.defaultdict(list)
    total_imports = 0
    minigame_count = 0

    for p in nro_paths:
        stem = os.path.splitext(os.path.basename(p))[0]
        if stem.startswith("hsmg"):
            minigame_count += 1
        raw = open(p, "rb").read(0x60)
        bid = raw[0x40:0x50] if len(raw) >= 0x50 else b""
        if blobs and bid:
            if not any(bid in blob for _, blob in blobs):
                missing_dll_nros.append((stem, bid.hex()))

        mod = nso.load(p, name=stem)
        for s in mod.symbols:
            if s.imported and s.name:
                total_imports += 1
                if s.name not in known_syms:
                    missing_syms[s.name].append(stem)

    print(f"Total NROs checked     : {len(nro_paths)} ({minigame_count} minigames hsmg*)")
    print(f"Total imported symbols : {total_imports}")
    if blobs:
        print(f"Registered in DLL/SO   : {len(nro_paths) - len(missing_dll_nros)}/{len(nro_paths)}")
    if missing_dll_nros:
        print("\nMISSING from compiled NRO DLLs/SOs:")
        for stem, bid_hex in missing_dll_nros:
            print(f"  - {stem} ({bid_hex})")

    if missing_syms:
        print(f"\nUNRESOLVED imported symbols: {len(missing_syms)}")
        for sym, stems in sorted(missing_syms.items(), key=lambda kv: (-len(kv[1]), kv[0])):
            sample = ", ".join(stems[:8]) + (f", ... (+{len(stems) - 8})" if len(stems) > 8 else "")
            print(f"  - {sym}  [{len(stems)} NRO(s): {sample}]")
    else:
        print("\nALL imported symbols across all NROs resolved cleanly (0 missing)!")

    return 1 if (missing_dll_nros or missing_syms) else 0


if __name__ == "__main__":
    sys.exit(main())
