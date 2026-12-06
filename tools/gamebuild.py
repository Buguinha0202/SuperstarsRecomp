#!/usr/bin/env python3
"""Builds the Mario Party Superstars game code libraries on the player's own PC (runtime/include/nx/gamelib.h):
ExeFS (main, subsdk0, subsdk1, sdk) -> mps_game.dll (Windows) / libmps_game.so (Linux), and when --romfs is given,
all dynamic NRO modules (boards, menus, modes, minigames) -> mps_nros.dll + mps_minigames_*.dll.

Nothing of the game ships with the release: this is how the player's own files become the native code libraries.

    gamebuild.py build --exefs <dir> [--romfs <dir>] [--data-root DIR] [--jobs N] [--keep-work]
    gamebuild.py check --exefs <dir> [--romfs <dir>] [--data-root DIR]   exit 0: up to date, 10: needs a build
    gamebuild.py id                                                      the id of this build kit
"""
import argparse
import concurrent.futures
import glob
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import time

GAME = "mps"
APP_NAME = "Mario Party Superstars Recomp"
HERE = os.path.dirname(os.path.abspath(__file__))
WIN = os.name == "nt"
LIB = f"{GAME}_game.dll" if WIN else f"lib{GAME}_game.so"
NRO_LIB = f"{GAME}_nros.dll" if WIN else f"lib{GAME}_nros.so"
MODULES = (
    ("main", "0x4000000000"),
    ("subsdk0", "0x4002000000"),
    ("subsdk1", "0x4003000000"),
    ("sdk", "0x4004000000"),
)
MPS_PROGRAM_ID = 0x01006FE013472000
# Full 40-hex NSO0 main Build ID -> (version, expected_romfs_product, compatible)
EXEFS_BUILD_IDS = {
    "084917768038664585112F702C59DADA06DE75A0": ("1.0.0", 100, True),
    "0413A570BF2B3AA7741C20559FF7B8FA314ADBF9": ("1.1.0", 110, True),
    "2841E26D7FB8AA1783AFD4B6C116D4F9FDF7739F": ("1.1.1", 111, True),
}
# NRO0 Build ID of romfs/nro/NX_Release/hsbd01.nro -> RomFS version (used to catch ExeFS/RomFS version mismatches)
ROMFS_HSBD01_BUILD_IDS = {
    "B401EC730990FE1907D7D2F64B731E723E4940B1": ("1.1.0", 110),
    "489289761BB3174E88B6B617B98C206B0192EB1C": ("1.1.1", 111),
}
WARN = ["-Wno-unused-label", "-Wno-unused-value", "-Wno-parentheses-equality", "-Wno-unused-variable",
        "-Wno-unused-but-set-variable", "-Wno-constant-logical-operand", "-Wno-unused-function"]
if WIN:
    CXXFLAGS = ["-O2", "-DNDEBUG", "-std=gnu++20", *WARN, "-march=x86-64-v3", "-DNOMINMAX", "-DWIN32_LEAN_AND_MEAN"]
    LDFLAGS = ["-shared"]
else:
    CXXFLAGS = ["-O2", "-DNDEBUG", "-std=gnu++20", *WARN, "-march=x86-64-v3", "-fPIC", "-fvisibility=hidden",
                "-fno-semantic-interposition"]
    LDFLAGS = ["-shared", "-Wl,-Bsymbolic", "-Wl,--no-undefined"]
EXIT_NEEDS_BUILD = 10
NRO_BATCH_SIZE = 27


