#!/usr/bin/env python3
"""Extract all unique Maxwell shader stages and program catalog from Mario Party Superstars RomFS (.nx.bea)."""
import argparse
import concurrent.futures
import glob
import hashlib
import os
import struct
import sys
import zstandard

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, REPO)
from tools.maxwell import containers

CATALOG_MAGIC = b"WONSHD01"


def iter_bea_files(bea_path, dctx):
    d = open(bea_path, "rb").read()
    if len(d) < 0x48 or d[:4] != b"SCNE":
        return
    fc, arr_off = struct.unpack_from("<QQ", d, 0x20)
    for i in range(fc):
        asst_off = struct.unpack_from("<Q", d, arr_off + i * 8)[0]
        if asst_off + 0x30 > len(d) or d[asst_off:asst_off + 4] != b"ASST":
            continue
        flags, align_log2, csize = struct.unpack_from("<HHI", d, asst_off + 0x10)
        usize, doff, noff = struct.unpack_from("<QQQ", d, asst_off + 0x18)
        nlen = struct.unpack_from("<H", d, noff)[0]
        name = d[noff + 2:noff + 2 + nlen].decode("utf-8", "replace")
        ext = os.path.splitext(name)[1].lower()
        # Skip pure audio/texture/font/script assets that never embed Maxwell shaders, but keep all shader,
        # layout, VFXB/particle (.ptcl/.vfxb/.xml/.lyt), and unknown binary archives.
        if ext in (".bntx", ".bfstm", ".bfwav", ".bfsar", ".bfgrp", ".ttf", ".otf", ".msbt", ".byml", ".csv", ".txt", ".json"):
            continue
        raw = d[doff:doff + csize]
        if raw[:4] == b"\x28\xb5\x2f\xfd":
            try:
                dec = dctx.decompress(raw, max_output_size=usize)
            except Exception as e:
                print(f"warn: decompress failed {bea_path}::{name}: {e}", file=sys.stderr)
                continue
        else:
            dec = raw
        if b"BNSH\x00\x00\x00\x00" not in dec and b"FSHA    " not in dec and b"VFXB    " not in dec:
            continue
        yield name, dec


def open_any_containers(data, label):
    """Open standard containers, or find all embedded FSHA/BNSH/VFXB blocks (including minigame VFX/particles)."""
    results = []
    root = containers.open_blob(data, 0, len(data), label)
    if root is not None:
        results.append((root, data))
    # Always scan all embedded BNSH\0\0\0\0 blocks as well (covers BEZSHAPK, VFXB particles/clouds, layouts, etc.).
    pos = 0
    while True:
        off = data.find(b"BNSH\x00\x00\x00\x00", pos)
        if off < 0:
            break
        try:
            sub = containers.parse_bnsh(data, off, f"{label}@{off:#x}")
            if sub is not None:
                results.append((sub, data))
        except Exception:
            pass
        pos = off + 8
    return results


def _scan_bea_programs(bea_info):
    rel_bp, bp = bea_info
    dctx = zstandard.ZstdDecompressor()
    progs = []
    for name, dec in iter_bea_files(bp, dctx):
        label = f"{rel_bp}/{name}"
        for root, blob in open_any_containers(dec, label):
            for node in containers.walk(root):
                for _, program_stages in node.programs:
                    sigs = []
                    for st in program_stages:
                        if st.problems:
                            continue
                        sid = {"vertex": 1, "pixel": 2, "compute": 3}.get(st.kind)
                        if sid is None:
                            continue
                        ctrl = blob[st.ctrl_off:st.ctrl_off + st.ctrl_size]
                        shared = struct.unpack_from("<I", ctrl, 0x754)[0] if len(ctrl) >= 0x758 else 0
                        local = (
                            struct.unpack_from("<3I", ctrl, 0x748)
                            if st.kind == "compute" and len(ctrl) >= 0x754
                            else (1, 1, 1)
                        )
                        sigs.append((st.hash, sid, shared, *local))
                    if sigs:
                        progs.append(sigs)
    return progs


