#!/usr/bin/env python3
"""Verify tools/gamebuild.py emits correct library names and compiler/linker flags for Windows, Linux, and macOS."""
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))

import gamebuild


def main():
    assert gamebuild.platform_lib_names(True, False, "mps") == ("mps_game.dll", "mps_nros.dll", ".dll")
    assert gamebuild.platform_lib_names(False, False, "mps") == ("libmps_game.so", "libmps_nros.so", ".so")
    assert gamebuild.platform_lib_names(False, True, "mps") == ("libmps_game.dylib", "libmps_nros.dylib", ".dylib")

    win_cxx, win_ld = gamebuild.platform_build_flags(True, False, "AMD64")
    assert "-march=x86-64-v2" in win_cxx
    assert "-shared" in win_ld

    lin_cxx, lin_ld = gamebuild.platform_build_flags(False, False, "x86_64")
    assert "-march=x86-64-v2" in lin_cxx
    assert "-Wl,-Bsymbolic" in lin_ld
    assert "-Wl,--no-undefined" in lin_ld
    assert "-fno-semantic-interposition" in lin_cxx

    mac_arm_cxx, mac_arm_ld = gamebuild.platform_build_flags(False, True, "arm64")
    assert "-march=armv8.2-a+crypto" in mac_arm_cxx
    assert "-march=x86-64-v2" not in mac_arm_cxx
    assert "-fno-semantic-interposition" not in mac_arm_cxx
    assert "-dynamiclib" in mac_arm_ld
    assert "-Wl,-undefined,error" in mac_arm_ld
    assert "-Wl,-Bsymbolic" not in mac_arm_ld
    assert "-Wl,--no-undefined" not in mac_arm_ld

    mac_x64_cxx, mac_x64_ld = gamebuild.platform_build_flags(False, True, "x86_64")
    assert "-march=x86-64-v2" in mac_x64_cxx
    assert "-dynamiclib" in mac_x64_ld
    assert "-Wl,-undefined,error" in mac_x64_ld

    print("gamebuild_platform_test: PASS")


if __name__ == "__main__":
    main()
