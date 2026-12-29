#!/usr/bin/env python3
"""Sets up Mario Party Superstars from the player's own files: everything the program needs that it cannot ship,
in the data root. Runs headless for RecompLauncher's prepare step or from the in-app launcher.

    setup_game.py setup --input <game.nsp|game.xci|folder> [--keys <prod.keys>] [--data-root DIR] [--jobs N]
    setup_game.py setup --exefs <dir> --romfs <dir> [--data-root DIR] [--romfs-mode copy|link] [--jobs N]
    setup_game.py check --input <...> | (--exefs <dir> --romfs <dir>) [--data-root DIR]   exit 0: ready, 10: needs setup

Steps (each skipped when inputs/tools haven't changed since <data root>/setup-state.txt):
    0. extract    If --input is .nsp/.xci: unpack Program NCA into extract/{exefs,romfs} via nstool
    1. analysis   ExeFS main, subsdk0, subsdk1, sdk as flat images (tools/nso2bin.py) -> analysis/*.bin
    2. romfs      RomFS copied or linked (--romfs-mode link)                          -> extract/romfs/
    3. shaders    MPS shaders extracted (.nx.bea + ExeFS) and translated to SPIR-V    -> spirv/
    4. font       Controller-button font over a system font (optional)                -> fonts/shared_5.ttf
    5. code       Game libraries (mps_game.dll + mps_nros.dll + mps_minigames_*.dll)  -> game/

Progress: "progress <0..1> <what>" lines (RecompLauncher's prepare protocol); exit 0 on success.
"""
import argparse
import glob
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gamebuild  # noqa: E402

ROOT = gamebuild.Kit().root
TOOLS = os.path.join(ROOT, "tools") if os.path.isdir(os.path.join(ROOT, "tools")) else HERE
WIN = os.name == "nt"
EXIT_NEEDS_SETUP = 10
STEPS = (
    ("analysis", 0.02),
    ("romfs", 0.12),
    ("art", 0.02),
    ("shaders", 0.30),
    ("font", 0.01),
    ("code", 0.53),
)


def say(fraction, what):
    gamebuild.progress(fraction, what)


def h_files(paths, extra=b""):
    h = hashlib.sha256(extra)
    for p in paths:
        if not os.path.isfile(p):
            continue
        h.update(os.path.basename(p).encode() + b"\0")
        with open(p, "rb") as f:
            h.update(f.read().replace(b"\r\n", b"\n"))
    return h.hexdigest()[:32]


def romfs_fingerprint(romfs):
    h = hashlib.sha256()
    n = total = 0
    for base, dirs, files in os.walk(romfs):
        dirs.sort()
        for f in sorted(files):
            p = os.path.join(base, f)
            s = os.path.getsize(p)
            h.update(f"{os.path.relpath(p, romfs)}\0{s}\n".replace("\\", "/").encode())
            n, total = n + 1, total + s
    return h.hexdigest()[:32], n, total


def system_font():
    if WIN:
        paths = [os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts", f)
                 for f in ("arial.ttf", "segoeui.ttf")]
    elif sys.platform == "darwin":
        paths = ["/System/Library/Fonts/Supplemental/Arial.ttf",
                 "/System/Library/Fonts/SFNS.ttf",
                 "/Library/Fonts/Arial.ttf"]
    else:
        paths = ["/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                 "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
                 "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                 "/usr/share/fonts/TTF/DejaVuSans.ttf",
                 "/usr/share/fonts/noto/NotoSans-Regular.ttf"]
        fc_match = shutil.which("fc-match")
        if fc_match:
            try:
                result = subprocess.run([fc_match, "--format=%{file}", "DejaVu Sans"],
                                        capture_output=True, text=True, timeout=5, check=False)
                match = result.stdout.strip()
                if result.returncode == 0 and match:
                    paths.insert(0, match)
            except (OSError, subprocess.TimeoutExpired):
                pass
    for p in paths:
        if os.path.isfile(p):
            return p
    return None


