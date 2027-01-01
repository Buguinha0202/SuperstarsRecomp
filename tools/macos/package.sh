#!/bin/bash
# tools/macos/package.sh: builds the portable SuperstarsRecomp macOS Apple Silicon (arm64) release:
#   build/dist/SuperstarsRecomp-v<version>-macOS-arm64.zip (containing SuperstarsRecomp.app)
#
# Env vars:
#   TRANSLATOR=<dir>     published osx-arm64 spirv_harness (dotnet publish ... -r osx-arm64 --self-contained)
#   NSTOOL=<path>        optional path to macOS nstool binary for direct .nsp/.xci unpacking
#   PYTHON_BUNDLE=<dir>  optional relocatable CPython (bin/python3 with capstone, lz4, zstandard, fontTools)
#   REPO=<owner/name>    GitHub repo written to update.ini (default: Buguinha0202/SuperstarsRecomp)
set -euo pipefail
cd "$(dirname "$0")/../.."

M="$PWD/build/macos/arm64"
B="$M/game"
OUTDIR="$PWD/build/dist"
VERSION="${VERSION:-$(tr -d '\r\n' < VERSION)}"
REPO="${REPO:-Buguinha0202/SuperstarsRecomp}"
NAME="SuperstarsRecomp-v${VERSION}-macOS-arm64"
APP="$OUTDIR/SuperstarsRecomp.app"
MACOS="$APP/Contents/MacOS"
RES="$APP/Contents/Resources"
STAGE="$MACOS"
JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"
: "${TRANSLATOR:?TRANSLATOR=<a published osx-arm64 spirv_harness directory>}"

# ---- 1. Build mps runtime (NX_GAME_LIBRARY=ON, SDL3 statically bundled) ----
cmake -S . -B "$B" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DNX_GAME=mps \
    -DNX_GAME_LIBRARY=ON \
    -DNX_SDL_BUNDLED=ON \
    -DNX_TESTS=OFF \
    -DNX_GEN_DIR="$M/no-gen"
ninja -C "$B" -j"$JOBS" -k 20 mps mps_art_decode
if nm "$B/mps" 2>/dev/null | grep -q ' _\?main_[0-9a-f]\{8\}'; then
    echo "error: $B/mps has game code linked in"
    exit 1
fi

# ---- 2. Stage .app bundle ----
rm -rf "$APP"
mkdir -p "$STAGE/lib" "$STAGE/game-build/tools/fonts" "$STAGE/game-build/tools/maxwell" \
    "$STAGE/game-build/recomp" "$STAGE/game-build/include/nx" "$STAGE/game-build/translator" \
    "$RES"

cat > "$APP/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleExecutable</key>
    <string>SuperstarsRecomp</string>
    <key>CFBundleIdentifier</key>
    <string>io.github.buguinha0202.superstarsrecomp</string>
    <key>CFBundleName</key>
    <string>SuperstarsRecomp</string>
    <key>CFBundleDisplayName</key>
    <string>SuperstarsRecomp</string>
    <key>CFBundleVersion</key>
    <string>${VERSION}</string>
    <key>CFBundleShortVersionString</key>
    <string>${VERSION}</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>LSMinimumSystemVersion</key>
    <string>13.0</string>
    <key>NSHighResolutionCapable</key>
    <true/>
</dict>
</plist>
EOF

cp "$B/mps" "$STAGE/mps"
chmod 755 "$STAGE/mps"

# Bundle Vulkan loader + MoltenVK + ICD json
VK_PREFIX="$(brew --prefix vulkan-loader)"
MVK_PREFIX="$(brew --prefix molten-vk)"
cp -L "$VK_PREFIX/lib/libvulkan.1.dylib" "$STAGE/lib/libvulkan.1.dylib"
cp -L "$MVK_PREFIX/lib/libMoltenVK.dylib" "$STAGE/lib/libMoltenVK.dylib"
chmod 755 "$STAGE/lib/libvulkan.1.dylib" "$STAGE/lib/libMoltenVK.dylib"
cat > "$STAGE/lib/MoltenVK_icd.json" <<'EOF'
{
    "file_format_version": "1.0.0",
    "ICD": {
        "library_path": "./libMoltenVK.dylib",
        "api_version": "1.2.0"
    }
}
EOF

