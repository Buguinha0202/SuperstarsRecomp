#!/usr/bin/env python3
"""Packs a Mario Party Superstars Recomp release: the program, ready made, and game-build/, what the player's PC needs
to set the game up from their own files (tools/setup_game.py). Nothing of the game is in it. Packing only: nothing is
uploaded.

    MarioPartySuperstarsRecomp/mps.exe, renhdrum.dll (+ optional libc++.dll, libunwind.dll)
                                                           the program (a build with NX_GAME_LIBRARY=ON); mps on Linux
    MarioPartySuperstarsRecomp/mps-launcher.exe            copy of mps.exe that opens the built-in launcher
    MarioPartySuperstarsRecomp/VERSION                     this release's version
    MarioPartySuperstarsRecomp/update.ini                  repo=<owner/name> for updates ("" : off)
    MarioPartySuperstarsRecomp/recomplauncher.json         how RecompLauncher sets it up and starts it
    MarioPartySuperstarsRecomp/mps-manifest.txt            every file above and below: size and SHA-256
    MarioPartySuperstarsRecomp/game-build/setup_game.py, gamebuild.py
                                                           the setup & code builder
    MarioPartySuperstarsRecomp/game-build/recomp/, tools/  the recompiler, nso2bin, shader and font tools
    MarioPartySuperstarsRecomp/game-build/include/nx/, gamelib_entry.cpp
                                                           what the generated code includes, the library's entry
    MarioPartySuperstarsRecomp/game-build/translator/      the shader translator (a self-contained spirv_harness)
    MarioPartySuperstarsRecomp/game-build/python/          a Python with capstone, lz4, zstandard (Windows, optional)
    MarioPartySuperstarsRecomp/game-build/toolchain/       a cut-down llvm-mingw: clang and lld for x86-64 (Windows, optional)
    MarioPartySuperstarsRecomp/game-build/kit-id.txt       tools/gamebuild.py's id of this kit

Then, beside the folder, the archive a GitHub release carries, by a name launchers can match:
MarioPartySuperstarsRecomp-v<version>-Windows-x64.zip / MarioPartySuperstarsRecomp-v<version>-Linux-x64.tar.gz
(and <archive>.sig with --sign).

usage: pack_release.py --build <build dir> --out <dir> [--version V] [--repo owner/name] [--sign key.pem]
                       [--toolchain <llvm-mingw>] [--python <CPython install>] [--site-packages <dir>]
                       [--translator <dir of a published spirv_harness>] [--no-archive]
"""
import argparse
import getpass
import glob
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GAME = "mps"
WIN = os.name == "nt"
TOP = "SuperstarsRecomp"
MANIFEST = "mps-manifest.txt"
PY_MODULES_REQUIRED = ("capstone", "lz4", "zstandard")
PY_MODULES_OPTIONAL = ("fontTools",)


