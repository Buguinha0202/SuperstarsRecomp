#!/usr/bin/env python3
"""Extracts official Mario Party Superstars launcher artwork (logo.png, bg_startup.jpg, bg_01..05.jpg)
directly from the player's own RomFS (Archive/hsmn00.nx.bea and Archive/hsmn01.nx.bea).

Usage:
    extract_mps_art.py <romfs_dir> <out_dir> [--decoder <path_to_mps_art_decode>]
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile

try:
    import zstandard
except ImportError as e:
    raise SystemExit(f"error: zstandard is required to extract launcher art ({e})")

HERE = os.path.dirname(os.path.abspath(__file__))
WIN = os.name == "nt"

TARGETS = {
    "hsmn01.nx.bea": {
        "hsmn01_title_logo_useu^u": ("logo.png", True),
        "hsmn01_BD01^w": ("bg_01.jpg", False),
        "hsmn01_BD02^w": ("bg_02.jpg", False),
        "hsmn01_BD03^w": ("bg_03.jpg", False),
        "hsmn01_BD04^w": ("bg_04.jpg", False),
        "hsmn01_BD05^w": ("bg_05.jpg", False),
    },
    "hsmn00.nx.bea": {
        "hsmn00_startup_us^_A": ("bg_startup.jpg", False),
    },
}


def find_decoder(explicit=None):
    exe = "mps_art_decode.exe" if WIN else "mps_art_decode"
    candidates = [
        explicit,
        os.environ.get("NX_ART_DECODER"),
        os.path.join(HERE, exe),
        os.path.join(os.path.dirname(HERE), exe),
        shutil.which(exe),
    ]
    for c in candidates:
        if c and os.path.isfile(c):
            return c
    return None


def extract_art(romfs_dir, out_dir, decoder):
    arc_dir = os.path.join(romfs_dir, "Archive")
    if not os.path.isdir(arc_dir):
        raise SystemExit(f"error: Archive folder not found in {romfs_dir}")
    os.makedirs(out_dir, exist_ok=True)
    dctx = zstandard.ZstdDecompressor()
    saved = 0

    with tempfile.TemporaryDirectory(prefix="mps_art_") as tmp:
        for bea_name, wanted in TARGETS.items():
            bea_path = os.path.join(arc_dir, bea_name)
            if not os.path.isfile(bea_path):
                continue
            with open(bea_path, "rb") as f:
                data = f.read()
            pos = 0
            found = set()
            while len(found) < len(wanted):
                i = data.find(b"\x28\xb5\x2f\xfd", pos)
                if i < 0:
                    break
                pos = i + 4
                try:
                    dec = dctx.decompress(data[i:], max_output_size=64 * 1024 * 1024)
                except Exception:
                    continue
                bntx_pos = 0
                while True:
                    bntx = dec.find(b"BNTX\x00\x00\x00\x00", bntx_pos)
                    if bntx < 0:
                        break
                    bntx_pos = bntx + 8
                    nxt = dec.find(b"BNTX\x00\x00\x00\x00", bntx + 8)
                    bi = dec.find(b"BRTI", bntx)
                    while bi >= 0 and (nxt < 0 or bi < nxt):
                        if bi + 0x78 > len(dec):
                            break
                        noff = struct.unpack_from("<Q", dec, bi + 0x60)[0]
                        tname = ""
                        if 0 < noff < len(dec) - bntx - 4:
                            nlen = struct.unpack_from("<H", dec, bntx + noff)[0]
                            if 0 < nlen < 128:
                                tname = dec[bntx + noff + 2:bntx + noff + 2 + nlen].decode("utf-8", errors="ignore")
                        if tname in wanted and tname not in found:
                            w, h, _ = struct.unpack_from("<III", dec, bi + 0x24)
                            fmt = struct.unpack_from("<I", dec, bi + 0x1C)[0]
                            tlayout = struct.unpack_from("<I", dec, bi + 0x34)[0]
                            img_size = struct.unpack_from("<I", dec, bi + 0x50)[0]
                            mip_ptr_off = struct.unpack_from("<Q", dec, bi + 0x70)[0]
                            mip0_off = struct.unpack_from("<Q", dec, bntx + mip_ptr_off)[0]
                            raw_bytes = dec[bntx + mip0_off:bntx + mip0_off + img_size]

                            out_name, crop = wanted[tname]
                            raw_path = os.path.join(tmp, out_name + ".bin")
                            dest_path = os.path.join(out_dir, out_name)
                            with open(raw_path, "wb") as rf:
                                rf.write(raw_bytes)
                            cmd = [decoder, raw_path, dest_path, str(w), str(h), hex(fmt), hex(tlayout)]
                            if crop:
                                cmd.append("--crop")
                            subprocess.run(cmd, check=True)
                            print(f"art: saved {out_name} ({w}x{h})", flush=True)
                            found.add(tname)
                            saved += 1
                        bi = dec.find(b"BRTI", bi + 4)

    print(f"art: extracted {saved} launcher images to {out_dir}", flush=True)
    return saved


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("romfs")
    ap.add_argument("out_dir")
    ap.add_argument("--decoder", default=None)
    a = ap.parse_args()
    dec = find_decoder(a.decoder)
    if not dec:
        raise SystemExit("error: mps_art_decode helper not found")
    n = extract_art(a.romfs, a.out_dir, dec)
    return 0 if n > 0 else 1


if __name__ == "__main__":
    sys.exit(main())
