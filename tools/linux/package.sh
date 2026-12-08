#!/bin/bash
# tools/linux/package.sh: builds the portable SuperstarsRecomp Linux / Steam Deck release:
#   build/dist/SuperstarsRecomp-v<version>-Linux-x64.AppImage
#   build/dist/SuperstarsRecomp-v<version>-Linux-x64.tar.gz
#
# Env vars:
#   TRANSLATOR=<dir>   published linux-x64 spirv_harness (dotnet publish ... -r linux-x64 --self-contained)
#   NSTOOL=<path>      optional path to linux-x64 nstool binary for direct .nsp/.xci unpacking
#   REPO=<owner/name>  GitHub repo written to update.ini (default: Buguinha0202/SuperstarsRecomp)
set -euo pipefail
cd "$(dirname "$0")/../.."
L=$PWD/build/linux/x86_64
B=$L/game
T=$L/toolchain
PYDIR=$L/python
OUTDIR=$PWD/build/dist
VERSION=$(tr -d '\r' < VERSION)
NAME=SuperstarsRecomp-v$VERSION-Linux-x64
JOBS=$(nproc)
PY=${PYTHON:-python3}
GCCV=$(ls /usr/lib/gcc/x86_64-linux-gnu | sort -n | tail -1)
LLVM_DIR=$(ls -d /usr/lib/llvm-* 2>/dev/null | sort -V | tail -1)
LLVM_VER=$(basename "$LLVM_DIR" | sed 's/llvm-//')
: "${TRANSLATOR:?TRANSLATOR=<a published linux-x64 spirv_harness>}"
: "${LLVM_DIR:?No /usr/lib/llvm-* installation found (install clang and lld)}"

fetch() {
    mkdir -p build/linux/src
    [ -f "build/linux/src/$3" ] || { curl -fsSL --retry 3 -o "build/linux/src/$3.part" "$1" && mv "build/linux/src/$3.part" "build/linux/src/$3"; }
    echo "$2  build/linux/src/$3" | sha256sum -c --quiet
}

# ---- 1. Build mps runtime (NX_GAME_LIBRARY=ON, SDL3 statically bundled for SteamOS / glibc 2.35+ compatibility)
cmake -S . -B "$B" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DNX_GAME=mps \
    -DNX_GAME_LIBRARY=ON \
    -DNX_SDL_BUNDLED=ON \
    -DCMAKE_C_COMPILER="$LLVM_DIR/bin/clang" \
    -DCMAKE_CXX_COMPILER="$LLVM_DIR/bin/clang++" \
    -DNX_GEN_DIR="$L/no-gen"
ninja -C "$B" -j"$JOBS" mps mps_art_decode
if nm "$B/mps" 2>/dev/null | grep -q ' main_[0-9a-f]\{8\}'; then
    echo "$B/mps has game code linked in"
    exit 1
fi

# ---- 2. Portable clang + lld + minimal glibc/libstdc++ sysroot for on-device game-build compilation
rm -rf "$T" && mkdir -p "$T/bin" "$T/lib"
cp -L "$LLVM_DIR/bin/clang" "$T/bin/clang"
printf '#!/bin/sh\nexec "$(dirname "$0")/clang" --driver-mode=g++ "$@"\n' > "$T/bin/clang++"
chmod +x "$T/bin/clang++"
cp -L "$LLVM_DIR/bin/lld" "$T/bin/ld.lld"
mkdir -p "$T/lib/clang"
cp -RL "$LLVM_DIR/lib/clang/$LLVM_VER" "$T/lib/clang/"