def nstool_command():
    exe = "nstool.exe" if WIN else "nstool"
    for p in (os.environ.get("NX_NSTOOL"),
              os.path.join(TOOLS, exe),
              os.path.join(ROOT, "tools", exe),
              os.path.join(HERE, "tools", exe),
              shutil.which(exe)):
        if p and os.path.isfile(p):
            if not WIN and not os.access(p, os.X_OK):
                try:
                    os.chmod(p, os.stat(p).st_mode | 0o755)
                except OSError:
                    pass
            return p
    return None


def harness_command():
    """The shader translator: a release's own build, NX_SPIRV_HARNESS, or a checkout's build."""
    exe = "spirv_harness.exe" if WIN else "spirv_harness"
    for p in (os.environ.get("NX_SPIRV_HARNESS"),
              os.path.join(ROOT, "translator", exe),
              os.path.join(ROOT, "private", "build", "spirv_harness_pub", exe)):
        if p and os.path.isfile(p):
            if not WIN and not p.endswith(".dll") and not os.access(p, os.X_OK):
                try:
                    os.chmod(p, os.stat(p).st_mode | 0o755)
                except OSError:
                    pass
            return [p] if not p.endswith(".dll") else ["dotnet", p]
    for net in ("net10.0", "net9.0", "net8.0"):
        for base in (os.path.join(ROOT, "private", "build", "spirv_harness", "bin", "Release", net),
                     os.path.join(ROOT, "tools", "maxwell", "spirv_harness", "bin", "Release", net)):
            for fname in ("spirv_harness.dll", "SpirvHarness.dll"):
                dll = os.path.join(base, fname)
                if os.path.isfile(dll) and shutil.which("dotnet"):
                    return ["dotnet", dll]
    return None


def harness_fingerprint(harness):
    """Content-based identity for the shader translator so moving/symlinking the install does not invalidate shaders."""
    if not harness:
        return ""
    mode = "dotnet" if harness[0] == "dotnet" else "native"
    bin_path = harness[-1]
    if not os.path.isfile(bin_path):
        return ""
    h = hashlib.sha256(mode.encode() + b"\0")
    if bin_path.lower().endswith(".dll"):
        paths = sorted(glob.glob(os.path.join(glob.escape(os.path.dirname(bin_path)), "*.dll")))
    else:
        paths = [bin_path]
    for p in paths:
        try:
            h.update(os.path.basename(p).encode() + b"\0")
            with open(p, "rb") as f:
                while True:
                    chunk = f.read(1 << 20)
                    if not chunk:
                        break
                    h.update(chunk)
        except OSError:
            return ""
    return f"{mode}:{h.hexdigest()[:32]}"


def pkg_signature(path, keys_path):
    st = os.stat(path)
    kst = os.stat(keys_path) if keys_path and os.path.isfile(keys_path) else None
    ksig = f"{kst.st_size}:{kst.st_mtime_ns}" if kst else "none"
    return f"{os.path.basename(path)}|{st.st_size}|{st.st_mtime_ns}|{ksig}"


