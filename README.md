<div align="center">

# SuperstarsRecomp

**A native Windows x86-64 static recompilation of *Mario Party Superstars* (Nintendo Switch)**

[![Platform](https://img.shields.io/badge/platform-Windows%20x64-0078D6?style=flat-square&logo=windows)](https://github.com/Buguinha0202/SuperstarsRecomp/releases)
[![Graphics](https://img.shields.io/badge/graphics-Vulkan%201.3%2B-AC162C?style=flat-square&logo=vulkan)](https://github.com/Buguinha0202/SuperstarsRecomp/releases)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue?style=flat-square)](LICENSE)

<p>
  <a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>
</p>

</div>

---

> [!IMPORTANT]
> **No copyrighted game files are included.** This repository contains only source code, static recompilation tooling, and the native runtime. It does **not** include game dumps (`.nsp`/`.xci`), ExeFS/RomFS, firmware, encryption keys (`prod.keys`), translated shaders, artwork, or compiled game DLLs. You must supply your own legally obtained copy of **Mario Party Superstars v1.0.0, v1.1.0, or v1.1.1** (Title ID `01006FE013472000`).

---

## Overview

**SuperstarsRecomp** statically recompiles *Mario Party Superstars*' AArch64 Switch binaries (`main`, `subsdk0`, `subsdk1`, `sdk`, and every dynamic `.nro` board, menu, and minigame module) into native x86-64 C++ DLLs, paired with a custom Vulkan NVN graphics backend, HLE Switch OS layer, and an integrated HD launcher.

No emulator, no JIT overhead — just native PC execution with crisp high-resolution visuals, rock-solid 60 FPS pacing, and one-click setup.

## Features

- **Native x86-64 Execution** — Full static recompilation of core modules and 100+ dynamic NRO modules (menus, boards, Mt. Minigames, and all minigames).
- **Accurate Bezel Engine Rendering (Vulkan)**
  - Native `NVN_DEPTH_MODE_NEAR_IS_ZERO` (`[0, 1]`) clip-space depth for crisp Depth of Field, shadows, and post-processing across all minigames.
  - Full support for Switch SDK 11/12 raw Maxwell compute shaders (`bezel_shape_anim` vertex morphing, `clustered_culling`, and GPU VFXB particles).
  - Dynamic Resolution Scaling (DRS) locked at 100% so boards, close-ups, and minigames never drop resolution.
  - Coalesced Vulkan submits, asynchronous pipeline compilation, and persistent on-disk pipeline caching for stutter-free **60 FPS**.
- **PC Graphics & Quality-of-Life Enhancements (In-Game Menu via `F1`)**
  - Internal resolution scaling: **Original (900p)**, **1080p**, **1440p**, **4K**, or **Native Window** (with aspect-preserving pillarboxing on ultrawide displays), plus optional **HDR** output.
  - **Frame Generation (120 FPS)** built-in via Vulkan optical-flow compute shader (for 120/144/240 Hz displays while keeping 60 Hz game physics accurate).
  - **FSR 1** upscaling, **FXAA / SMAA** anti-aliasing, up to **16× anisotropic filtering**, texture LOD sharpness, and **1× / 2× / 4× shadow resolution**.
  - **Dynamic Button Icons** (auto-detected or manually selectable): **Nintendo**, **Xbox**, **PlayStation**, and **Keyboard**.
  - **Flexible Local & LAN Multiplayer:** plug-and-play SDL3 gamepads (including native **DualSense HD Rumble**), keyboard remapping, **Keyboard as Player 1** + controllers starting at Player 2, and **UDP LAN Multiplayer (`nn::ldn`)** for Local Wireless over LAN / Radmin VPN / ZeroTier / Hamachi (`NX_LDN_PORT` / `NX_LDN_PEER`).
  - **In-Game Software Keyboard (`nn::swkbd`)** rendered directly in the ImGui overlay, **Discord Rich Presence** (live board/minigame status), and **4× Fast-Forward (`Tab`)** to speed up CPU turns.
  - Multi-language selector (including English, Português do Brasil, Español, Français, Deutsch, Italiano, 日本語, 한국어, and more) and live performance overlay.
- **Zero-Friction Setup**
  - Direct `.nsp` / `.xci` unpacking via bundled `nstool` — or point to an already-extracted `exefs/` + `romfs/` folder.
  - Automatic `prod.keys` detection (from Switch emulator directories or shared once in **RecompLauncher**).
  - Automatic extraction of official HD launcher artwork directly from your own RomFS.

## Requirements

| Component | Requirement |
| :--- | :--- |
| **OS** | Windows 10 / 11 (64-bit) |
| **GPU** | Vulkan 1.3+ compatible GPU (NVIDIA, AMD, or Intel) with updated drivers |
| **Game Copy** | *Mario Party Superstars* **v1.0.0, v1.1.0, or v1.1.1** (Title ID `01006FE013472000`) — `.nsp`, `.xci`, or extracted `exefs/` + `romfs/` |
| **Keys** | Your own `prod.keys` (only needed when unpacking `.nsp` / `.xci`) |

## Installation

### Option 1: RecompLauncher (Recommended)
1. Download the latest `SuperstarsRecomp-v*-Windows-x64.zip` from [**GitHub Releases**](https://github.com/Buguinha0202/SuperstarsRecomp/releases) or install directly through **RecompLauncher**.
2. Select your **Mario Party Superstars v1.0.0** `.nsp` / `.xci` file (RecompLauncher automatically reuses your shared `prod.keys`) or an extracted folder containing `exefs/` and `romfs/`.
3. Wait for the one-time setup to unpack assets, translate shaders, and compile the native game libraries locally on your PC, then click **Play**.

### Option 2: Standalone Launcher
1. Download and extract `SuperstarsRecomp-v*-Windows-x64.zip` anywhere on your PC.
2. Run `mps-launcher.exe`.
3. Choose your `.nsp` / `.xci` file (or extracted folder) and click **Start Setup** — `prod.keys` is auto-detected if already present alongside the game or in standard Switch emulator folders.
4. Once setup finishes, click **Play**. Press **`F1`** anytime in-game to open the settings overlay.

## Controls & Shortcuts

- **Controllers:** Plug-and-play support for Xbox, PlayStation (DualSense with HD Rumble / DualShock), Nintendo Switch Pro Controller, Joy-Con, and generic SDL3 gamepads (supports 4-player local multiplayer!).
- **Keyboard:** Full keyboard mapping available in `F1 → Controls`, plus separate Keyboard P1 / Controllers P2–P4 mode.
- **`F1`:** Open / close the in-game Graphics, Audio, Input, and Language menu.
- **`Alt + Enter`:** Toggle fullscreen.

## Project Structure

```text
SuperstarsRecomp/
├── recomp/         # AArch64 binary analysis & static C++ code generator
├── runtime/        # Switch HLE OS, audio, input, ImGui overlay, launcher & Vulkan NVN backend
├── games/mps/      # Mario Party Superstars game-specific hooks & integration
└── tools/          # Asset/shader extraction, SPIR-V harness, build driver & release packager
```

## FAQ

- **Why does the first-time setup take a few minutes?**
  Because no game code or shaders are distributed in the ZIP. Your PC statically translates the Switch shaders to SPIR-V and compiles your own game binaries into native x86-64 DLLs **once**. Every launch after that is instant.
- **Can it run above 60 FPS?**
  *Mario Party Superstars* hardcodes `1/60` delta-time constants and 60 Hz frame-counted logic across 100+ minigames, so native game simulation stays locked to **60 FPS** to keep physics and timers 100% accurate. For 120/144/240 Hz displays, enable the built-in **Frame Generation (120 FPS)** option in `F1 → Video` (GPU optical-flow 2× interpolation).
- **Where are my saves stored?**
  Saves are stored locally in `data/user/save/` inside your installation folder.

## Credits & Legal

- Built on top of the Switch static recompilation runtime and Vulkan NVN backend originally created by **[vfjoo888/SuperWonders](https://github.com/vfjoo888/SuperWonders)** and its contributors.
- Uses **Ryujinx.Graphics.Shader** (MIT) for offline Maxwell-to-SPIR-V translation, **nstool** (MIT) for user-side package unpacking, and **Dear ImGui** / **SDL2** / **Vulkan**.
- Source code is licensed under the **MIT License** — see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- *Mario Party Superstars* and *Nintendo Switch* are registered trademarks of Nintendo. This is an unofficial fan-made preservation project and is not affiliated with or endorsed by Nintendo.
