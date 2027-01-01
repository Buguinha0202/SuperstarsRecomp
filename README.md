<div align="center">

# SuperstarsRecomp — Mario Party Superstars Recomp / Recompiled (PC Port)

**A native PC (Windows, Linux / Steam Deck & macOS Apple Silicon Beta) static recompilation of *Mario Party Superstars* (Nintendo Switch)**

[![Platform](https://img.shields.io/badge/platform-Windows%20x64%20%7C%20Linux%20%7C%20Steam%20Deck%20%7C%20macOS%20arm64%20(Beta)-0078D6?style=flat-square&logo=steam)](https://github.com/Buguinha0202/SuperstarsRecomp/releases)
[![Graphics](https://img.shields.io/badge/graphics-Vulkan%201.3%2B-AC162C?style=flat-square&logo=vulkan)](https://github.com/Buguinha0202/SuperstarsRecomp/releases)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue?style=flat-square)](LICENSE)

<p>
  <a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>
</p>

</div>

---

> [!IMPORTANT]
> **No copyrighted game files are included.** This repository contains only source code, static recompilation tooling, and the native runtime. It does **not** include game dumps (`.nsp`/`.xci`), ExeFS/RomFS, firmware, encryption keys (`prod.keys`), translated shaders, artwork, or compiled game libraries. You must supply your own legally obtained copy of **Mario Party Superstars** (**v1.0.0, v1.1.0, or v1.1.1** — Title ID `01006FE013472000`).

---

## Overview

**SuperstarsRecomp** (Mario Party Superstars Recomp) statically recompiles *Mario Party Superstars*' AArch64 Switch binaries (`main`, `subsdk0`, `subsdk1`, `sdk`, and every dynamic `.nro` board, menu, and minigame module) into native x86-64 C++ libraries, paired with a custom Vulkan NVN graphics backend, HLE Switch OS layer, built-in Online Lobby & LAN multiplayer, and an integrated HD launcher.

No emulator, no JIT overhead — just native PC execution with crisp high-resolution visuals, rock-solid 60 FPS pacing, and one-click setup on **Windows**, **Linux**, and **Steam Deck**.

> [!NOTE]
> **SuperstarsRecomp is a solo project** developed and maintained by a single developer in their spare time — feedback, bug reports, and patience with updates are always welcome!

## Features

- **Native x86-64 Execution (v1.0.0 / v1.1.0 / v1.1.1)** — Full static recompilation of core modules and 100+ dynamic NRO modules (menus, boards, Mt. Minigames, and all minigames).
- **Accurate Bezel Engine Rendering (Vulkan)**
  - Native `NVN_DEPTH_MODE_NEAR_IS_ZERO` (`[0, 1]`) clip-space depth for crisp Depth of Field, shadows, and post-processing across all minigames.
  - Full support for Switch SDK 11/12 raw Maxwell compute shaders (`bezel_shape_anim` vertex morphing, `clustered_culling`, and GPU VFXB particles).
  - Dynamic Resolution Scaling (DRS) locked at 100% so boards, close-ups, and minigames never drop resolution.
  - Coalesced Vulkan submits, asynchronous pipeline compilation, and persistent on-disk pipeline caching for stutter-free **60 FPS**.
- **Modern PC Graphics & Upscaling (`F1 → Video`)**
  - **Live Internal Resolution Scaling (no restart):** **Original (900p)**, **1080p**, **1440p**, **4K**, or **Native Window**, with automatic **4-tap supersampling** when downsampling to lower-resolution monitors.
  - **Optional 2× Frame Generation (120 FPS):** Asynchronous 2-pass optical-flow GPU frame generation (`8×8` RGB block flow + `3×3` median-filtered warp) to smooth 60 Hz gameplay up to 120 FPS without stalling the simulation thread.
  - **Upscaling & Sharpening (live):** **Bilinear** and **FSR 1 (EASU + RCAS)** sharpening (also works at 1:1 native 1080p).
  - **Anti-Aliasing & Filtering:** Working **FXAA** and **SMAA 1x** on `RGBA8_SRGB` targets, up to **16× anisotropic filtering**, and texture MIP sharpness.
  - **Optional Windows Auto-HDR (Inverse Tone Mapping):** scRGB HDR output for HDR displays (off by default, compatible with FXAA/SMAA/FSR 1/FSR 3/DLSS).
  - **1-Click Graphics Presets:** `Low`, **`Steam Deck (800p)`**, `Medium`, `High (Crisp)`, `Ultra`, and `Custom`.
- **Online Lobby & LAN Multiplayer (`F1 → Online`)**
  - **Built-In Public Online Lobby (`77.113.253.141:49153`):** Pre-configured out of the box! Create **Public** (room browser) or **Private** (6-character room code) rooms with built-in virtual `10.114.0.x` UDP tunneling — play with friends behind NAT/CGNAT with **no VPN or port forwarding required**.
  - **Direct P2P + Fast Relay Fallback:** Automatically tries direct peer-to-peer UDP with fast Relay fallback (1.5s backup / 3s timeout), displays the active transport (`Direct P2P` / `Via Relay`) in `F1 → Online`, and includes a **`Force Relay (disable direct P2P)`** toggle for restrictive NATs/routers.
  - **LAN, Direct IP & Custom Relay:** Zero-config automatic LAN broadcast, an editable **Direct Host IP** field in `F1 → Online` for Radmin VPN / ZeroTier / Tailscale, or point `Lobby server` to your own `tools/lobby_server.py` instance.
- **Linux, Steam Deck & macOS Apple Silicon (Beta) Support**
  - Official **AppImage** and portable **`.tar.gz`** releases with bundled SDL3.
  - Automatic **Steam Deck / Gamescope** `1280×800` fullscreen detection and dedicated **Steam Deck (800p)** preset.
  - **macOS Apple Silicon (`arm64`, Beta / Experimental):** Portable MoltenVK bundle (`-macOS-arm64.zip`); requires Xcode Command Line Tools (`xcode-select --install`) for one-time local game library compilation.
- **Dynamic Controls & Quality-of-Life**
  - **Real-Time Dynamic Button Prompts (in-game, launcher, and F1 overlay):** Crisp vector/Nunito ExtraBold **Nintendo**, **Xbox**, **PlayStation** (with DualSense HD Rumble, `+`/`-`, `L3`/`R3`), and **Keyboard** glyphs that switch automatically on the fly as soon as you press a key or controller button.
  - **4-Player Local Multiplayer:** Interactive visual controller mapper in `F1 → Controls`, plug-and-play SDL3 gamepads, and **Keyboard as Player 1** + controllers starting at Player 2.
  - **Optional Built-In Launcher Updates:** Checks GitHub Releases in the background and shows a non-blocking update banner on the Play screen (never prevents playing offline or without updating).
  - **Extras:** Editable Player Name (`F1 → Audio`), **Recomp Achievements & Rich Presence** (61 offline achievements for RecompLauncher), **Save Export / Import (`.zip`)** in the Profiles modal, **Discord Rich Presence**, **Fast-Forward (60 FPS pacing, 2×/3×/4×, Hold/Toggle, HUD badge, auto-disabled in Online/LAN)**, 13+ menu languages, and live performance overlay.
- **Zero-Friction Setup (No `prod.keys` needed for extracted folders)**
  - Point directly to an already-extracted `exefs/` + `romfs/` folder (**no `prod.keys` required**), **or** select a `.nsp` / `.xci` package (unpacked locally via bundled `nstool` with automatic `prod.keys` detection).
  - Automatic extraction of official HD launcher artwork directly from your own RomFS.

## Requirements

| Component | Requirement |
| :--- | :--- |
| **OS** | Windows 10 / 11 (64-bit), Linux x86-64 / SteamOS (Steam Deck), or macOS 14+ (Apple Silicon / `arm64`, Beta) |
| **GPU** | Vulkan 1.3+ compatible GPU (NVIDIA, AMD, Intel, Steam Deck RDNA 2, or Apple Silicon via bundled MoltenVK) |
| **Game Copy** | *Mario Party Superstars* **v1.0.0, v1.1.0, or v1.1.1** (Title ID `01006FE013472000`) — `.nsp`, `.xci`, or extracted `exefs/` + `romfs/` |
| **Keys** | `prod.keys` is **only** required if unpacking encrypted `.nsp` / `.xci` files (not needed for extracted `exefs/` + `romfs/` folders) |

## Installation

### Windows
1. Download the latest `SuperstarsRecomp-v*-Windows-x64.zip` from [**GitHub Releases**](https://github.com/Buguinha0202/SuperstarsRecomp/releases) (or install directly through **RecompLauncher**).
2. Extract and run `mps-launcher.exe`.
3. Select your **Mario Party Superstars** `.nsp` / `.xci` file (with `prod.keys`, auto-detected from Switch emulators or RecompLauncher) **or** an extracted folder containing `exefs/` and `romfs/` (no keys needed).
4. Wait for the one-time local setup, then click **Play**. Press **`F1`** anytime in-game to open the settings overlay.

### Linux / Steam Deck
1. Download `SuperstarsRecomp-v*-Linux-x64.AppImage` (or `.tar.gz`) from [**GitHub Releases**](https://github.com/Buguinha0202/SuperstarsRecomp/releases).
2. Make it executable (`chmod +x SuperstarsRecomp-v*-Linux-x64.AppImage`) and run it (or add it to Steam as a Non-Steam Game on Steam Deck).
3. Complete the one-time setup with your game files, then play! Press **`F1`** (or **`Minus + Plus` / `Select + Start`** on a controller) to open the in-game menu.

### macOS (Apple Silicon — Beta)
1. Install Xcode Command Line Tools once (needed for local game library compilation):
   ```bash
   xcode-select --install
   ```
2. Download and extract `SuperstarsRecomp-v*-macOS-arm64.tar.gz` from [**GitHub Releases**](https://github.com/Buguinha0202/SuperstarsRecomp/releases).
3. Inside the extracted folder, remove the macOS quarantine attribute:
   ```bash
   xattr -dr com.apple.quarantine .
   ```
4. Launch `SuperstarsRecomp.command`, complete the one-time setup with your game files, then play.

## Online Lobby & Hosting a Relay Server

The game comes pre-configured to use the official public **Online Lobby & UDP Relay** server (`77.113.253.141:49153`), so you can create or join rooms with a 6-character code right away under **`F1 → Online`** and then use **Local Play** inside the game (no VPN or port forwarding needed).

If you prefer to host your own zero-dependency UDP Lobby & Relay server (for friends or a community) on any Linux VPS or local machine:

```bash
python3 tools/lobby_server.py --host 0.0.0.0 --port 49153
```

Open **UDP port `49153`** on your server firewall, enter `YOUR_SERVER_IP:49153` under **`F1 → Online → Online Lobby & LAN Multiplayer → Lobby server`**, and create or join rooms with a 6-character code — then use **Local Wireless / Local Play** inside the game!

## Controls & Shortcuts

- **Controllers:** Plug-and-play Xbox, PlayStation (DualSense with HD Rumble / DualShock), Nintendo Switch Pro Controller, Joy-Con, Steam Deck, and generic SDL3 gamepads (up to 4 players).
- **Keyboard:** Full keyboard remapping in `F1 → Controls`, plus separate Keyboard P1 / Controllers P2–P4 mode.
- **`F1`** (or **`+ & -` / `Select + Start`** on gamepad): Open / close the in-game Graphics, Audio, Input, Multiplayer, and Language menu.
- **`Tab`:** Fast-Forward (configurable **Hold / Toggle** mode and **2× / 3× / 4×** speed in `F1 → Controls → Hotkeys`; automatically disabled during Online/LAN play).
- **`Alt + Enter`:** Toggle fullscreen.

## Project Structure

```text
SuperstarsRecomp/
├── recomp/         # AArch64 binary analysis & static C++ code generator
├── runtime/        # Switch HLE OS, audio, input, ImGui overlay, launcher, lobby client & Vulkan NVN backend
├── games/mps/      # Mario Party Superstars game-specific hooks & integration
└── tools/          # Asset/shader extraction, SPIR-V harness, Linux AppImage scripts, lobby_server.py & release packager
```

## FAQ

- **Why does the first-time setup take a few minutes?**
  Because no game code or shaders are distributed in the release. Your PC statically translates the Switch shaders to SPIR-V and compiles your own game binaries into native x86-64 libraries **once**. Every launch after that is instant.
- **Can it run above 60 FPS?**
  *Mario Party Superstars* hardcodes `1/60` delta-time constants and 60 Hz frame-counted logic across 100+ minigames, so native gameplay is locked to **60 FPS** to keep physics and timers 100% accurate.
- **Where are my saves stored?**
  Saves are stored locally in `data/user/save/` inside your installation folder (or `$XDG_DATA_HOME/mps/user/save/` on Linux).

## Credits & Legal

- Built on top of the Switch static recompilation runtime and Vulkan NVN backend originally created by **[vfjoo888/SuperWonders](https://github.com/vfjoo888/SuperWonders)** and its contributors.
- Uses **Ryujinx.Graphics.Shader** (MIT) for offline Maxwell-to-SPIR-V translation, **nstool** (MIT) for user-side package unpacking, **AMD FidelityFX FSR 1** (MIT), **Dear ImGui**, **SDL3**, and **Vulkan**.
- Source code is licensed under the **MIT License** — see [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- *Mario Party Superstars* and *Nintendo Switch* are registered trademarks of Nintendo. This is an unofficial fan-made preservation project and is not affiliated with or endorsed by Nintendo.