def extract_switch_package(pkg_path, keys_path, extract_root):
    """Unpacks a Switch .nsp or .xci into extract_root/{exefs,romfs} using nstool and the player's own prod.keys."""
    ext = os.path.splitext(pkg_path)[1].lower()
    if ext not in (".nsp", ".xci"):
        raise SystemExit(
            f"error: unsupported game file {os.path.basename(pkg_path)} (expected .nsp, .xci, or an extracted folder)"
        )
    if not keys_path or not os.path.isfile(keys_path):
        raise SystemExit(
            "Missing prod.keys: selecting a .nsp or .xci file requires your Nintendo Switch prod.keys file."
        )
    nstool = nstool_command()
    if not nstool:
        raise SystemExit(
            "Missing nstool in game-build/tools: cannot unpack .nsp/.xci automatically in this build."
        )

    exefs_dir = os.path.join(extract_root, "exefs")
    romfs_dir = os.path.join(extract_root, "romfs")
    marker = os.path.join(extract_root, ".pkg_source.txt")
    sig = pkg_signature(pkg_path, keys_path)
    if (os.path.isfile(marker)
            and os.path.isfile(os.path.join(exefs_dir, "main"))
            and os.path.isfile(os.path.join(romfs_dir, "System.nx.bea"))):
        try:
            if open(marker, encoding="utf-8").read().strip() == sig:
                print("extract: reusing previously unpacked exefs/romfs for this package", flush=True)
                return exefs_dir, romfs_dir
        except OSError:
            pass

    tmp = os.path.join(extract_root, "_pkg_tmp")
    shutil.rmtree(tmp, ignore_errors=True)
    shutil.rmtree(exefs_dir, ignore_errors=True)
    shutil.rmtree(romfs_dir, ignore_errors=True)
    os.makedirs(tmp, exist_ok=True)
    os.makedirs(exefs_dir, exist_ok=True)
    os.makedirs(romfs_dir, exist_ok=True)

    try:
        say(0.01, f"Unpacking {os.path.basename(pkg_path)}")
        if ext == ".nsp":
            cmd = [nstool, "-t", "pfs", "-x", "/", tmp, pkg_path]
        else:
            cmd = [nstool, "-t", "xci", "-k", keys_path, "--secure", tmp, pkg_path]
        r = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
        if r.returncode != 0:
            sys.stderr.write((r.stdout or "") + (r.stderr or ""))
            raise SystemExit(
                f"Could not unpack {os.path.basename(pkg_path)}. Make sure the file is not corrupted "
                f"and your prod.keys is valid."
            )

        ncas = []
        tiks = []
        for base, _, files in os.walk(tmp):
            for f in files:
                p = os.path.join(base, f)
                fl = f.lower()
                if fl.endswith(".nca"):
                    ncas.append(p)
                elif fl.endswith(".tik"):
                    tiks.append(p)
        if not ncas:
            raise SystemExit(
                f"No .nca content found inside {os.path.basename(pkg_path)}. "
                f"Make sure you selected the Mario Party Superstars v1.0.0 base game."
            )

        # Largest NCA first: the base Program NCA (~2.5 GB) is always the largest file in the package.
        ncas.sort(key=lambda p: os.path.getsize(p), reverse=True)
        say(0.03, "Inspecting game content (NCA)")

        program_nca = None
        program_tik = None
        last_err = ""

        def inspect_nca(nca_path, tik_path=None):
            c = [nstool, "-k", keys_path]
            if tik_path:
                c += ["--tik", tik_path]
            c.append(nca_path)
            return subprocess.run(c, capture_output=True, text=True, errors="replace")

        for nca in ncas:
            res = inspect_nca(nca, None)
            out = (res.stdout or "") + "\n" + (res.stderr or "")
            # Look for matching ticket by RightsId if the NCA uses titlekey encryption.
            m_rid = re.search(r"Rights\s*Id\s*:\s*([0-9a-fA-F]{32})", out)
            chosen_tik = None
            if m_rid:
                rid = m_rid.group(1).lower()
                for t in tiks:
                    if os.path.basename(t).lower().startswith(rid):
                        chosen_tik = t
                        break
                if not chosen_tik and len(tiks) == 1:
                    chosen_tik = tiks[0]
                if chosen_tik:
                    res = inspect_nca(nca, chosen_tik)
                    out = (res.stdout or "") + "\n" + (res.stderr or "")
            elif res.returncode != 0 and tiks:
                for t in tiks:
                    res2 = inspect_nca(nca, t)
                    if res2.returncode == 0:
                        res, chosen_tik = res2, t
                        out = (res.stdout or "") + "\n" + (res.stderr or "")
                        break

            if res.returncode != 0:
                last_err = out.strip()
                continue
            if re.search(r"Content\s*Type\s*:\s*Program\b", out, re.I) or re.search(r"ProgramId\s*:\s*0x?01006fe013472000", out, re.I):
                program_nca = nca
                program_tik = chosen_tik
                break

        if not program_nca and ncas:
            # Fallback: probe the largest NCA's partition 0 in case nstool header wording differs.
            cand = ncas[0]
            for cand_tik in ([None] + tiks):
                probe_cmd = [nstool, "-k", keys_path] + (["--tik", cand_tik] if cand_tik else []) + ["--part0", exefs_dir, cand]
                pr = subprocess.run(probe_cmd, capture_output=True, text=True, errors="replace")
                if pr.returncode == 0 and os.path.isfile(os.path.join(exefs_dir, "main")):
                    program_nca = cand
                    program_tik = cand_tik
                    break

        if not program_nca:
            if last_err:
                sys.stderr.write(last_err[-2000:] + "\n")
            raise SystemExit(
                "Could not find or decrypt the Mario Party Superstars Program NCA. "
                "Make sure your prod.keys is up to date and you selected a v1.0.0, v1.1.0, or v1.1.1 base game (.nsp or .xci), "
                "not an update or DLC."
            )

        base_cmd = [nstool, "-k", keys_path]
        if program_tik:
            base_cmd += ["--tik", program_tik]

        say(0.05, "Extracting ExeFS from game package")
        r0 = subprocess.run(base_cmd + ["--part0", exefs_dir, program_nca],
                            capture_output=True, text=True, errors="replace")
        if r0.returncode != 0 or not os.path.isfile(os.path.join(exefs_dir, "main")):
            sys.stderr.write((r0.stdout or "") + (r0.stderr or ""))
            raise SystemExit(
                "Failed to extract ExeFS from the game package. Check that your prod.keys matches this dump."
            )

        say(0.07, "Extracting RomFS from game package (this may take a minute)")
        r1 = subprocess.run(base_cmd + ["--part1", romfs_dir, program_nca],
                            capture_output=True, text=True, errors="replace")
        if r1.returncode != 0 or not os.path.isfile(os.path.join(romfs_dir, "System.nx.bea")):
            sys.stderr.write((r1.stdout or "") + (r1.stderr or ""))
            raise SystemExit(
                "Failed to extract RomFS from the game package. Make sure this is Mario Party Superstars v1.0.0."
            )

        with open(marker, "w", encoding="utf-8") as f:
            f.write(sig + "\n")
        say(0.10, "Game package extracted")
        return exefs_dir, romfs_dir
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def resolve_folder_input(folder):
    folder = os.path.abspath(folder)
    exefs = os.path.join(folder, "exefs")
    romfs = os.path.join(folder, "romfs")
    if os.path.isdir(exefs) and os.path.isdir(romfs):
        return exefs, romfs
    # Also support case-insensitive folder names (ExeFS/RomFS)
    entries = {e.lower(): os.path.join(folder, e) for e in os.listdir(folder)} if os.path.isdir(folder) else {}
    if "exefs" in entries and "romfs" in entries:
        return entries["exefs"], entries["romfs"]
    raise SystemExit(
        f"error: {folder} does not contain both exefs and romfs folders "
        f"(or pick your Mario Party Superstars .nsp / .xci file directly)"
    )