def write_program_catalog(romfs, output_path, workers=None):
    """Write deterministic WONSHD01 shader_programs.bin from all .nx.bea containers in RomFS."""
    beas = sorted(glob.glob(os.path.join(glob.escape(romfs), "**", "*.bea"), recursive=True))
    items = [(os.path.relpath(bp, romfs).replace("\\", "/"), bp) for bp in beas]
    total = len(items)
    stages = []
    stage_index = {}
    programs = set()
    max_workers = workers or min(8, max(1, (os.cpu_count() or 2) - 1))

    os.makedirs(os.path.dirname(os.path.abspath(output_path)), exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as pool:
        for done, progs in enumerate(pool.map(_scan_bea_programs, items), 1):
            for sigs in progs:
                refs = []
                for sig in sigs:
                    idx = stage_index.get(sig)
                    if idx is None:
                        idx = len(stages)
                        stage_index[sig] = idx
                        stages.append(sig)
                    refs.append(idx)
                if refs:
                    programs.add(tuple(refs))
            if done % 20 == 0 or done == total:
                frac = done / max(1, total)
                print(f"progress {frac:.3f} Scanning shader catalog ({done}/{total} archives)", flush=True)

    ordered_programs = sorted(programs)
    tmp = output_path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(CATALOG_MAGIC)
        f.write(struct.pack("<II", len(ordered_programs), len(stages)))
        for digest, stage, shared, x, y, z in stages:
            f.write(bytes.fromhex(digest))
            f.write(struct.pack("<B5xIIII", stage, shared, x, y, z))
        for refs in ordered_programs:
            f.write(struct.pack("<I", len(refs)))
            f.write(struct.pack("<%dI" % len(refs), *refs))
    os.replace(tmp, output_path)
    print(
        f"Shader program catalog: {len(ordered_programs)} programs, {len(stages)} stage variants, "
        f"{os.path.getsize(output_path) >> 10} KiB -> {output_path}",
        flush=True,
    )


def main():
    ap = argparse.ArgumentParser(description="Extract Maxwell shaders and/or shader_programs.bin for MPS.")
    ap.add_argument("--catalog-only", action="store_true", help="Only build shader_programs.bin from RomFS")
    ap.add_argument("--catalog", help="Optional output path for shader_programs.bin during full extraction")
    ap.add_argument("romfs", help="Path to extracted MPS RomFS")
    ap.add_argument("output", help="Output folder (or shader_programs.bin path when --catalog-only is set)")
    args = ap.parse_args()

    romfs = os.path.abspath(args.romfs)
    out_arg = os.path.abspath(args.output)
    if args.catalog_only:
        write_program_catalog(romfs, out_arg)
        return

    out_root = out_arg
    os.makedirs(out_root, exist_ok=True)
    dctx = zstandard.ZstdDecompressor()

    out_dir = os.path.join(out_root, "romfs")
    os.makedirs(out_dir, exist_ok=True)

    seen_code = set()
    seen_ctrl = set()
    rows = []
    total_stages = 0
    bad_stages = 0
    beas = sorted(glob.glob(os.path.join(glob.escape(romfs), "**", "*.bea"), recursive=True))
    print(f"Scanning {len(beas)} .bea archives...", flush=True)

    for bp in beas:
        rel_bp = os.path.relpath(bp, romfs).replace("\\", "/")
        for name, dec in iter_bea_files(bp, dctx):
            label = f"{rel_bp}/{name}"
            for root, blob in open_any_containers(dec, label):
                for st in containers.all_stages(root):
                    total_stages += 1
                    if st.problems:
                        bad_stages += 1
                        continue
                    code = bytes(blob[st.code_off:st.code_off + st.code_size])
                    ctrl = bytes(blob[st.ctrl_off:st.ctrl_off + st.ctrl_size])
                    h = st.hash
                    ch = hashlib.sha1(ctrl).hexdigest()[:16]
                    cf = f"ctrl_{ch}.bin"
                    if h not in seen_code:
                        seen_code.add(h)
                        open(os.path.join(out_dir, f"code_{h}.bin"), "wb").write(code)
                        if ch not in seen_ctrl:
                            seen_ctrl.add(ch)
                            open(os.path.join(out_dir, cf), "wb").write(ctrl)
                        rows.append(
                            f"{st.id}\t{st.kind}\t{st.code_off:#x}\t{st.code_size:#x}\t"
                            f"{st.ctrl_off:#x}\t{st.ctrl_size:#x}\t{st.start:#x}\t{st.length:#x}\t"
                            f"{st.const_off:#x}\t{st.const_size:#x}\t{h}\tcode_{h}.bin\t{cf}\n"
                        )

    with open(os.path.join(out_dir, "manifest.tsv"), "w", newline="\n") as mf:
        mf.write("id\tstage\tcode_off\tcode_size\tctrl_off\tctrl_size\tprogram_start\tprogram_bytes\t"
                 "const_off\tconst_size\tcode_sha1_16\tcode_file\tctrl_file\n")
        mf.writelines(rows)

    print(f"RomFS done: {total_stages} stages ({bad_stages} skipped), {len(seen_code)} unique code blocks -> {out_dir}", flush=True)
    catalog_out = os.path.abspath(args.catalog) if args.catalog else os.path.join(out_root, "shader_programs.bin")
    write_program_catalog(romfs, catalog_out)


if __name__ == "__main__":
    main()