class Kit:
    """Where the recompiler, headers, entry file and compiler are: a release's game-build/ folder, or a checkout."""

    def __init__(self):
        if os.path.isdir(os.path.join(HERE, "recomp")):  # a release: game-build/{recomp,include,gamelib_entry.cpp}
            self.root = HERE
            self.include = os.path.join(HERE, "include")
            self.entry = os.path.join(HERE, "gamelib_entry.cpp")
        else:  # a checkout: tools/gamebuild.py
            self.root = os.path.dirname(HERE)
            self.include = os.path.join(self.root, "runtime", "include")
            self.entry = os.path.join(self.root, "runtime", "src", "gamelib_entry.cpp")
        self.recomp = os.path.join(self.root, "recomp")
        self.cxx = self.find_compiler()
        self.sysroot = os.path.join(HERE, "toolchain", "sysroot")
        extra = []
        if not WIN and os.path.isdir(self.sysroot) and self.cxx and self.cxx.startswith(os.path.join(HERE, "toolchain")):
            extra = [f"--sysroot={self.sysroot}", f"--gcc-toolchain={self.sysroot}/usr"]
        self.cxxflags = CXXFLAGS + extra
        use_lld = bool(extra)
        if WIN and self.cxx:
            cxx_dir = os.path.dirname(self.cxx)
            if os.path.isfile(os.path.join(cxx_dir, "lld-link.exe")) or os.path.isfile(os.path.join(cxx_dir, "ld.lld.exe")):
                use_lld = True
        self.ldflags = LDFLAGS + extra + (["-fuse-ld=lld"] if use_lld else [])

    def find_compiler(self):
        exe = "clang++.exe" if WIN else "clang++"
        for c in (os.environ.get("NX_GAMEBUILD_CXX"), os.path.join(HERE, "toolchain", "bin", exe),
                  r"C:\Program Files\LLVM\bin\clang++.exe" if WIN else None):
            if c and os.path.isfile(c):
                return c
        return shutil.which(exe) or shutil.which("clang++")

    def files(self):
        out = sorted(glob.glob(os.path.join(glob.escape(self.recomp), "*.py")))
        out += [os.path.join(self.include, "nx", h) for h in ("cpu.h", "module.h", "gamelib.h")]
        out.append(self.entry)
        out.append(os.path.abspath(__file__))
        return out

    def compiler_version(self):
        if not self.cxx:
            return "none"
        try:
            out = subprocess.run([self.cxx, "--version"], capture_output=True, text=True, timeout=60).stdout
            return out.splitlines()[0] if out else "none"
        except OSError:
            return "none"

    def id(self):
        h = hashlib.sha256()
        for f in self.files():
            h.update(os.path.basename(f).encode() + b"\0")
            with open(f, "rb") as fh:
                h.update(fh.read().replace(b"\r\n", b"\n"))
        h.update(" ".join(CXXFLAGS + ["|"] + LDFLAGS).encode())
        h.update(self.compiler_version().encode())
        h.update(LIB.encode())
        return h.hexdigest()[:32]


def input_id(exefs):
    h = hashlib.sha256()
    for name, _ in MODULES:
        with open(os.path.join(exefs, name), "rb") as f:
            for chunk in iter(lambda: f.read(1 << 20), b""):
                h.update(chunk)
    return h.hexdigest()[:32]


def find_nros(romfs):
    if not romfs:
        return []
    nro_dir = os.path.join(romfs, "nro", "NX_Release")
    if not os.path.isdir(nro_dir):
        return []
    return sorted(glob.glob(os.path.join(glob.escape(nro_dir), "*.nro")))


def nros_input_id(nro_paths):
    if not nro_paths:
        return "none"
    h = hashlib.sha256()
    for p in nro_paths:
        h.update(os.path.basename(p).encode() + b"\0")
        with open(p, "rb") as f:
            hdr = f.read(0x60)
        h.update(hdr)
        h.update(str(os.path.getsize(p)).encode() + b"\n")
    return h.hexdigest()[:32]


def progress(fraction, what):
    print(f"progress {max(0.0, min(1.0, fraction)):.3f} {what}", flush=True)


def read_npdm_program_id(exefs):
    p = os.path.join(exefs, "main.npdm")
    if not os.path.isfile(p):
        return None
    with open(p, "rb") as f:
        raw = f.read()
    k = raw.find(b"ACI0")
    if k >= 0 and k + 0x18 <= len(raw):
        return struct.unpack_from("<Q", raw, k + 0x10)[0]
    return None