class Setup:
    def __init__(self, a):
        self.data = os.path.abspath(a.data_root or gamebuild.default_data_root())
        self.input_path = os.path.abspath(a.input) if getattr(a, "input", None) else None
        raw_keys = getattr(a, "keys", None)
        self.keys_path = os.path.abspath(raw_keys) if raw_keys and raw_keys.strip() else None
        self.exefs = os.path.abspath(a.exefs) if getattr(a, "exefs", None) else None
        self.romfs = os.path.abspath(a.romfs) if getattr(a, "romfs", None) else None
        self.state_path = os.path.join(self.data, "setup-state.txt")
        self.mode = getattr(a, "romfs_mode", "copy")
        self.jobs = getattr(a, "jobs", max(1, (os.cpu_count() or 2) - 1))
        self.py = sys.executable
        self.kit = gamebuild.Kit()
        self._pkg_mode = False

        if self.input_path:
            if os.path.isdir(self.input_path):
                self.exefs, self.romfs = resolve_folder_input(self.input_path)
            elif os.path.isfile(self.input_path):
                self._pkg_mode = True
                self.exefs = os.path.join(self.data, "extract", "exefs")
                self.romfs = os.path.join(self.data, "extract", "romfs")
            else:
                raise SystemExit(f"error: game input not found: {self.input_path}")
        elif not (self.exefs and self.romfs):
            raise SystemExit("error: pass either --input <file|folder> or both --exefs and --romfs")

    @staticmethod
    def inspect_romfs(romfs):
        info = {"valid": False, "product": 100, "version_label": "1.0.0", "error": None}
        if not os.path.isdir(romfs):
            info["error"] = f"error: {romfs} not found: pick the RomFS folder of your own copy of Mario Party Superstars"
            return info
        has_sys = os.path.isfile(os.path.join(romfs, "System.nx.bea"))
        has_nros = bool(glob.glob(os.path.join(glob.escape(romfs), "nro", "NX_Release", "*.nro")))
        has_arc = bool(glob.glob(os.path.join(glob.escape(romfs), "Archive", "*.nx.bea")))
        if not (has_sys and has_nros and has_arc):
            info["error"] = (
                f"error: {romfs} doesn't look like Mario Party Superstars' RomFS "
                f"(expected System.nx.bea, Archive/*.nx.bea, and nro/NX_Release/*.nro)"
            )
            return info
        hsbd01 = os.path.join(romfs, "nro", "NX_Release", "hsbd01.nro")
        if os.path.isfile(hsbd01):
            with open(hsbd01, "rb") as f:
                hdr = f.read(0x60)
            if len(hdr) >= 0x54 and hdr[0x10:0x14] == b"NRO0":
                bid = hdr[0x40:0x54].hex().upper()
                match = gamebuild.ROMFS_HSBD01_BUILD_IDS.get(bid)
                if match:
                    info["version_label"], info["product"] = match
        info["valid"] = True
        return info

    def check_inputs(self):
        exe = gamebuild.check_exefs(self.exefs)
        rom = self.inspect_romfs(self.romfs)
        if rom["error"]:
            raise SystemExit(rom["error"])
        if exe["version"] and rom["version_label"] and exe["version"] != rom["version_label"]:
            raise SystemExit(
                f"error: ExeFS is version {exe['version']} but RomFS is version {rom['version_label']}. "
                f"Make sure both ExeFS and RomFS come from the same version (1.0.0, 1.1.0, or 1.1.1)."
            )

    def ids(self):
        if not hasattr(self, "_ids"):
            exe_id = gamebuild.input_id(self.exefs)
            rom_id, self.rom_files, self.rom_bytes = romfs_fingerprint(self.romfs)
            maxwell = sorted(glob.glob(os.path.join(glob.escape(TOOLS), "maxwell", "*.py")))
            harness = harness_command()
            font = system_font() or ""
            shaders_id = h_files(maxwell, (exe_id + rom_id + harness_fingerprint(harness)).encode())
            self._ids = {
                "analysis": h_files([os.path.join(TOOLS, "nso2bin.py")], exe_id.encode()),
                "romfs": rom_id,
                "art": h_files([os.path.join(TOOLS, "extract_mps_art.py")], rom_id.encode()),
                "shaders": shaders_id,
                "font": h_files([os.path.join(TOOLS, "fonts", "make_button_font.py")], font.encode()),
            }
        return self._ids

    def state(self):
        s = {}
        try:
            with open(self.state_path) as f:
                for line in f:
                    k, _, v = line.strip().partition(" ")
                    s[k] = v
        except OSError:
            pass
        return s

    def done(self, step, sid):
        s = self.state()
        s[step] = sid
        os.makedirs(self.data, exist_ok=True)
        tmp = self.state_path + ".tmp"
        with open(tmp, "w") as f:
            f.writelines(f"{k} {v}\n" for k, v in s.items())
        os.replace(tmp, self.state_path)

    def needed(self):
        s, ids, out = self.state(), self.ids(), []
        names = {
            "analysis": "the game's executables",
            "romfs": "the game's files",
            "art": "the launcher artwork",
            "shaders": "the shaders",
            "font": "the button font",
        }
        for step, _ in STEPS:
            if step == "code":
                why = gamebuild.why_build(self.kit, self.exefs, os.path.join(self.data, "game"), self.romfs)
                if why:
                    out.append((step, why))
            elif s.get(step) != ids[step]:
                out.append((step, f"{names[step]}: not set up yet" if step not in s else f"{names[step]}: changed"))
        return out

    def run(self, cmd, at, share, what, pattern=None, total=None, cwd=None):
        env = dict(os.environ, PYTHONPATH=ROOT + os.pathsep + os.environ.get("PYTHONPATH", ""), PYTHONUNBUFFERED="1")
        p = subprocess.Popen(cmd, cwd=cwd or ROOT, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             text=True, errors="replace")
        tail = []
        for line in p.stdout:
            tail = (tail + [line])[-40:]
            if pattern:
                m = re.search(pattern, line)
                if m:
                    n, t = int(m.group(1)), int(m.group(2)) if m.lastindex >= 2 else (total or 1)
                    say(at + share * min(1.0, n / max(1, t)), what)
        if p.wait():
            sys.stderr.write("".join(tail))
            raise SystemExit(f"error: {what} failed (exit {p.returncode})")

    def step_analysis(self, at, share):
        out = os.path.join(self.data, "analysis")
        os.makedirs(out, exist_ok=True)
        mods = [m[0] for m in gamebuild.MODULES]
        for k, name in enumerate(mods):
            say(at + share * k / len(mods), f"Reading {name}")
            self.run([self.py, os.path.join(TOOLS, "nso2bin.py"), os.path.join(self.exefs, name),
                      os.path.join(out, name + ".bin")], at, share, f"Reading {name}")

    def step_romfs(self, at, share):
        dest = os.path.join(self.data, "extract", "romfs")
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        if os.path.normcase(os.path.abspath(self.romfs)) == os.path.normcase(os.path.abspath(dest)):
            say(at + share, "Game files ready")
            return
        if os.path.islink(dest) or (WIN and os.path.isdir(dest) and is_junction(dest)):
            remove_link(dest)
        elif os.path.isdir(dest) and self.state().get("romfs") and self.state().get("romfs") != self.ids()["romfs"]:
            shutil.rmtree(dest, ignore_errors=True)
        if self.mode == "link":
            if os.path.isdir(dest):
                shutil.rmtree(dest)
            make_link(self.romfs, dest)
            say(at + share, "Linked the game's files")
            return
        copied, last = 0, 0.0
        for base, dirs, files in os.walk(self.romfs):
            rel = os.path.relpath(base, self.romfs)
            os.makedirs(os.path.join(dest, rel), exist_ok=True)
            for f in files:
                s, d = os.path.join(base, f), os.path.join(dest, rel, f)
                size = os.path.getsize(s)
                if not (os.path.isfile(d) and os.path.getsize(d) == size):
                    shutil.copyfile(s, d)
                copied += size
                now = time.time()
                if now - last > 0.25:
                    last = now
                    say(at + share * copied / max(1, self.rom_bytes),
                        f"Copying the game's files ({copied >> 20} of {self.rom_bytes >> 20} MB)")

    def step_art(self, at, share):
        tool = os.path.join(TOOLS, "extract_mps_art.py")
        if not os.path.isfile(tool):
            return True
        out = os.path.join(self.data, "launcher_art")
        say(at, "Extracting official launcher artwork")
        try:
            self.run([self.py, tool, self.romfs, out], at, share, "Extracting official launcher artwork")
        except SystemExit as e:
            print(f"note: skipping launcher artwork ({e})", flush=True)
        return True

    def step_shaders(self, at, share):
        work = os.path.join(self.data, "shaders_extracted")
        shutil.rmtree(work, ignore_errors=True)
        maxwell = os.path.join(TOOLS, "maxwell")
        say(at, "Extracting shaders from Mario Party Superstars (one-time setup)")
        self.run([self.py, os.path.join(maxwell, "extract_mps_shaders.py"), self.romfs, work,
                  "--catalog", os.path.join(self.data, "shader_programs.bin")],
                 at, share * 0.28, "Extracting shaders from RomFS (one-time setup)", pattern=r"\((\d+)/(\d+) archives\)")
        main_bin = os.path.join(self.data, "analysis", "main.bin")
        if os.path.isfile(main_bin):
            try:
                self.run([self.py, os.path.join(maxwell, "exefs_shaders.py"), main_bin,
                          "--extract", os.path.join(work, "exefs")],
                         at + share * 0.28, share * 0.05, "Extracting shaders from ExeFS")
            except SystemExit:
                pass
        harness = harness_command()
        if not harness:
            raise SystemExit(
                f"error: no shader translator (game-build/translator) in this build of {gamebuild.APP_NAME}"
            )
        spirv = os.path.join(self.data, "spirv")
        say(at + share * 0.33, "Translating shaders to SPIR-V (one-time setup)")
        self.run(harness + ["--batch", work, "--out", spirv, "--jobs", str(self.jobs), "--no-val"],
                 at + share * 0.33, share * 0.65, "Translating shaders to SPIR-V (one-time setup)", pattern=r"^\s*(\d+)/(\d+)\s")
        shutil.rmtree(work, ignore_errors=True)

    def step_font(self, at, share):
        base = system_font()
        tool = os.path.join(TOOLS, "fonts", "make_button_font.py")
        if not base or not os.path.isfile(tool):
            return True
        out = os.path.join(self.data, "fonts", "shared_5.ttf")
        os.makedirs(os.path.dirname(out), exist_ok=True)
        try:
            self.run([self.py, tool, "--base", base, "--out", out], at, share, "Drawing the button font")
        except SystemExit as e:
            print(f"note: skipping custom button font ({e}); system font fallback will be used", flush=True)
        return True

    def step_code(self, at, share):
        say(at, "Compiling game code (one-time setup, may take several minutes)")
        cmd = [self.py, "-u", os.path.join(HERE, "gamebuild.py"), "build",
               "--exefs", self.exefs, "--romfs", self.romfs,
               "--data-root", self.data, "--jobs", str(self.jobs)]
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        tail = []
        for line in p.stdout:
            tail = (tail + [line])[-40:]
            m = re.match(r"progress ([\d.]+) (.*)", line)
            if m:
                say(at + share * float(m.group(1)), m.group(2).strip())
        if p.wait():
            sys.stderr.write("".join(tail))
            raise SystemExit("error: building the game code failed")

    def setup(self):
        t0 = time.time()
        say(0.0, "Checking your game files")
        base_at = 0.0
        scale = 1.0
        if self._pkg_mode:
            self.exefs, self.romfs = extract_switch_package(
                self.input_path, self.keys_path, os.path.join(self.data, "extract")
            )
            base_at = 0.10
            scale = 0.90
        self.check_inputs()
        todo = dict(self.needed())
        at = 0.0
        for step, share in STEPS:
            if step in todo:
                print(f"{step}: {todo[step]}", flush=True)
                ok = getattr(self, "step_" + step)(base_at + at * scale, share * scale)
                if step != "code" and ok is not False:
                    self.done(step, self.ids()[step])
            at += share
            prog = min(1.0, base_at + at * scale)
            say(prog, "Set up" if prog >= 0.999 else "Setting up")
        say(1.0, f"Mario Party Superstars is ready to play ({time.time() - t0:.0f} s)")
        return 0


