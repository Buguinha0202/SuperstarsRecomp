# Mario Party Superstars Recomp

An experimental native Windows x86-64 static recompilation of **Mario Party Superstars** (Nintendo Switch, base version `1.0.0`, Title ID `01006FE013472000`) using a Vulkan NVN graphics backend, forked from [SuperWonders](https://github.com/vfjoo888/SuperWonders).

> [!IMPORTANT]
> **No game files are included.** This repository contains only source code, recompiler tooling, and runtime code. It does **not** include game dumps, ExeFS/RomFS, firmware, encryption keys, shaders, or compiled game libraries. You must supply your own legally obtained copy of *Mario Party Superstars* (v1.0.0).

## Current Status (Early Alpha)

This project is an early alpha build and still has known bugs, missing polish, and hardware-dependent rough edges.

What is currently working:
- Native Windows x86-64 execution via static AArch64-to-C++ recompilation (`main`, `subsdk0`, `subsdk1`, `sdk`) plus dynamic NRO modules (menus, boards, modes, and minigames).
- Vulkan renderer with asynchronous pipeline preparation, disk pipeline caching, and 60 FPS gameplay.
- High-resolution scaling (Original 900p, 1080p, 1440p, 4K, Native window) with dynamic resolution scaling disabled to preserve board and character detail.
- In-game settings menu (**F1**) with graphics presets, FSR 1 upscaling, FXAA/SMAA anti-aliasing, up to 16x anisotropic filtering, texture LOD sharpness, shadow resolution scaling (1x/2x/4x), audio/language selection, keyboard & controller remapping, and performance overlay.
- RecompLauncher profile (`recomplauncher.json`) and automated setup pipeline (`tools/setup_game.py` + `tools/gamebuild.py`).

## Using with RecompLauncher

1. Download the Windows release ZIP from [GitHub Releases](https://github.com/Buguinha0202/marioparty-recomp/releases) (or open it through **RecompLauncher**).
2. Select your own **Mario Party Superstars v1.0.0** `.nsp` or `.xci` file (with your `prod.keys`, shared once across all Switch games in RecompLauncher) — or an already-extracted folder containing `exefs/` and `romfs/`.
3. RecompLauncher will automatically unpack the game (if `.nsp`/`.xci`), translate shaders, and compile the native game code libraries (`mps_game.dll`, `mps_nros.dll`, `mps_minigames_*.dll`) locally on your PC, then launch `mps.exe --play`.

## Project Layout

- `recomp/` — AArch64 analysis and C++ code-generation tools.
- `runtime/` — Native Switch HLE runtime, audio, input, overlay menu, and Vulkan NVN graphics backend (`runtime/src/nvn/`).
- `games/mps/` — *Mario Party Superstars* specific runtime hooks and integration.
- `tools/` — Extraction, shader translation, code-building (`gamebuild.py`), headless setup (`setup_game.py`), and release packaging (`pack_release.py`).

## Credits & Licensing

- Forked from **[vfjoo888/SuperWonders](https://github.com/vfjoo888/SuperWonders)**, built on top of the Switch static recompilation runtime & NVN/Vulkan framework (including contributions from the SuperWonders community and Ryujinx shader translator).
- Project source is licensed under the MIT License in [LICENSE](LICENSE). Third-party notices are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- *Mario Party Superstars* and *Nintendo Switch* are trademarks of Nintendo. This is an unofficial fan project and is not affiliated with or endorsed by Nintendo.