def inspect_exefs(exefs):
    """Identify the Mario Party Superstars ExeFS version and whether it is supported."""
    info = {
        "version": None,
        "compatible": False,
        "build_id": "",
        "program_id": None,
        "expected_romfs_product": None,
        "error": None,
    }
    for name, _ in MODULES:
        p = os.path.join(exefs, name)
        if not os.path.isfile(p):
            info["error"] = (
                f"error: {p} not found: pick the ExeFS folder of your own copy of Mario Party Superstars "
                f"(it holds main, subsdk0, subsdk1, and sdk)"
            )
            return info
        with open(p, "rb") as f:
            hdr = f.read(0x60)
        if len(hdr) < 0x60 or hdr[:4] != b"NSO0":
            info["error"] = f"error: {p} is not an NSO module (extracted ExeFS modules start with NSO0)"
            return info
        if name == "main":
            info["build_id"] = hdr[0x40:0x54].hex().upper()

    pid = read_npdm_program_id(exefs)
    info["program_id"] = pid
    if pid is not None and pid != MPS_PROGRAM_ID:
        info["error"] = (
            f"error: ExeFS belongs to title ID {pid:016X}, expected Mario Party Superstars ({MPS_PROGRAM_ID:016X})"
        )
        return info

    bid = info["build_id"]
    match = EXEFS_BUILD_IDS.get(bid) or EXEFS_BUILD_IDS.get(bid[:16])
    if match is not None:
        ver, expected_romfs, compatible = match
        info["version"] = ver
        info["expected_romfs_product"] = expected_romfs
        info["compatible"] = compatible
        if not compatible:
            info["error"] = (
                f"error: ExeFS is Mario Party Superstars {ver} (Build ID {bid[:16]}), "
                f"which is not supported (supported versions: 1.0.0, 1.1.0, 1.1.1)"
            )
    else:
        info["error"] = (
            f"error: ExeFS has unknown main Build ID {bid[:16]} "
            f"(supported versions: Mario Party Superstars 1.0.0, 1.1.0, 1.1.1)"
        )
    return info


def check_exefs(exefs):
    info = inspect_exefs(exefs)
    if info["error"] or not info["compatible"]:
        raise SystemExit(info["error"] or "error: incompatible ExeFS")
    return info


def default_data_root():
    r = os.environ.get("NX_DATA_ROOT")
    if r:
        return r
    if WIN and os.path.isfile(os.path.join(os.path.dirname(HERE), f"{GAME}.exe")):
        return os.path.join(os.path.dirname(HERE), "data")
    raise SystemExit("error: no data root: pass --data-root (or set NX_DATA_ROOT)")


def read_ids(game_dir):
    ids = {}
    try:
        with open(os.path.join(game_dir, "build-id.txt")) as f:
            for line in f:
                k, _, v = line.strip().partition(" ")
                ids[k] = v
    except OSError:
        pass
    return ids


def why_build(kit, exefs, game_dir, romfs=None):
    if not os.path.isfile(os.path.join(game_dir, LIB)):
        return f"no {LIB} yet"
    nros = find_nros(romfs)
    if nros and not os.path.isfile(os.path.join(game_dir, NRO_LIB)):
        return f"no {NRO_LIB} yet"
    ids = read_ids(game_dir)
    if ids.get("kit") != kit.id():
        return f"this version of {APP_NAME} builds the game code differently"
    if ids.get("input") != input_id(exefs):
        return "the game files changed"
    if nros and ids.get("nros") != nros_input_id(nros):
        return "the game's NRO modules changed"
    return None