def is_junction(p):
    try:
        return bool(os.readlink(p))
    except OSError:
        return False


def make_link(src, dest):
    if WIN:
        r = subprocess.run(["cmd", "/c", "mklink", "/J", dest, src], capture_output=True, text=True)
        if r.returncode:
            raise SystemExit(f"error: couldn't link {dest} to {src}: {r.stdout}{r.stderr}")
    else:
        os.symlink(src, dest)


def remove_link(p):
    if WIN:
        os.rmdir(p)
    else:
        os.unlink(p)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("setup", "check"):
        p = sub.add_parser(name)
        p.add_argument("--input", help="Mario Party Superstars .nsp, .xci, or folder with exefs and romfs")
        p.add_argument("--keys", default="", help="Nintendo Switch prod.keys (required for .nsp/.xci)")
        p.add_argument("--exefs", help="Extracted ExeFS folder (legacy; use --input instead)")
        p.add_argument("--romfs", help="Extracted RomFS folder (legacy; use --input instead)")
        p.add_argument("--data-root")
        if name == "setup":
            p.add_argument("--romfs-mode", choices=("copy", "link"), default="copy")
            p.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) - 1))
    a = ap.parse_args()
    s = Setup(a)
    if a.cmd == "setup":
        return s.setup()
    if s._pkg_mode and not (os.path.isfile(os.path.join(s.exefs, "main"))
                            and os.path.isfile(os.path.join(s.romfs, "System.nx.bea"))):
        print("extract: package not unpacked yet")
        return EXIT_NEEDS_SETUP
    s.check_inputs()
    need = s.needed()
    for step, why in need:
        print(f"{step}: {why}")
    if not need:
        print("ready")
    return EXIT_NEEDS_SETUP if need else 0


if __name__ == "__main__":
    sys.exit(main())
