#!/usr/bin/env python3
"""Extract all unique Maxwell shader stages from Mario Party Superstars RomFS (.nx.bea) and ExeFS."""
import glob
import hashlib
import os
import re
import struct
import sys
import zstandard

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, REPO)
from tools.maxwell import containers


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
        if ext not in (".bfsha", ".bnsh", ".bnbshpk", ".xml", ".lyt", ".sharcb"):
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
        yield name, dec


def open_any_containers(data, label):
    """Open standard containers, or find embedded FSHA/BNSH/VFXB inside BEZSHAPK or similar wrappers."""
    root = containers.open_blob(data, 0, len(data), label)
    if root is not None:
        return [(root, data)]
    results = []
    # BEZSHAPK or other wrapper: locate embedded FSHA / BNSH / VFXB headers
    for magic in (b"FSHA    ", b"BNSH\0\0\0\0", b"VFXB    "):
        pos = 0
        while True:
            off = data.find(magic, pos)
            if off < 0:
                break
            if magic != b"VFXB    " and (off + 0x20 > len(data) or struct.unpack_from("<H", data, off + 0x0C)[0] != 0xFEFF):
                pos = off + 4
                continue
            try:
                sub = containers.open_blob(data, off, len(data) - off, f"{label}@{off:#x}")
                if sub is not None:
                    results.append((sub, data))
                    fsize = struct.unpack_from("<I", data, off + 0x1C)[0]
                    pos = off + max(fsize, 0x20)
                    continue
            except Exception:
                pass
            pos = off + 4
        if results and magic == b"FSHA    ":
            break
    return results


def main():
    romfs = os.path.abspath(sys.argv[1])
    out_root = os.path.abspath(sys.argv[2])
    os.makedirs(out_root, exist_ok=True)
    dctx = zstandard.ZstdDecompressor()

    out_dir = os.path.join(out_root, "romfs")
    os.makedirs(out_dir, exist_ok=True)

    seen_code = set()
    seen_ctrl = set()
    rows = []
    total_stages = 0
    bad_stages = 0
    beas = sorted(glob.glob(os.path.join(romfs, "**", "*.bea"), recursive=True))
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


if __name__ == "__main__":
    main()