def recompile_exefs(kit, exefs, gen, jobs, done_before, share):
    env = dict(os.environ, PYTHONPATH=kit.root + os.pathsep + os.environ.get("PYTHONPATH", ""))
    env.pop("NX_TRACE_SP", None)
    os.makedirs(gen, exist_ok=True)
    weights = {"main": 0.48, "subsdk0": 0.14, "subsdk1": 0.12, "sdk": 0.26}
    prog_lock = __import__("threading").Lock()
    mod_frac = {name: 0.0 for name, _ in MODULES}

    def run_mod(item):
        name, base = item
        cmd = [sys.executable, "-u", "-m", "recomp", os.path.join(exefs, name), os.path.join(gen, name),
               "--name", name, "--base", base]
        p = subprocess.Popen(cmd, cwd=kit.root, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        log = []
        for line in p.stdout:
            log.append(line)
            m = re.search(r"emitted (\d+)/(\d+)", line)
            if m:
                with prog_lock:
                    mod_frac[name] = int(m.group(1)) / max(1, int(m.group(2)))
                    total_frac = sum(weights.get(k, 0.25) * v for k, v in mod_frac.items())
                    progress(done_before + share * total_frac, f"Recompiling ExeFS ({name})")
        if p.wait():
            return name, "".join(log[-40:])
        with prog_lock:
            mod_frac[name] = 1.0
            total_frac = sum(weights.get(k, 0.25) * v for k, v in mod_frac.items())
            progress(done_before + share * total_frac, f"Recompiled {name}")
        return name, None

    with concurrent.futures.ThreadPoolExecutor(max_workers=min(len(MODULES), max(1, jobs))) as pool:
        for name, err in pool.map(run_mod, MODULES):
            if err:
                sys.stderr.write(err)
                raise SystemExit(f"error: recompiling {name} failed")


def compile_units(kit, units, jobs, done_before, share, label):
    todo = [u for u in units if not os.path.isfile(u[1]) or os.path.getmtime(u[1]) < os.path.getmtime(u[0])]
    total = len(todo)
    if total == 0:
        progress(done_before + share, f"{label} (up to date)")
        return [u[1] for u in units]
    progress(done_before, f"{label} ({total} of {len(units)} files)")

    def one(u):
        src, out, extra = u
        tmp = out + ".tmp"
        r = subprocess.run([kit.cxx, *kit.cxxflags, *extra, "-c", src, "-o", tmp], capture_output=True, text=True)
        if r.returncode:
            return src, r.stderr
        os.replace(tmp, out)
        return src, None

    done = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        for src, err in pool.map(one, todo):
            if err:
                sys.stderr.write(err[-4000:])
                raise SystemExit(f"error: compiling {os.path.basename(src)} failed")
            done += 1
            if done % 8 == 0 or done == total:
                progress(done_before + share * done / max(1, total), f"{label} ({done} of {total})")
    return [u[1] for u in units]


def compile_exefs(kit, gen, obj, jobs, done_before, share):
    units = []
    for name, _ in MODULES:
        os.makedirs(os.path.join(obj, name), exist_ok=True)
        opt_extra = [] if name == "main" else ["-O1"]
        for src in sorted(glob.glob(os.path.join(glob.escape(gen), name, "*.cpp"))):
            units.append((src, os.path.join(obj, name, os.path.basename(src) + ".o"),
                          [f"-I{kit.include}", f"-I{os.path.join(gen, name)}", *opt_extra]))
    entry_o = os.path.join(obj, "gamelib_entry.o")
    units.append((kit.entry, entry_o,
                  [f"-I{kit.include}", f'-DNX_GAME_NAME="{GAME}"', "-DNX_HAS_SUBSDK0", "-DNX_HAS_SUBSDK1"]))
    return compile_units(kit, units, jobs, done_before, share, "Compiling the game code")


def link_dll(kit, objs, dest_path, work, map_path=None):
    os.makedirs(os.path.dirname(dest_path), exist_ok=True)
    tmp = os.path.join(work, os.path.basename(dest_path) + ".tmp")
    rsp = os.path.join(work, os.path.basename(dest_path) + ".rsp")
    with open(rsp, "w") as f:
        for o in objs:
            f.write('"' + o.replace("\\", "/") + '"\n')
    cmd = [kit.cxx, *kit.ldflags, "-o", tmp, "@" + rsp]
    if WIN and map_path:
        cmd.append("-Wl,-Map," + map_path.replace("\\", "/"))
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.stderr.write(r.stderr[-4000:])
        raise SystemExit(f"error: linking {os.path.basename(dest_path)} failed")
    try:
        os.replace(tmp, dest_path)
    except PermissionError:
        raise SystemExit(f"error: {dest_path} is in use: close the game first")


def write_nro_registry(reg_path, entries):
    lines = [
        "#include <cstdint>",
        "#include <cstddef>",
        "#include <nx/gamelib.h>",
        "#include <nx/module.h>",
        "",
        "namespace {",
        "nx::GameLibHost g_host;",
        "}",
        "",
        "namespace nx {",
        "void call(CPU& c, uint64_t target) { g_host.call(c, target); }",
        "[[noreturn]] void unimpl(CPU& c, uint64_t pc, const char* what) { g_host.unimpl(c, pc, what); __builtin_unreachable(); }",
        "void svc(CPU& c, uint32_t imm, uint64_t pc) { g_host.svc(c, imm, pc); }",
        "uint64_t mrs(CPU& c, uint32_t sysreg) { return g_host.mrs(c, sysreg); }",
        "void msr(CPU& c, uint32_t sysreg, uint64_t value) { g_host.msr(c, sysreg, value); }",
        "void trace_sp(CPU& c, uint64_t pc) { g_host.trace_sp(c, pc); }",
        "}  // namespace nx",
        "",
    ]
    for stem, _bid in entries:
        sym = f"nro_{stem}"
        lines.append(f"extern const nx::ModuleInfo nx_module_{sym};")
        lines.append(f"extern uint64_t nx_base_{sym};")
    lines += [
        "",
        "struct NroEntry {",
        "    uint8_t build_id[16];",
        "    const char* name;",
        "    const nx::ModuleInfo* info;",
        "    uint64_t* base_ptr;",
        "};",
        "",
        "static const NroEntry g_entries[] = {",
    ]
    for stem, bid in entries:
        sym = f"nro_{stem}"
        hex_bytes = ", ".join(f"0x{b:02x}" for b in bid)
        lines.append(f'    {{{{{hex_bytes}}}, "{stem}", &nx_module_{sym}, &nx_base_{sym}}},')
    lines += [
        "};",
        "",
        "#if defined(_WIN32)",
        '#define NX_NRO_EXPORT extern "C" __declspec(dllexport)',
        "#else",
        '#define NX_NRO_EXPORT extern "C" __attribute__((visibility("default")))',
        "#endif",
        "",
        "NX_NRO_EXPORT const NroEntry* nx_nro_table(const nx::GameLibHost* host, size_t* count) {",
        "    if (host && host->layout == nx::gamelib_layout()) g_host = *host;",
        "    if (count) *count = sizeof(g_entries) / sizeof(g_entries[0]);",
        "    return g_entries;",
        "}",
        "",
    ]
    with open(reg_path, "w", newline="\n") as f:
        f.write("\n".join(lines))


def build_nros(kit, nro_paths, gen, obj, game_dir, work, jobs, done_before, share):
    """Recompile, compile, and link all MPS NROs (core boards/menus/modes + batched minigame DLLs)."""
    env = dict(os.environ, PYTHONPATH=kit.root + os.pathsep + os.environ.get("PYTHONPATH", ""))
    env.pop("NX_TRACE_SP", None)

    core = []
    minigames = []
    for p in nro_paths:
        stem = os.path.splitext(os.path.basename(p))[0]
        with open(p, "rb") as f:
            hdr = f.read(0x50)
        if len(hdr) < 0x50 or hdr[0x10:0x14] != b"NRO0":
            continue
        bid = hdr[0x40:0x50]
        if stem.startswith("hsmg"):
            minigames.append((stem, p, bid))
        else:
            core.append((stem, p, bid))

    batches = []
    if core:
        batches.append((NRO_LIB, "nros", core))
    for i in range(0, len(minigames), NRO_BATCH_SIZE):
        idx = i // NRO_BATCH_SIZE + 1
        dll = f"{GAME}_minigames_{idx}.dll" if WIN else f"lib{GAME}_minigames_{idx}.so"
        batches.append((dll, f"minigames_{idx}", minigames[i:i + NRO_BATCH_SIZE]))

    all_items = [(stem, p) for _, _, items in batches for stem, p, _ in items]
    recomp_share = share * 0.35
    compile_share = share * 0.55
    link_share = share * 0.10

    def recomp_one(item):
        stem, nro_path = item
        out_dir = os.path.join(gen, "nros", stem)
        if os.path.isfile(os.path.join(out_dir, "table.cpp")):
            return stem, None
        cmd = [sys.executable, "-u", "-m", "recomp", nro_path, out_dir,
               "--name", f"nro_{stem}", "--base", "0x4008000000", "--dynamic-base"]
        r = subprocess.run(cmd, cwd=kit.root, env=env, capture_output=True, text=True)
        if r.returncode:
            return stem, (r.stdout + "\n" + r.stderr)[-3000:]
        return stem, None

    progress(done_before, f"Recompiling NRO modules (0 of {len(all_items)})")
    done_r = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
        for stem, err in pool.map(recomp_one, all_items):
            if err:
                sys.stderr.write(err)
                raise SystemExit(f"error: recompiling NRO {stem} failed")
            done_r += 1
            if done_r % 5 == 0 or done_r == len(all_items):
                progress(done_before + recomp_share * done_r / max(1, len(all_items)),
                         f"Recompiling NRO modules ({done_r} of {len(all_items)})")

    # Compile all NRO batches together in one parallel pool (eliminates batch-tail idle cores),
    # then link all DLL batches in parallel.
    all_units = []
    batch_plan = []
    for dll_name, batch_dir, items in batches:
        b_gen = os.path.join(gen, "nro_batches", batch_dir)
        b_obj = os.path.join(obj, "nro_batches", batch_dir)
        os.makedirs(b_gen, exist_ok=True)
        os.makedirs(b_obj, exist_ok=True)
        reg_cpp = os.path.join(b_gen, "nro_registry.cpp")
        write_nro_registry(reg_cpp, [(stem, bid) for stem, _, bid in items])

        opt_extra = ["-O1"]
        batch_objs = [os.path.join(b_obj, "nro_registry.o")]
        all_units.append((reg_cpp, batch_objs[0], [f"-I{kit.include}", *opt_extra]))
        for stem, _, _ in items:
            s_dir = os.path.join(gen, "nros", stem)
            o_dir = os.path.join(b_obj, stem)
            os.makedirs(o_dir, exist_ok=True)
            for src in sorted(glob.glob(os.path.join(glob.escape(s_dir), "*.cpp"))):
                obj_path = os.path.join(o_dir, os.path.basename(src) + ".o")
                batch_objs.append(obj_path)
                all_units.append((src, obj_path, [f"-I{kit.include}", f"-I{s_dir}", *opt_extra]))
        batch_plan.append((dll_name, batch_objs))

    compile_units(kit, all_units, jobs, done_before + recomp_share, compile_share,
                  "Compiling NRO modules")

    total_batches = max(1, len(batch_plan))
    progress(done_before + recomp_share + compile_share, f"Linking {total_batches} NRO libraries")
    done_l = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=min(max(1, jobs), total_batches)) as pool:
        futs = [pool.submit(link_dll, kit, objs, os.path.join(game_dir, dll_name), work)
                for dll_name, objs in batch_plan]
        for f in concurrent.futures.as_completed(futs):
            f.result()
            done_l += 1
            progress(done_before + recomp_share + compile_share + link_share * done_l / total_batches,
                     f"Linking NRO libraries ({done_l} of {total_batches})")