def copy(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(src, dst)


def copytree(src, dst, ignore=None):
    shutil.copytree(src, dst, ignore=ignore, dirs_exist_ok=True, symlinks=True)


def sanitize_embedded_pdb_paths(folder):
    """Replace local source paths in CodeView records with a neutral PDB name.

    Native and .NET binaries can contain the build machine's absolute PDB path even when the PDB files themselves are
    omitted from the release. Keep the CodeView record length intact, but make the path non-identifying.
    """
    user = os.environ.get("USERNAME") or os.environ.get("USER") or getpass.getuser()
    roots = {os.path.expanduser("~"), f"Users/{user}", f"Users\\{user}"}
    roots.update(x.replace("\\", "/") for x in tuple(roots))
    roots.update(x.replace("/", "\\") for x in tuple(roots))
    encodings = ("utf-8", "utf-16-le")
    for base, dirs, files in os.walk(folder):
        dirs.sort()
        for name in sorted(files):
            path = os.path.join(base, name)
            if os.path.islink(path):
                continue
            with open(path, "rb") as f:
                data = f.read()
            original = data
            for root in roots:
                if not root or root in ("/", "\\"):
                    continue
                for encoding in encodings:
                    needle = root.encode(encoding)
                    suffix = ".pdb".encode(encoding)
                    placeholder = "source.pdb".encode(encoding)
                    start = 0
                    while True:
                        at = data.lower().find(needle.lower(), start)
                        if at < 0:
                            break
                        end = data.lower().find(suffix.lower(), at + len(needle))
                        if end < 0 or end - at > 4096:
                            start = at + len(needle)
                            continue
                        end += len(suffix)
                        width = end - at
                        if len(placeholder) <= width:
                            data = data[:at] + placeholder + b"\0" * (width - len(placeholder)) + data[end:]
                        start = end
            if data != original:
                with open(path, "wb") as f:
                    f.write(data)


def size(path):
    return sum(os.path.getsize(os.path.join(b, f)) for b, _, fs in os.walk(path) for f in fs)


def pack_toolchain(src, dst):
    """clang and lld for x86_64-w64-mingw32, the C++ library and the Windows headers and import libraries."""
    required_bins = ["clang.exe", "clang++.exe", "x86_64-w64-mingw32-clang++.exe", "ld.lld.exe",
                     "libc++.dll", "libunwind.dll", "libwinpthread-1.dll", "clang-[0-9]*.exe",
                     "x86_64-w64-windows-gnu.cfg", "x86_64-pc-windows-gnu.cfg", "mingw32-common.cfg"]
    optional_bins = ["libLLVM-*.dll", "libclang-cpp.dll"]
    for pat in required_bins:
        hits = glob.glob(os.path.join(src, "bin", pat))
        if not hits:
            raise SystemExit(f"toolchain: no bin/{pat} in {src}")
        for h in hits:
            copy(h, os.path.join(dst, "bin", os.path.basename(h)))
    for pat in optional_bins:
        for h in glob.glob(os.path.join(src, "bin", pat)):
            copy(h, os.path.join(dst, "bin", os.path.basename(h)))
    copytree(os.path.join(src, "include"), os.path.join(dst, "include"))
    copytree(os.path.join(src, "x86_64-w64-mingw32"), os.path.join(dst, "x86_64-w64-mingw32"),
             ignore=shutil.ignore_patterns("*.pdb", "share", "bin"))
    for res in glob.glob(os.path.join(src, "lib", "clang", "*")):  # clang's own headers, compiler-rt for x86_64 only
        rel = os.path.relpath(res, src)
        copytree(os.path.join(res, "include"), os.path.join(dst, rel, "include"))
        for lib in glob.glob(os.path.join(res, "lib", "windows", "*x86_64*")):
            copy(lib, os.path.join(dst, rel, "lib", "windows", os.path.basename(lib)))
    if os.path.isfile(os.path.join(src, "LICENSE.TXT")):
        copy(os.path.join(src, "LICENSE.TXT"), os.path.join(dst, "LICENSE.TXT"))


def pack_python(src, site, dst):
    """A CPython install, without what the setup never uses, plus the modules it needs."""
    for f in os.listdir(src):
        p = os.path.join(src, f)
        if os.path.isfile(p) and (f.lower().endswith((".dll", ".exe")) or f.upper().startswith("LICENSE")):
            if f.lower() != "pythonw.exe":
                copy(p, os.path.join(dst, f))
    copytree(os.path.join(src, "DLLs"), os.path.join(dst, "DLLs"),
             ignore=shutil.ignore_patterns("_tkinter*", "tcl*", "tk*", "_test*", "*.pdb"))
    copytree(os.path.join(src, "Lib"), os.path.join(dst, "Lib"),
             ignore=shutil.ignore_patterns("test", "tests", "idlelib", "tkinter", "turtledemo", "ensurepip",
                                           "site-packages", "__pycache__", "lib2to3", "pydoc_data"))
    for pkg in PY_MODULES_REQUIRED + PY_MODULES_OPTIONAL:
        hits = glob.glob(os.path.join(site, pkg)) + glob.glob(os.path.join(site, pkg.lower() + "-*.dist-info")) + \
            glob.glob(os.path.join(site, pkg + "-*.dist-info"))
        if not hits:
            if pkg in PY_MODULES_REQUIRED:
                raise SystemExit(f"python: {pkg} not in {site}")
            print(f"note: optional python package {pkg} not in {site}")
            continue
        for h in hits:
            copytree(h, os.path.join(dst, "Lib", "site-packages", os.path.basename(h)),
                     ignore=shutil.ignore_patterns("__pycache__"))


def pack_kit(kit, a):
    py = sys.executable
    bundled_python = False
    copy(os.path.join(REPO, "tools", "gamebuild.py"), os.path.join(kit, "gamebuild.py"))
    copy(os.path.join(REPO, "tools", "setup_game.py"), os.path.join(kit, "setup_game.py"))
    for f in glob.glob(os.path.join(REPO, "recomp", "*.py")):
        copy(f, os.path.join(kit, "recomp", os.path.basename(f)))
    copy(os.path.join(REPO, "tools", "nso2bin.py"), os.path.join(kit, "tools", "nso2bin.py"))
    art_tool = os.path.join(REPO, "tools", "extract_mps_art.py")
    if os.path.isfile(art_tool):
        copy(art_tool, os.path.join(kit, "tools", "extract_mps_art.py"))
    art_dec = "mps_art_decode.exe" if WIN else "mps_art_decode"
    art_dec_src = os.path.join(a.build, art_dec)
    if os.path.isfile(art_dec_src):
        copy(art_dec_src, os.path.join(kit, "tools", art_dec))
        if not WIN:
            os.chmod(os.path.join(kit, "tools", art_dec), 0o755)
    font_tool = os.path.join(REPO, "tools", "fonts", "make_button_font.py")
    if os.path.isfile(font_tool):
        copy(font_tool, os.path.join(kit, "tools", "fonts", "make_button_font.py"))
    open(os.path.join(kit, "tools", "__init__.py"), "w").close()
    for f in glob.glob(os.path.join(REPO, "tools", "maxwell", "*.py")):
        copy(f, os.path.join(kit, "tools", "maxwell", os.path.basename(f)))
    for h in ("cpu.h", "module.h", "gamelib.h"):
        copy(os.path.join(REPO, "runtime", "include", "nx", h), os.path.join(kit, "include", "nx", h))
    copy(os.path.join(REPO, "runtime", "src", "gamelib_entry.cpp"), os.path.join(kit, "gamelib_entry.cpp"))
    if not WIN:
        if a.linux_toolchain:
            copytree(a.linux_toolchain, os.path.join(kit, "toolchain"), ignore=None)
        if a.linux_python:
            copytree(a.linux_python, os.path.join(kit, "python"), ignore=shutil.ignore_patterns("__pycache__"))
            py = os.path.join(kit, "python", "bin", "python3")
            bundled_python = True
        setup_runner = os.path.join(kit, "recomp-setup")
        with open(setup_runner, "w", newline="\n") as f:
            py_cmd = '"$HERE/python/bin/python3"' if bundled_python else "python3"
            f.write("#!/bin/sh\n"
                    "HERE=$(CDPATH= cd -- \"$(dirname -- \"$0\")\" && pwd)\n"
                    "[ \"${1:-}\" = \"--recomp-prepare\" ] && shift\n"
                    f"exec {py_cmd} -I -B \"$HERE/setup_game.py\" setup \"$@\"\n")
        os.chmod(setup_runner, 0o755)
    if a.translator:
        translator = os.path.join(kit, "translator")
        copytree(a.translator, translator, ignore=shutil.ignore_patterns("*.pdb"))
        sanitize_embedded_pdb_paths(translator)
        if not WIN:
            for exe in ("spirv_harness", "createdump"):
                p = os.path.join(kit, "translator", exe)
                if os.path.isfile(p):
                    os.chmod(p, 0o755)
    else:
        print("note: no --translator: this release can't translate shaders (setup stops at that step)")
    if a.nstool:
        if not os.path.isfile(a.nstool):
            raise SystemExit(f"--nstool: {a.nstool} not found")
        dst_nstool = os.path.join(kit, "tools", os.path.basename(a.nstool))
        copy(a.nstool, dst_nstool)
        if not WIN:
            os.chmod(dst_nstool, 0o755)
    else:
        print("note: no --nstool: direct .nsp/.xci unpacking will require nstool on PATH")
    if WIN:
        if a.toolchain:
            pack_toolchain(a.toolchain, os.path.join(kit, "toolchain"))
        else:
            print("note: no --toolchain: developer/local package (pass --toolchain <llvm-mingw> for a self-contained public release)")
        if a.python:
            site = a.site_packages or next(p for p in sys.path if p.endswith("site-packages"))
            pack_python(a.python, site, os.path.join(kit, "python"))
            py = os.path.join(kit, "python", "python.exe")
            bundled_python = True
        else:
            print("note: no --python: developer/local package (pass --python <CPython> for a self-contained public release)")
    kit_id = subprocess.run([py, "-I", "-B", os.path.join(kit, "gamebuild.py"), "id"], capture_output=True, text=True,
                            check=True).stdout.strip()
    with open(os.path.join(kit, "kit-id.txt"), "w", newline="\n") as f:
        f.write(kit_id + "\n")
    return kit_id, bundled_python


def recomplauncher_json(version, repo, bundled_python):
    """RecompLauncher's setup profile (docs/DEVELOPERS.md & docs/SETUP-INPUTS.md): accepts a Switch .nsp/.xci
    (with shared switch.prod-keys) or an already-extracted exefs/romfs folder, runs our headless setup once,
    then starts the program to play (--play)."""
    exe = f"{GAME}.exe" if WIN else GAME
    if WIN:
        prepare_program = ["game-build/python/python.exe"] if bundled_python else ["python"]
        prepare_args = ["-u", "game-build/setup_game.py", "setup",
                        "--input={input:game}", "--keys={input:keys}",
                        "--data-root", "{install}/data"]
        start_program = [exe]
    else:
        appimage = f"{TOP}-v{version}-Linux-x64.AppImage"
        prepare_program = [appimage, "game-build/recomp-setup"]
        prepare_args = ["--recomp-prepare", "--input={input:game}", "--keys={input:keys}",
                        "--data-root", "{install}/data"]
        start_program = [appimage, exe]
    profile = {
        "$schema": "https://recomplauncher.com/schema/recomplauncher.json",
        "format": 1,
        "name": "SuperstarsRecomp",
        "inputs": [
            {
                "id": "game",
                "label": "Your Mario Party Superstars copy (v1.0.0, v1.1.0, or v1.1.1 — .nsp, .xci, or extracted folder with exefs and romfs)",
                "role": "game",
                "formats": [
                    {"type": "file", "extensions": ["nsp", "xci"], "requires": ["keys"]},
                    {"type": "folder"},
                ],
            },
            {
                "id": "keys",
                "label": "Nintendo Switch prod.keys",
                "role": "key",
                "shared": "switch.prod-keys",
            },
        ],
        "prepare": {
            "program": prepare_program,
            "args": prepare_args,
            "label": "Unpacks the game (if .nsp/.xci) and builds the code, minigames, and shaders (once)",
            "done": ["{install}/data/game/mps_game.dll" if WIN else "{install}/data/game/libmps_game.so"],
        },
        "start": {"program": start_program, "args": ["--play"], "env": {"NX_DATA_ROOT": "{install}/data"}},
        "config": [{"id": "main", "format": "ini", "file": [{"path": "{install}/data/pc-settings.ini"}],
                    "new": {"vsync": "1", "frame_cap": "60", "upscaler": "1", "antialiasing": "2",
                            "anisotropy": "16", "texture_lod_bias": "1", "shadow_scale": "2",
                            "internal_resolution": "3", "game_language": "0"}}],
        "settings": [
            {"id": "fullscreen", "label": "Full screen", "choices": [
                {"label": "Off", "set": {"fullscreen": "0"}}, {"label": "On", "set": {"fullscreen": "1"}}],
             "defaults": {"fullscreen": "0"}},
            {"id": "res", "label": "Internal resolution", "help": "What the game draws at. Original is the console's.",
             "choices": [{"label": "Original (900p)", "set": {"internal_resolution": "0"}},
                         {"label": "1080p", "set": {"internal_resolution": "3"}},
                         {"label": "1440p", "set": {"internal_resolution": "4"}},
                         {"label": "4K", "set": {"internal_resolution": "5"}},
                         {"label": "Native window", "set": {"internal_resolution": "6"}}],
             "defaults": {"internal_resolution": "3"}},
            {"id": "vsync", "label": "V-Sync", "help": "Fast shows the newest frame at each refresh without tearing.",
             "choices": [{"label": "On", "set": {"vsync": "0"}}, {"label": "Fast", "set": {"vsync": "1"}},
                         {"label": "Adaptive", "set": {"vsync": "2"}}, {"label": "Off", "set": {"vsync": "3"}}],
             "defaults": {"vsync": "1"}},
            {"id": "frame_cap", "label": "Frame rate cap", "help": "Mario Party Superstars timing is built around 60 FPS.",
             "choices": [{"label": "30 FPS", "set": {"frame_cap": "30"}},
                         {"label": "60 FPS", "set": {"frame_cap": "60"}}],
             "defaults": {"frame_cap": "60"}},
            {"id": "frame_gen", "label": "Frame Generation (120 FPS)",
             "help": "GPU optical-flow 2x interpolation for 120/144/240 Hz displays while keeping game physics at 60 Hz.",
             "choices": [{"label": "Off", "set": {"frame_gen": "0"}}, {"label": "On (120 FPS)", "set": {"frame_gen": "1"}}],
             "defaults": {"frame_gen": "0"}},
            {"id": "aspect_ratio", "label": "Aspect ratio",
             "help": "16:9 original or Ultrawide 21:9 / 32:9 camera support.",
             "choices": [{"label": "16:9 (Original)", "set": {"aspect_ratio": "0"}},
                         {"label": "21:9 (Ultrawide)", "set": {"aspect_ratio": "1"}},
                         {"label": "32:9 (Super Ultrawide)", "set": {"aspect_ratio": "2"}}],
             "defaults": {"aspect_ratio": "0"}},
            {"id": "button_icons", "label": "Button icons",
             "help": "Prompt icons shown in-game (Automatic matches your connected controller or keyboard).",
             "choices": [{"label": "Automatic", "set": {"button_icons": "0"}},
                         {"label": "Nintendo", "set": {"button_icons": "1"}},
                         {"label": "Xbox", "set": {"button_icons": "2"}},
                         {"label": "PlayStation", "set": {"button_icons": "3"}},
                         {"label": "Keyboard", "set": {"button_icons": "4"}}],
             "defaults": {"button_icons": "0"}},
            {"id": "upscaler", "label": "Upscaling", "choices": [
                {"label": "Bilinear", "set": {"upscaler": "0"}}, {"label": "FSR 1", "set": {"upscaler": "1"}}],
             "defaults": {"upscaler": "1"}},
            {"id": "antialiasing", "label": "Anti-aliasing", "choices": [
                {"label": "Off", "set": {"antialiasing": "0"}},
                {"label": "FXAA", "set": {"antialiasing": "1"}},
                {"label": "SMAA", "set": {"antialiasing": "2"}}],
             "defaults": {"antialiasing": "2"}},
            {"id": "anisotropy", "label": "Anisotropic filtering", "choices": [
                {"label": "Game default", "set": {"anisotropy": "0"}},
                *[{"label": f"{x}x", "set": {"anisotropy": str(x)}} for x in (2, 4, 8, 16)]],
             "defaults": {"anisotropy": "16"}},
            {"id": "texture_lod_bias", "label": "Texture sharpness (LOD bias)", "choices": [
                {"label": "Game default", "set": {"texture_lod_bias": "0"}},
                {"label": "Sharp (-0.5)", "set": {"texture_lod_bias": "1"}},
                {"label": "Very sharp (-1.0)", "set": {"texture_lod_bias": "2"}},
                {"label": "Ultra sharp (-1.5)", "set": {"texture_lod_bias": "3"}}],
             "defaults": {"texture_lod_bias": "1"}},
            {"id": "shadow_scale", "label": "Shadow resolution", "choices": [
                {"label": "1x (Original)", "set": {"shadow_scale": "1"}},
                {"label": "2x (High)", "set": {"shadow_scale": "2"}},
                {"label": "4x (Ultra)", "set": {"shadow_scale": "4"}}],
             "defaults": {"shadow_scale": "2"}},
            {"id": "game_language", "label": "Game language", "choices": [
                {"label": "English", "set": {"game_language": "0", "game_language_version": "2"}},
                {"label": "Italiano", "set": {"game_language": "1", "game_language_version": "2"}},
                {"label": "Deutsch", "set": {"game_language": "2", "game_language_version": "2"}},
                {"label": "Français", "set": {"game_language": "3", "game_language_version": "2"}},
                {"label": "Português (Brasil)", "set": {"game_language": "4", "game_language_version": "2"}},
                {"label": "Español", "set": {"game_language": "5", "game_language_version": "2"}},
                {"label": "한국어", "set": {"game_language": "6", "game_language_version": "2"}},
                {"label": "日本語", "set": {"game_language": "7", "game_language_version": "2"}},
                {"label": "Nederlands", "set": {"game_language": "8", "game_language_version": "2"}},
                {"label": "Русский", "set": {"game_language": "9", "game_language_version": "2"}},
                {"label": "Simplified Chinese", "set": {"game_language": "10", "game_language_version": "2"}},
                {"label": "Traditional Chinese", "set": {"game_language": "11", "game_language_version": "2"}},
                {"label": "Português", "set": {"game_language": "12", "game_language_version": "2"}},
                {"label": "Español (Latinoamérica)", "set": {"game_language": "13", "game_language_version": "2"}},
                {"label": "Français (Canada)", "set": {"game_language": "14", "game_language_version": "2"}},
                {"label": "English (UK)", "set": {"game_language": "15", "game_language_version": "2"}},
                {"label": "Thai", "set": {"game_language": "16", "game_language_version": "2"}},
                {"label": "Polski", "set": {"game_language": "17", "game_language_version": "2"}}],
             "defaults": {"game_language": "0"}},
            {"id": "lowvram", "label": "Low VRAM", "group": "Advanced", "advanced": True,
             "help": "For graphics cards with 4 GB or less.",
             "choices": [{"label": "Off", "set": {"low_vram_profile": "0"}}, {"label": "On", "set": {"low_vram_profile": "1"}}],
             "defaults": {"low_vram_profile": "0"}},
        ],
        "saves": ["{install}/data/user/save"],
        "folders": {"logs": [{"path": "{install}/data"}]},
        "exit_codes": {"0": "ok", "1": "SuperstarsRecomp stopped with an error: its log is data/nx.log"},
    }
    if repo:
        profile["repo"] = repo
    return profile


def drop_caches(folder):
    """Python's bytecode caches: never shipped (a .pyc keeps the path it was compiled at; Python makes them again)."""
    for base, dirs, files in os.walk(folder):
        for d in [d for d in dirs if d == "__pycache__"]:
            shutil.rmtree(os.path.join(base, d))
            dirs.remove(d)
        for f in files:
            if f.endswith((".pyc", ".pyo")):
                os.remove(os.path.join(base, f))


# Files that may say "OneDrive" (Windows' own known-folder names, FOLDERID_OneDrive / SkyDrive): the toolchain's
# Windows headers and import libraries, nothing else.
ONEDRIVE_OK = re.compile(r"(^|.*/)game-build/toolchain/.*\.(h|a|def)$", re.I)
GAME_FILE = re.compile(
    r"(^|/)(main|sdk|subsdk\d+|main\.npdm|rtld|mps_game\.dll|libmps_game\.so|mps_nros\.dll|libmps_nros\.so|"
    r"mps_minigames_\d+\.dll|libmps_minigames_\d+\.so)$|"
    r"\.(nso|nro|nca|nsp|xci|npdm|sarc|szs|bfres|bntx|bea|zs|byml|msbt|blarc|spv)$|"
    r"(^|/)(romfs|exefs|spirv|launcher_art)(/|$)", re.I)


TLDS = (b"com|org|net|edu|gov|mil|int|io|me|dev|app|co|info|biz|xyz|tech|online|email|mail|cloud|uk|de|fr|it|es|nl|be|"
        b"ch|at|se|no|fi|dk|pl|cz|pt|ie|ru|ua|jp|cn|kr|tw|hk|in|au|nz|ca|us|br|mx|ar|cl|eu|is|gg|tv|me|ai|so|to|ly|im")
EMAIL = re.compile(rb"[A-Za-z0-9._%+-]{1,64}@[A-Za-z0-9-]{1,63}(?:\.[A-Za-z0-9-]{1,63})*\.(?:" + TLDS +
                   rb")(?![A-Za-z0-9])", re.I)
THIRD_PARTY = ("game-build/python/", "game-build/toolchain/", "game-build/translator/")
EXTRA = os.path.join(REPO, "tools", "privacy-extra.txt")


def privacy_check(folder):
    """Fails the pack if anything in `folder` names the machine that packed it or holds the game."""
    home = os.path.expanduser("~")
    user = os.environ.get("USERNAME") or os.environ.get("USER") or getpass.getuser()
    needles = {
        "home folder": home.rstrip("\\/") + os.sep, "home folder (/)": home.replace("\\", "/").rstrip("/") + "/",
        "SuperWonders-private": "SuperWonders-private", "OneDrive": "OneDrive",
        "user folder": f"Users\\{user}", "user folder (/)": f"Users/{user}", "home (Linux)": f"/home/{user}/",
    }
    if os.path.isfile(EXTRA):
        with open(EXTRA, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line and not line.startswith("#"):
                    needles[f"a string from {os.path.basename(EXTRA)} #{len(needles)}"] = line
    pats = []
    for name, text in needles.items():
        for enc in ("utf-8", "utf-16-le"):
            pat = re.escape(text.encode(enc))
            if name == "OneDrive":
                pat = b"(?<!" + re.escape("FOLDERID_".encode(enc)) + b")" + pat
            if name.startswith("home"):
                c = b"[A-Za-z0-9_./\\\\-]"
                pat = (b"(?<!" + c + b")" if enc == "utf-8" else b"(?<!" + c + b"\x00)") + pat
            pats.append((name, re.compile(pat, re.I)))
    problems = []
    for base, dirs, files in os.walk(folder):
        dirs.sort()
        for f in sorted(files):
            p = os.path.join(base, f)
            rel = os.path.relpath(p, folder).replace(os.sep, "/")
            if GAME_FILE.search(rel) and not rel.startswith(("game-build/toolchain/", "game-build/python/")):
                problems.append(f"{rel}: looks like a game file")
            if os.path.islink(p):
                continue
            with open(p, "rb") as fh:
                data = fh.read()
            is_native_binary = data.startswith((b"\x7fELF", b"MZ", b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf"))
            is_third_party = any(rel.startswith(prefix) or f"/{prefix}" in f"/{rel}" for prefix in THIRD_PARTY)
            if not is_third_party and not is_native_binary:
                m = EMAIL.search(data) or EMAIL.search(data.replace(b"\x00", b""))
                if m:
                    problems.append(f"{rel}: contains an e-mail address ({m.group()!r})")
            for name, pat in pats:
                if name == "OneDrive" and ONEDRIVE_OK.search(rel):
                    continue
                m = pat.search(data)
                if m:
                    at = data[max(0, m.start() - 40):m.end() + 40]
                    problems.append(f"{rel}: contains {name} ({at!r})")
                    break
    if problems:
        print("privacy check FAILED: this release must not ship:")
        for line in problems[:60]:
            print("  " + line)
        if len(problems) > 60:
            print(f"  ... and {len(problems) - 60} more")
        raise SystemExit(1)
    print(f"privacy check: {folder}: nothing of this PC or of the game")


def write_manifest(folder, version):
    lines = ["mps-recomp-update-manifest 1", f"version {version}"]
    for base, dirs, files in os.walk(folder):
        dirs.sort()
        for name in sorted(files):
            p = os.path.join(base, name)
            rel = os.path.relpath(p, folder).replace(os.sep, "/")
            if rel == MANIFEST or os.path.islink(p):
                continue
            h = hashlib.sha256()
            with open(p, "rb") as f:
                for chunk in iter(lambda: f.read(1 << 20), b""):
                    h.update(chunk)
            lines.append(f"f {h.hexdigest()} {os.path.getsize(p)} {rel}")
    with open(os.path.join(folder, MANIFEST), "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    return len(lines) - 2


def archive(out, folder, version):
    if WIN:
        name = f"{TOP}-v{version}-Windows-x64.zip"
        with zipfile.ZipFile(os.path.join(out, name), "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
            for base, dirs, files in os.walk(folder):
                dirs.sort()
                for f in sorted(files):
                    p = os.path.join(base, f)
                    z.write(p, TOP + "/" + os.path.relpath(p, folder).replace(os.sep, "/"))
    else:
        name = f"{TOP}-v{version}-Linux-x64.tar.gz"
        with tarfile.open(os.path.join(out, name), "w:gz") as t:
            t.add(folder, arcname=TOP)
    return os.path.join(out, name)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", required=True, help="a build folder with NX_GAME_LIBRARY=ON")
    ap.add_argument("--out", required=True)
    ap.add_argument("--version", default=open(os.path.join(REPO, "VERSION")).read().strip())
    ap.add_argument("--repo", default="Buguinha0202/marioparty-recomp", help="the GitHub repository updates check (owner/name); empty disables")
    ap.add_argument("--sign", help="the repository owner's release key (PEM): writes <archive>.sig")
    ap.add_argument("--pubkey", default="", help="the release key's public half, for update.ini")
    ap.add_argument("--toolchain", help="llvm-mingw (Windows, optional for local dev packs)")
    ap.add_argument("--python", help="a CPython install (Windows, optional for local dev packs)")
    ap.add_argument("--site-packages", help=f"where {', '.join(PY_MODULES_REQUIRED)} are (default: this Python's)")
    ap.add_argument("--translator", help="a published spirv_harness (dotnet publish --self-contained)")
    ap.add_argument("--nstool", help="path to nstool executable for automatic .nsp/.xci unpacking")
    ap.add_argument("--linux-toolchain", help="Linux: clang, lld and a sysroot for game-build/toolchain")
    ap.add_argument("--linux-python", help="Linux: a relocatable Python with the modules, for game-build/python")
    ap.add_argument("--no-archive", action="store_true")
    if len(sys.argv) == 3 and sys.argv[1] == "--check-only":
        drop_caches(sys.argv[2])
        privacy_check(sys.argv[2])
        return 0
    a = ap.parse_args()
    out = os.path.abspath(a.out)
    folder = os.path.join(out, TOP)
    if os.path.exists(folder):
        shutil.rmtree(folder)
    exe = f"{GAME}.exe" if WIN else GAME
    required = [exe] + (["renhdrum.dll"] if WIN else [])
    optional = ["libc++.dll", "libunwind.dll"] if WIN else []
    for f in required:
        if not os.path.isfile(os.path.join(a.build, f)):
            raise SystemExit(f"{a.build}: no {f} (a build with NX_GAME_LIBRARY=ON)")
        copy(os.path.join(a.build, f), os.path.join(folder, f))
    for f in optional:
        p = os.path.join(a.build, f)
        if os.path.isfile(p):
            copy(p, os.path.join(folder, f))
    launcher_exe = f"{GAME}-launcher" + (".exe" if WIN else "")
    copy(os.path.join(a.build, exe), os.path.join(folder, launcher_exe))
    if os.path.isfile(os.path.join(a.build, f"{GAME}_game.dll")) or os.path.isfile(os.path.join(a.build, f"lib{GAME}_game.so")):
        print("note: the build's game code libraries (mps_game/mps_nros/mps_minigames) are not packed (they hold the game)")
    with open(os.path.join(folder, "VERSION"), "w", newline="\n") as f:
        f.write(a.version + "\n")
    with open(os.path.join(folder, "update.ini"), "w", newline="\n") as f:
        f.write("# Mario Party Superstars Recomp updates check this GitHub repository's releases. Empty: no checks.\n"
                f"repo={a.repo}\n"
                "# Optional release key public half. Empty: GitHub's SHA-256 of the file alone is checked.\n"
                f"pubkey={a.pubkey}\n")
    kit_id, bundled_python = pack_kit(os.path.join(folder, "game-build"), a)
    with open(os.path.join(folder, "recomplauncher.json"), "w", newline="\n") as f:
        json.dump(recomplauncher_json(a.version, a.repo, bundled_python), f, indent=2)
    sanitize_embedded_pdb_paths(folder)
    drop_caches(folder)
    privacy_check(folder)
    n = write_manifest(folder, a.version)
    print(f"{folder}: {n} files, {size(folder) / 1e6:.0f} MB, version {a.version}, kit {kit_id}")
    if not a.no_archive:
        arc = archive(out, folder, a.version)
        print(f"{arc}: {os.path.getsize(arc) / 1e6:.0f} MB")
        if a.sign:
            subprocess.run([sys.executable, os.path.join(REPO, "tools", "sign_update.py"), arc, a.sign], check=True)


if __name__ == "__main__":
    sys.exit(main())