needed() { readelf -d "$1" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'; }
BASE='^(libc|libm|libdl|libpthread|librt|libstdc\+\+|libgcc_s)\.so|^ld-linux'
todo=("$T/bin/clang" "$T/bin/ld.lld")
while [ ${#todo[@]} -gt 0 ]; do
    f=${todo[0]}; todo=("${todo[@]:1}")
    for n in $(needed "$f"); do
        [[ $n =~ $BASE ]] && continue
        [ -e "$T/lib/$n" ] && continue
        src=$(ldconfig -p | sed -n "s/^\s*$n (libc6,x86-64) => //p" | head -1)
        [ -n "$src" ] || src=$(find "$LLVM_DIR/lib" -name "$n" 2>/dev/null | head -1)
        [ -n "$src" ] || { echo "toolchain: $(basename "$f") needs $n, not found"; exit 1; }
        cp -L "$src" "$T/lib/$n" && patchelf --set-rpath '$ORIGIN' "$T/lib/$n"
        todo+=("$T/lib/$n")
    done
done
patchelf --set-rpath '$ORIGIN/../lib' "$T/bin/clang" "$T/bin/ld.lld"

S=$T/sysroot
for pkg in libc6-dev linux-libc-dev "libstdc++-$GCCV-dev" "libgcc-$GCCV-dev" libc6 libstdc++6 libgcc-s1; do
    dpkg -L "$pkg" 2>/dev/null | while read -r f; do
        [ -f "$f" ] || [ -L "$f" ] || continue
        case $f in /usr/share/*|/etc/*|/usr/lib/x86_64-linux-gnu/gconv/*|/sbin/*|/usr/bin/*|/usr/sbin/*) continue ;; esac
        mkdir -p "$S$(dirname "$f")" && cp -L "$f" "$S$f" 2>/dev/null || true
    done
done
# Ubuntu 24.04 is merged-usr (/lib -> /usr/lib), so dpkg -L copies into $S/usr/lib/x86_64-linux-gnu/
# while GNU linker scripts (libc.so, libm.so) still reference /lib/x86_64-linux-gnu/ and /lib64/.
"$PY" - "$S" <<'PYEOF'
import os
import re
import sys

sysroot = sys.argv[1]
lib_root = os.path.join(sysroot, "usr", "lib")
if not os.path.isdir(lib_root):
    raise SystemExit(f"sysroot missing {lib_root}")

checked = set()
for dirpath, _, filenames in os.walk(lib_root):
    for fn in sorted(filenames):
        if not fn.endswith(".so"):
            continue
        p = os.path.join(dirpath, fn)
        if not os.path.isfile(p) or os.path.getsize(p) > 65536:
            continue
        with open(p, "rb") as fh:
            raw = fh.read()
        if raw.startswith(b"\x7fELF"):
            continue
        text = raw.decode("utf-8", errors="ignore")
        if not any(tok in text for tok in ("GNU ld script", "GROUP", "INPUT")):
            continue

        updated = re.sub(r"(?<!/usr)/lib/x86_64-linux-gnu/", "/usr/lib/x86_64-linux-gnu/", text)
        updated = re.sub(r"(?<!/usr)/lib64/", "/usr/lib/x86_64-linux-gnu/", updated)
        if updated != text:
            with open(p, "wb") as fh:
                fh.write(updated.encode("utf-8"))

        rel = os.path.relpath(p, sysroot)
        print(f"[sysroot] linker script {rel}:\n{updated.rstrip()}")
        checked.add(fn)

        for ref in re.findall(r"/(?:usr/)?lib[^\s(),]+", updated):
            target = os.path.join(sysroot, ref.lstrip("/"))
            if not os.path.exists(target):
                raise SystemExit(f"sysroot linker script {rel} references missing path: {ref}")

for req in ("libm.so", "libc.so"):
    if req not in checked:
        raise SystemExit(f"sysroot did not verify required linker script: {req}")
PYEOF
if [ -f "$S/usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2" ]; then
    mkdir -p "$S/lib64"
    cp -L "$S/usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2" "$S/lib64/ld-linux-x86-64.so.2"
fi
"$T/bin/clang++" --sysroot="$S" --gcc-toolchain="$S/usr" -fuse-ld=lld \
    -O2 -std=gnu++20 -fPIC -shared -Wl,-Bsymbolic -Wl,--no-undefined -x c++ - -lm -o /tmp/mps_sysroot_test.so <<'CPPEOF'
#include <cmath>
#include <vector>
extern "C" double f(double x) {
    std::vector<double> v{x};
    return std::sin(v[0]);
}
CPPEOF
readelf -d /tmp/mps_sysroot_test.so | grep NEEDED || true
rm -f /tmp/mps_sysroot_test.so
echo "toolchain: $(du -sh "$T" | cut -f1) (LLVM $LLVM_VER, GCC $GCCV)"

# ---- 3. Relocatable CPython (python-build-standalone) with required setup modules
fetch https://github.com/astral-sh/python-build-standalone/releases/download/20261026/cpython-3.12.16+20261026-x86_64-unknown-linux-gnu-install_only.tar.gz \
      6a79e922e50006b601f29e688407659da1c2b86ebcd4e9c7254cf234be8b89de python-3.12.16.tar.gz
rm -rf "$PYDIR" && mkdir -p "$PYDIR" && tar -xzf build/linux/src/python-3.12.16.tar.gz -C "$PYDIR" --strip-components=1
PYTHONDONTWRITEBYTECODE=1 "$PYDIR/bin/python3" -m pip install -q --no-warn-script-location --no-compile \
    capstone==5.0.9 lz4==4.4.5 zstandard==0.25.0 fonttools==4.68.0
for f in "$PYDIR/bin/"*; do
    if [ -f "$f" ] && [ "$(head -c 2 "$f")" = "#!" ]; then
        sed -i '1s|^#!.*python.*|#!/usr/bin/env python3|' "$f"
    fi
done
rm -rf "$PYDIR/lib/python3.12/test" "$PYDIR/lib/python3.12/idlelib" "$PYDIR/lib/python3.12/tkinter" "$PYDIR/share"
find "$PYDIR" -name __pycache__ -prune -exec rm -rf {} +
find "$PYDIR" -type l | while read -r l; do t=$(readlink -f "$l"); rm "$l"; cp "$t" "$l"; done
find "$T" -type l | while read -r l; do t=$(readlink -f "$l"); rm "$l"; cp "$t" "$l"; done

# ---- 4. Pack release folder & portable .tar.gz via tools/pack_release.py
PACK_ARGS=(
    --build "$B"
    --out "$L/release"
    --version "$VERSION"
    --repo "${REPO-Buguinha0202/SuperstarsRecomp}"
    --translator "$TRANSLATOR"
    --linux-toolchain "$T"
    --linux-python "$PYDIR"
)
if [ -n "${NSTOOL:-}" ] && [ -f "$NSTOOL" ]; then
    PACK_ARGS+=(--nstool "$NSTOOL")
fi
"$PY" tools/pack_release.py "${PACK_ARGS[@]}"
mkdir -p "$OUTDIR" && mv "$L/release/$NAME.tar.gz" "$OUTDIR/"

# ---- 5. Build AppImage (extract-and-run so no FUSE is needed on CI/containers)
APPDIR=$L/AppDir
rm -rf "$APPDIR" && mkdir -p "$APPDIR/usr/bin" && cp -a "$L/release/SuperstarsRecomp/." "$APPDIR/usr/bin/"
cp "$L/release/SuperstarsRecomp/recomplauncher.json" "$APPDIR/recomplauncher.json"
cp tools/linux/AppRun "$APPDIR/" && chmod +x "$APPDIR/AppRun"
cp tools/linux/superstarsrecomp.desktop "$APPDIR/"
if [ -f assets/mps_app.svg ]; then
    cp assets/mps_app.svg "$APPDIR/superstarsrecomp.svg"
elif [ -f assets/wonder_app.svg ]; then
    cp assets/wonder_app.svg "$APPDIR/superstarsrecomp.svg"
fi
[ -f "$APPDIR/superstarsrecomp.svg" ] && ln -sf superstarsrecomp.svg "$APPDIR/.DirIcon"
"$PY" tools/pack_release.py --check-only "$APPDIR"

fetch https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage \
      ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0 appimagetool-x86_64.AppImage
fetch https://github.com/AppImage/type2-runtime/releases/download/20251108/runtime-x86_64 \
      2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d runtime-x86_64
chmod +x build/linux/src/appimagetool-x86_64.AppImage
rm -f "$OUTDIR/$NAME.AppImage"
APPIMAGE_EXTRACT_AND_RUN=1 ARCH=x86_64 build/linux/src/appimagetool-x86_64.AppImage --no-appstream \
    --runtime-file build/linux/src/runtime-x86_64 "$APPDIR" "$OUTDIR/$NAME.AppImage"
ls -la "$OUTDIR/$NAME.AppImage" "$OUTDIR/$NAME.tar.gz"