# Pack game-build/ matching runtime/src/launcher/launcher.cpp and tools/gamebuild.py
cp tools/gamebuild.py "$STAGE/game-build/gamebuild.py"
cp tools/setup_game.py "$STAGE/game-build/setup_game.py"
cp recomp/*.py "$STAGE/game-build/recomp/"
cp tools/nso2bin.py "$STAGE/game-build/tools/nso2bin.py"
[ -f tools/extract_mps_art.py ] && cp tools/extract_mps_art.py "$STAGE/game-build/tools/extract_mps_art.py"
[ -f "$B/mps_art_decode" ] && { cp "$B/mps_art_decode" "$STAGE/game-build/tools/mps_art_decode"; chmod 755 "$STAGE/game-build/tools/mps_art_decode"; }
[ -f tools/fonts/make_button_font.py ] && cp tools/fonts/make_button_font.py "$STAGE/game-build/tools/fonts/make_button_font.py"
: > "$STAGE/game-build/tools/__init__.py"
cp tools/maxwell/*.py "$STAGE/game-build/tools/maxwell/"
for h in cpu.h module.h gamelib.h; do
    cp "runtime/include/nx/$h" "$STAGE/game-build/include/nx/$h"
done
cp runtime/src/gamelib_entry.cpp "$STAGE/game-build/gamelib_entry.cpp"

# Self-contained osx-arm64 spirv_harness translator
cp -R "$TRANSLATOR/." "$STAGE/game-build/translator/"
find "$STAGE/game-build/translator" -name '*.pdb' -delete
for exe in spirv_harness createdump; do
    [ -f "$STAGE/game-build/translator/$exe" ] && chmod 755 "$STAGE/game-build/translator/$exe"
done

# Optional nstool for direct .nsp/.xci unpacking
if [ -n "${NSTOOL:-}" ]; then
    if [ ! -f "$NSTOOL" ]; then
        echo "error: NSTOOL='$NSTOOL' does not exist" >&2
        exit 1
    fi
    cp -L "$NSTOOL" "$STAGE/game-build/tools/nstool"
    chmod 755 "$STAGE/game-build/tools/nstool"
fi

# Optional bundled CPython (install_only tarball from python-build-standalone with capstone/lz4/zstandard/fontTools)
PY_FOR_ID="python3"
if [ -n "${PYTHON_BUNDLE:-}" ] && [ -d "$PYTHON_BUNDLE" ]; then
    cp -R "$PYTHON_BUNDLE" "$STAGE/game-build/python"
    find "$STAGE/game-build/python" -name '__pycache__' -prune -exec rm -rf {} +
    PY_FOR_ID="$STAGE/game-build/python/bin/python3"
fi

KIT_ID="$("$PY_FOR_ID" -I -B "$STAGE/game-build/gamebuild.py" id)"
printf '%s\n' "$KIT_ID" > "$STAGE/game-build/kit-id.txt"

# Launcher script (sets local MoltenVK ICD and Vulkan loader path)
cat > "$STAGE/SuperstarsRecomp" <<'EOF'
#!/bin/bash
DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
export VK_ICD_FILENAMES="$DIR/lib/MoltenVK_icd.json"
export VK_DRIVER_FILES="$DIR/lib/MoltenVK_icd.json"
export DYLD_FALLBACK_LIBRARY_PATH="$DIR/lib:${DYLD_FALLBACK_LIBRARY_PATH:-}"
exec "$DIR/mps" "$@"
EOF
chmod 755 "$STAGE/SuperstarsRecomp"

printf 'repo=%s\n' "$REPO" > "$STAGE/update.ini"

cat > "$RES/README-macOS.txt" <<EOF
SuperstarsRecomp v${VERSION} — macOS Apple Silicon (arm64, Beta / Experimental)
==============================================================================

First-time setup:
1. Install Apple Command Line Tools (provides clang++ for compiling your game copy):
     xcode-select --install
2. If macOS Gatekeeper blocks the downloaded app, clear the quarantine attribute:
     xattr -dr com.apple.quarantine SuperstarsRecomp.app
3. Open SuperstarsRecomp.app (double-click, or launch via RecompLauncher).
4. Pick your own Mario Party Superstars copy (.nsp/.xci + prod.keys, or extracted exefs/romfs).

Notes:
- This macOS build runs via MoltenVK and is currently marked Beta / Experimental.
- Saves, settings, and compiled game libraries are stored in ./data inside the app bundle (portable)
  or ~/Library/Application Support/SuperstarsRecomp.
- No Nintendo game files, keys, shaders, or copyrighted assets are included.
EOF

# Ad-hoc sign all Mach-O binaries/dylibs so Apple Silicon never SIGKILLs on unsigned code
while IFS= read -r -d '' f; do
    if file "$f" | grep -q 'Mach-O'; then
        codesign --force --sign - "$f" >/dev/null 2>&1 || true
    fi
done < <(find "$APP" -type f \( -name '*.dylib' -o -name 'mps' -o -name 'mps_art_decode' -o -name 'nstool' -o -name 'spirv_harness' -o -name 'createdump' \) -print0)
codesign --force --sign - "$APP" >/dev/null 2>&1 || true
if [ -n "${NSTOOL:-}" ]; then
    test -x "$STAGE/game-build/tools/nstool"
    codesign --verify "$STAGE/game-build/tools/nstool"
fi

# Write mps-manifest.txt matching tools/pack_release.py format
python3 - "$STAGE" "$VERSION" <<'PYEOF'
import hashlib
import os
import sys

folder, version = sys.argv[1], sys.argv[2]
manifest = "mps-manifest.txt"
lines = ["mps-recomp-update-manifest 1", f"version {version}"]
for base, dirs, files in os.walk(folder):
    dirs.sort()
    for name in sorted(files):
        p = os.path.join(base, name)
        rel = os.path.relpath(p, folder).replace(os.sep, "/")
        if rel == manifest or os.path.islink(p):
            continue
        h = hashlib.sha256()
        with open(p, "rb") as fh:
            for chunk in iter(lambda: fh.read(1 << 20), b""):
                h.update(chunk)
        lines.append(f"f {h.hexdigest()} {os.path.getsize(p)} {rel}")
with open(os.path.join(folder, manifest), "w", encoding="utf-8", newline="\n") as fh:
    fh.write("\n".join(lines) + "\n")
print(f"{folder}: {len(lines) - 2} files, version {version}")
PYEOF

# Create .zip archive containing SuperstarsRecomp.app (preserves permissions & symlinks)
rm -f "$OUTDIR/$NAME.zip"
ditto -c -k --keepParent "$APP" "$OUTDIR/$NAME.zip"
ls -la "$OUTDIR/$NAME.zip"