def build(a):
    kit = Kit()
    if not kit.cxx:
        raise SystemExit(
            f"error: no C++ compiler (clang++) found: install LLVM or include game-build/toolchain in {APP_NAME}"
        )
    exefs = os.path.abspath(a.exefs)
    romfs = os.path.abspath(a.romfs) if getattr(a, "romfs", None) else None
    info = check_exefs(exefs)
    nros = find_nros(romfs)
    game_dir = os.path.join(os.path.abspath(a.data_root or default_data_root()), "game")
    reason = why_build(kit, exefs, game_dir, romfs)
    if not reason and not a.force:
        progress(1.0, "The game code is up to date")
        return 0
    print(f"building the game code (Mario Party Superstars {info['version']}): {reason or 'forced'}", flush=True)
    t0 = time.time()
    work = os.path.join(game_dir, "work")
    gen, obj = os.path.join(work, "gen"), os.path.join(work, "obj")
    os.makedirs(work, exist_ok=True)

    stamp = os.path.join(work, "kit-id.txt")
    inp_stamp = os.path.join(work, "input-id.txt")
    kit_id = kit.id()
    inp_id = input_id(exefs)
    nro_id = nros_input_id(nros)
    try:
        old = open(stamp).read().strip()
    except OSError:
        old = ""
    try:
        old_inp = open(inp_stamp).read().strip()
    except OSError:
        old_inp = ""
    if old_inp != inp_id:
        shutil.rmtree(gen, ignore_errors=True)
        shutil.rmtree(obj, ignore_errors=True)
    elif old != kit_id:
        shutil.rmtree(obj, ignore_errors=True)
    with open(stamp, "w") as f:
        f.write(kit_id + "\n")
    with open(inp_stamp, "w") as f:
        f.write(inp_id + "\n")

    exefs_share = 0.55 if nros else 1.0
    recompile_exefs(kit, exefs, gen, a.jobs, 0.0, exefs_share * 0.28)
    objs = compile_exefs(kit, gen, obj, a.jobs, exefs_share * 0.28, exefs_share * 0.66)
    progress(exefs_share * 0.95, f"Linking {LIB}")
    map_tmp = os.path.join(work, f"{GAME}_game.map") if WIN else None
    link_dll(kit, objs, os.path.join(game_dir, LIB), work, map_path=map_tmp)
    if map_tmp and os.path.isfile(map_tmp):
        os.replace(map_tmp, os.path.join(game_dir, f"{GAME}_game.map"))

    if nros:
        build_nros(kit, nros, gen, obj, game_dir, work, a.jobs, exefs_share, 1.0 - exefs_share)

    with open(os.path.join(game_dir, "build-id.txt"), "w") as f:
        f.write(f"kit {kit_id}\ninput {inp_id}\nnros {nro_id}\nversion {info['version']}\n")
    if not a.keep_work:
        shutil.rmtree(work, ignore_errors=True)
    progress(1.0, f"The game code is built ({time.time() - t0:.0f} s)")
    return 0


def check(a):
    kit = Kit()
    exefs = os.path.abspath(a.exefs)
    romfs = os.path.abspath(a.romfs) if getattr(a, "romfs", None) else None
    check_exefs(exefs)
    game_dir = os.path.join(os.path.abspath(a.data_root or default_data_root()), "game")
    reason = why_build(kit, exefs, game_dir, romfs)
    print(reason or "up to date")
    return EXIT_NEEDS_BUILD if reason else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("build", "check"):
        p = sub.add_parser(name)
        p.add_argument("--exefs", required=True, help="the ExeFS folder of your own copy (main, subsdk0, subsdk1, sdk)")
        p.add_argument("--romfs", help="the RomFS folder of your own copy (to also build dynamic NRO boards & minigames)")
        p.add_argument("--data-root", help="where the game's data lives (default: NX_DATA_ROOT, or the release's data/)")
        if name == "build":
            p.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) - 1))
            p.add_argument("--keep-work", action="store_true",
                           help="keep the generated code and objects in <data root>/game/work")
            p.add_argument("--force", action="store_true", help="build even when up to date")
    sub.add_parser("id")
    a = ap.parse_args()
    if a.cmd == "id":
        print(Kit().id())
        return 0
    return build(a) if a.cmd == "build" else check(a)


if __name__ == "__main__":
    sys.exit(main())
