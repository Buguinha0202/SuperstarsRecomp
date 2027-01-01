# Changelog

All notable changes to **SuperstarsRecomp** are documented in this file.
Whenever a fix or feature is verified locally, add 1 bullet under `## [Unreleased]` with its `#issue` number (if applicable) and commit atomically.

## [Unreleased]

## [0.8.1] - 2027-01-01

### Added
- **Immediate crash report dialog & persistent `last_crash.txt`:** spawns a lightweight out-of-process `--crash-dialog` prompt right after a crash/fatal/GPU hang (allowing 1-click report submission even if the player does not reopen the game) and keeps the latest sanitized crash report at `data/last_crash.txt` so clean sessions do not overwrite it before reporting via RecompLauncher.
- **Auto-hide mouse cursor in `F1 → Video` (`#53`, thanks `@maddy562`):** hides the mouse cursor after 2 seconds of inactivity during gameplay while staying visible in menus and overlays (Windows, Linux, and macOS; 14 languages).

### Fixed
- **macOS 27 ASLR guest memory collision & missing `arm64` `nstool` (`#52`):** switched macOS guest memory reservation (`heap`, `alias` shrunk to 4 GiB, `stack`, `kernel`, `thunks`) to one contiguous `mach_vm_allocate(VM_FLAGS_ANYWHERE)` block with runtime bases (`runtime/src/memory_layout.h`), fixed `plat::reserve()` to use `VM_FLAGS_FIXED` without overwrite (`runtime/src/platform_mac.cpp`), decoupled `kFakeDisplay`/`kFakeLayer` from `kKernelBase` (`runtime/src/hle_vi.cpp`), and updated the macOS release workflow/packager to bundle and verify a signed `arm64` `nstool` binary.
- **Periodic 100–574 ms stalls during gameplay (`#46`):** moved `nx::log()` file/stderr writes and `std::fflush()` onto a dedicated low-priority background writer thread (`runtime/src/async_log.h`, overridable via `NX_LOG_SYNC=1`, with non-blocking crash-mode fallback and explicit flushes at bug-report/exit/GPU-hang boundaries) and moved the `dump_frames` filesystem poll out of `gpu_present()` onto the background watchdog thread (`runtime/src/kernel_watch.cpp`, `runtime/src/nvn/nvn_debug.cpp`).
- **Intel HD Graphics 520 / Skylake Gen9 startup & cache crash (`#47`):** automatically disabled Vulkan `dynamicRendering` (falling back to `VkRenderPass`) and disk pipeline cache/keys (`pipelines_*.bin` / `pipeline_keys_*.bin`) on Intel Gen9 Skylake GPUs (`0x19xx`, overridable with `NX_NO_DYNAMIC_RENDERING=0` / `NX_PIPELINE_CACHE=1`), and made `pipeline_keys` respect `NX_PIPELINE_CACHE=0` on all GPUs.
- **Linux AppImage data folder isolation & RomFS validation (`SR-709FB5`):** switched the Linux AppImage default data root for Mario Party Superstars to `~/.local/share/superstarsrecomp` (with safe fallback to legacy `~/.local/share/superwonders` only when it contains an MPS install and not SuperWonders) in `runtime/src/platform_linux.cpp`, and validated `System.nx.bea` in `resolve_romfs_root()` (`runtime/src/hle_fs.cpp`) so mismatched or incomplete RomFS folders fail cleanly instead of segfaulting on boot.
- **Shader precompilation crash/hang in `run_parallel()` (`SR-D74778`, `SR-951326`, `SR-70D167`, `SR-0644F0`):** moved the work-stealing cursor `std::atomic<size_t> next` into `struct Count` in `runtime/src/nvn/nvn_pipeline_async.cpp` so worker threads no longer dereference a stack variable that went out of scope before `count.cv.wait()` under `-O2` (corrupting the waiting `std::unique_lock` mutex pointer in `ntdll.dll`).

## [0.8.0] - 2026-12-31

> *Note: `kGameLibAbi` bumped to `6`, so the launcher will automatically rebuild the game libraries on first launch.*

### Added
- **Recomp Achievements & Rich Presence (RecompLauncher):** 61 offline achievements (55 Data House milestones + all 5 boards for *Beaten*) with instant unlock detection across v1.0.0/v1.1.0/v1.1.1 and live Rich Presence.
- **macOS Apple Silicon (`arm64`) Beta Support:** portable MoltenVK `.tar.gz` build with local game library compilation.
- **Fast-Forward Overhaul (60 FPS):** smooth 60 FPS display output at `2×/3×/4×` speed, Hold/Toggle mode, optional gamepad shortcut (`L3+R3`, `ZL+ZR`, `L+R+ZL+ZR`), discreet `>> Nx` HUD badge, and automatic lock in Online/LAN.
- **Windows Auto-HDR (Optional):** scRGB inverse tone mapping with live grading for HDR displays (off by default, compatible with FXAA/SMAA/FSR 1/FSR 3/DLSS).
- **Save Export / Import (`.zip`):** one-click `.zip` export and import in the launcher Profiles modal with automatic backups and integrity checks.
- **Online Play Controls & Telemetry (`F1 → Online`):** new **`Force Relay (disable direct P2P)`** toggle (`#225161`), live **`Active transport`** (`Direct P2P` / `Via Relay`) indicator, and per-peer **`Peer latency`** RTT readout (localized in all 14 languages).
- **Quality-of-Life:** one-time optional Shader Precompile hint on discrete GPUs (`>= 4 GiB` VRAM) and visible `+ & -` (`Start + Select`) controller menu shortcut in `F1 → Controls → Hotkeys` (`#221812`).

### Fixed
- **RecompLauncher Cloud Saves (`#244897`):** synced the full `data/user` directory so multi-profile saves, profile lists, and custom icons back up cleanly while keeping `save_backups/` excluded.
- **CAS Sharpening sRGB Gamma (`#48`, thanks `@maddy562`):** fixed double-gamma darkening when scaling fullscreen/bilinear blits.
- **Intel Iris Xe Black-Screen Mitigation (`#27`):** capped the Vulkan upload ring to `128 MiB` and disabled dynamic UBOs by default on Intel GPUs.
- **Faster Online P2P-to-Relay Fallback (`#225161`):** tightened P2P ping and fallback timeouts so stalled direct connections recover before disconnecting.
- **Windows Non-ASCII Username Crashes (`locale not supported`):** routed all launcher, profile, save, and crash-report paths through strict UTF-8 handling.
- **Shader Precompilation Memory & Stability:** deduplicated GPL libraries, capped worker threads, freed intermediate SPIR-V modules in batches, and added periodic cache checkpoints to prevent RAM spikes.
- **Major Crash Fixes:** fixed Ultrawide heap use-after-free, long-session kernel TLS exhaustion, missing `adrp+add` function entries (`kGameLibAbi = 6`), async file-reader race in boards (`nro_hsbd01`), null-model crash in `nro_hsmg203`, SPIR-V integer storage image format validation (`Rg32ui`), invalid UTF-8 profile nicknames, and Nintendo Switch Online aborts in sub-menus (now shows a friendly EN/PT-BR toast).
- **GPU Selection & Diagnostics:** deprioritized Direct3D12/Dozen (`vulkan_dzn.dll`) wrappers behind native Vulkan drivers with a one-time warning modal, and improved bug-report log filtering and previous-crash context.

## [0.7.1] - 2026-12-22

> *Note: `kGameLibAbi` bumped to `5`, so the launcher will automatically rebuild the game libraries on first launch.*

### Fixed
- **Duplicate Discord Rich Presence in RecompLauncher (`#45`):** added `"handles_discord_presence": true` to `recomplauncher.json` and `tools/pack_release.py` so RecompLauncher suppresses its own Discord status while SuperstarsRecomp runs.
- **Broken Workshop mod removed (`SR-12A4ED`):** removed `supersized-stars` from `mods-catalog.json` after it caused a crash during `nro_op` character model loading (`./Archive/chara~pc~pc13_catherine.nx.bea`).
- **False crash reports when closing the launcher (`SR-C3FF75`):** kept `session.lock` armed from `on_boot()` (so real native crashes like `c0000005` / `SIGSEGV` inside the launcher are still reported) while silently suppressing only `"Unexpected termination"` locks whose `nx.log.prev` shows a launcher-only exit with zero error markers (`runtime/src/crash_recovery.cpp`).
- **Low-VRAM dedicated GPU prompt (`SR-B0BFD5`, `SR-E98840`):** recommended the **Low (Performance)** preset (`720p`, `FSR 1`, `4x AF`, `Low VRAM`) for dedicated GPUs with `<= 3.25 GiB` VRAM (such as 2 GB MX110 / GT 1030) in `runtime/src/launcher/launcher.cpp`, not only integrated GPUs.
- **Filesystem open-error logging (`SR-FEA2D6` diagnostics):** logged `fopen_utf8` failures (guest path, mode, and `errno`, capped at 25) in `OpenFile` (`runtime/src/hle_fs.cpp`) to distinguish missing RomFS files from OS/antivirus open errors.
- **Intra-module PLT `setjmp` stubs in `sdk` (`SR-568FFC`, `SR-58E348`, `SR-06CABA`):** included defined `R_AARCH64_JUMP_SLOT` entries in `nso.plt_imports()` (`recomp/nso.py`) and defined `setjmp`/`_setjmp`/`__setjmp` symbols in `Emitter.setjmp_addrs` (`recomp/emit.py`) so all 10 `setjmp` call sites in `sdk` (including `nn::image::JpegEncoder::Encode` and `nn::image::PngEncoder::Encode`) are intercepted instead of crashing with `longjmp to buffer ... with no setjmp frame` after the end-of-game board readback. Added `tests/recomp_setjmp_test.py` and bumped `kGameLibAbi` to `5`.
- **Cross-fiber cooperative `longjmp` propagation (`SR-568FFC`):** propagated `CPU::unwinding == 2` (`unwind_exc` / `unwind_val`) back to the caller fiber/root thread from `fiber_entry_proc` / `posix_fiber_entry` in `runtime/src/svc_fiber.cpp` instead of calling `fatal()` when a Lua coroutine fiber throws to `mainthread->errorJmp`, with cycle-safe `caller_guest` tracking, a 64-hop guard, and unit test `tests/fiber_longjmp_test.cpp`.

## [0.7.0] - 2026-12-20

> *Includes everything from v0.7.0-beta.1 (Local Play save-data entropy #28, Steam Deck / Steam Controller prompts & physical binding labels #33, SteamOS/Arch/Fedora button font regeneration #34, Wi-Fi Local Play unicast #35, and Online Lobby stats telemetry). Note: `kGameLibAbi` bumped to `4`, so the launcher will automatically rebuild the game library on first launch.*

### Added
- **Online Lobby polish (1-click room code copy & live relay latency):** added live keepalive RTT tracking and async on-demand UDP ping probing (`nx::lobby::probe_relay_ping()` in `runtime/src/lobby_client.h` / `.cpp`, exposed as `relay_ping_ms` / `relay_ping_testing` in `LobbyStatus`) plus a clickable **Relay latency** row (`Good`/`Fair`/`High`/`Unreachable`) and a 1-click **Room code (click to copy)** row in `F1 → Online` (`runtime/src/overlay/overlay_menu.cpp`).
- **Mods Workshop & local `.zip` installer:** added curated GitHub catalog support (`mods-catalog.json`, populated with 7 verified GameBanana `romfs/` `.zip` mods with preview thumbnails, `runtime/src/launcher/workshop.h`, `runtime/src/launcher/workshop.cpp`) integrated as an **Installed / Workshop** tab switcher inside the launcher's **Profiles & Mods** page (`runtime/src/launcher/launcher.cpp`), with a Steam-style 2-column thumbnail card grid (cached async downloads + center-crop cover images + category/version/size pills + hover tooltip), horizontal underlined category tabs, search, async HTTPS download + optional SHA-256 verification (`uc_sha256_update`), automatic single-folder unwrapping and depth-3 `romfs/` validation, disabled-state (`-`) preservation on updates, `.staging` hiding in `list_mods()` and `hle_fs.cpp`, one-click **Install mod (.zip)...** picker, and unit tests in `tests/workshop_test.cpp`.

### Fixed
- **FXAA & SMAA applied before 2D HUD/UI composition (`#38`):** moved spatial post-AA to run in-place on the window target right after the 3D scene is drawn/composited and before the first 2D HUD/UI/text draw (`runtime/src/nvn/nvn_fxaa.cpp`, `runtime/src/nvn/nvn_draw.cpp`, `runtime/src/nvn/nvn_copy.cpp`, `runtime/src/nvn/nvn_vk.h`, `runtime/src/nvn/nvn_vk.cpp`), guarding `vkCmdCopyImage` compatibility to `R8G8B8A8_UNORM`/`SRGB`, preserving `spatial_aa_suppressed_by_temporal()` and falling back to present-time AA when no UI pass runs (with `NX_AA_POST_UI=1` escape hatch).
- **Integrated GPU Low (Performance) prompt & Borderless fullscreen label (`report SR-3C6CC9`):** added `nvn::gpu_is_integrated()` (`runtime/src/nvn/nvn_vk.h`, `runtime/src/nvn/nvn_vk.cpp`) and `overlay::apply_low_performance_preset()` (`runtime/src/overlay/overlay.h`, `runtime/src/overlay/overlay.cpp`) so the launcher's first-run hardware prompt (`runtime/src/launcher/launcher.cpp`) detects integrated GPUs and recommends applying the existing **Low (Performance)** preset (`720p`, `FSR 1`, `AF 4x`, `Low VRAM`) instead of running heavy FSR 3 / AF 16x; updated `F1 → Video` fullscreen labels/descriptions (EN/PT-BR) in `runtime/src/overlay/overlay_menu.cpp` to clarify **Borderless fullscreen** / **Tela cheia sem bordas**.
- **FSR 3 / Temporal AA reconstruction & spatial AA bypass (`report #173507`):** replaced plain bilinear `u_curr` sampling in `runtime/shaders/temporal_resolve.comp` with 5-tap Catmull-Rom reconstruction (anti-ringing clamped to the 5-tap cross) when upscaling plus 3×3 Sobel tangential edge AA (smoothing aliasing in both Temporal Upscale and 1:1 Native AA without sub-pixel camera jitter); added `fsr_temporal_active()` (`runtime/src/nvn/nvn_vk.h`, `runtime/src/nvn/nvn_fsr.cpp`) to skip FXAA/SMAA before FSR 3 / DLSS in `runtime/src/nvn/nvn_vk.cpp` and disable the Anti-Aliasing row with a tooltip in `F1 → Video` (`runtime/src/overlay/overlay_menu.cpp`); and updated `runtime/src/nvn/nvn_temporal.cpp` to log resolution changes live.
- **Eatsa Pizza missing texture/bot collision map readback & linear stride alignment (`#31`, partial):** added GPU→CPU linear readback (`queue_linear_readback()` / `copy_apply_readbacks()`) to `replay_copy()` in `runtime/src/nvn/nvn_copy.cpp` (drained in `gpu_flush_locked()` and `gpu_submit()` with immediate flush via `|| copy_has_readbacks()` in `runtime/src/nvn/nvn_vk.cpp` so coalesced submits deliver readback pixels before CPU consumers read them), and set `NVN_DEVICE_INFO_LINEAR_TEXTURE_STRIDE_ALIGNMENT` (`pname 56`) to `0x20` (32 bytes) in `runtime/src/nvn/nvn_device.cpp` (previously `0`, which caused `nn::gfx::Texture::GetRowPitch` to return `0` and `NdTexture::TgaEncode` to read row 0 repeatedly). Verified in-game in *Eatsa Pizza* (`hsmg202`). *(Note: Dungeon Dash exit-door bloom from `#31` remains deferred.)*
- **Unique default profile UID and machine name on fresh installs (`#32`):** updated `nx::profiles::load()` (`runtime/src/user_profiles.cpp`) to create `user/profiles.txt` automatically when missing, generating a random non-legacy UID on fresh installs and naming the profile after the computer hostname / OS username (sanitized to 31 bytes, falling back to `"Player"`). Existing installs with `user/save` preserve the legacy UID and save location. Also excluded the legacy UID from `make_user()` and updated `tests/user_profiles_test.cpp`.
- **Path-independent shaders ID in setup (`#29`):** replaced `" ".join(harness or [])` (which embedded the absolute install path) with content-based `harness_fingerprint()` in `tools/setup_game.py` so moving, renaming, or symlinking an install no longer triggers a full shader re-translation.
- **Self-hosted Relay Server setting & Online mode clarity (`#36`):** added persisted `lobby_server` (`IP[:port]`) configuration via `nx::lobby::set_server_address()` (`runtime/src/lobby_client.h`, `runtime/src/lobby_client.cpp`), settings load/save (`runtime/src/overlay/settings.h`, `runtime/src/overlay/settings.cpp`, `runtime/src/pc_menu_win.h`, `runtime/src/platform_win.cpp`, `runtime/src/platform_linux_input.cpp`), and an editable Relay Server field with Apply/Reset in `F1 → Online` (`runtime/src/overlay/overlay_menu.cpp`), renaming modes to `Online (Relay Server)` and `Local / Direct IP (LAN / VPN)` and logging the active relay server in `games/mps/game.cpp`.
- **Guest / Player 2 profile selector softlock (`#42`, `#40`):** added HLE implementations of `nn::account::ShowUserSelector` and `nn::account::ShowUserCreator` in `runtime/src/svc_account.cpp` returning `ResultCancelledByUser` (`0x27C`) when the active profile is excluded or additional user selection is requested (instead of falling through to the unimplemented `PlayerSelect` library applet stub), preventing freezes when linking a second player profile.
- **Automatic `VkRenderPass` fallback on Vulkan 1.2 GPUs (`SR-CBF419`, `SR-3E68C9`):** stopped chaining `VkPhysicalDeviceVulkan13Features` / `VkPhysicalDeviceVulkan12Features` on older physical devices and verified `dynamicRendering` plus device entrypoints (`vkCmdBeginRendering`/`vkCmdEndRendering`) via `vkGetDeviceProcAddr` (`runtime/src/nvn/nvn_vk.h`, `runtime/src/nvn/nvn_vk.cpp`), automatically enabling `render_pass_objects()` (`runtime/src/nvn/nvn_renderpass.cpp`) instead of jumping to null at the first draw (`main+546e5c`). Also guarded `g_passes` with a mutex in `pass_for()` and updated `compile_graphics_program()` (`runtime/src/nvn/nvn_shader_prepare.cpp`) to attach `compatible_render_pass()` when `render_pass_objects()` is active. Added `NX_NO_DYNAMIC_RENDERING=1` for testing.
- **Progressive slowdown in long board/minigame sessions (`SR-27A95C`, `nro_hsbd01`):** fixed three static VB/IB cache bugs in `runtime/src/nvn/nvn_dedup.cpp` — compacted `g_static_pages` buckets in-place on invalidation and deduplicated `static_register_pages()` so dead slots never accumulate across hundreds of thousands of misses (`other` growing from ~0.87 ms to 6–17 ms), added `static_compact_table()` to purge tombstones and rebuild page buckets without waiting for `all_idle` slabs (keeping linear probing fast in pipelined mode), and extended `static_range_is_hot()` to 60 submits (also tracking small flush/update invalidations up to 256 KiB and skipping promotion for hot non-immutable ranges) to cut VRAM churn. Added regression test `tests/static_buf_cache_test.cpp`.
- **Runtime concurrency hardening & heap-peek crash diagnostics (`SR-822E48`, `SR-1805A6`, `SR-A7CF95` monitoring):** fixed four verified runtime race/lifetime bugs found during the `TlsHeapCentral::UncacheSmallMemoryList` audit — made `svcWaitForAddress` `DecrementAndWaitIfLessThan` (`runtime/src/kernel.cpp`) use a CAS loop and check `timeout == 0` before decrementing; retained a `std::shared_ptr<KThread>` owner across `svcStartThread` / `thread_main` / `svcExitThread`; switched `g_fast` and `module_at()` (`runtime/src/loader.cpp`) to immutable atomically published slots with a deferred grace queue for retired NRO tables; and made `g_flushed_seq` advances (`runtime/src/nvn/nvn_queue.cpp`) strictly monotonic so concurrent submits are not skipped. Added a `VirtualQuery`-guarded 64-byte heap peek for guest pointer registers in the Windows crash handler (`runtime/src/platform_win.cpp`) to capture corrupted block contents if the crash recurs. Note: the exact guest-side root cause of `UncacheSmallMemoryList` (`SR-822E48`, `SR-1805A6`, `SR-A7CF95`) remains **under monitoring**.
- **Windows demand-commit guest heap prevents boot OOM (`SR-632E05`, `SR-3EF3F0`, `SR-1B83A6`, `SR-F2217B`, `SR-5F002D`):** `svcSetHeapSize` (`runtime/src/kernel.cpp`) now uses 64 KiB demand-commit backed by a thread-safe bitmap and vectored exception handler in `runtime/src/platform_win.cpp` (with 4 KiB emergency fallback, `NX_EAGER_HEAP_COMMIT=1` escape hatch, and pre-commit guards before `read_at`, `WriteFile`, socket I/O, and write-watch fallbacks in `runtime/src/hle_fs.cpp`, `runtime/src/hle_net.cpp`, and `runtime/src/write_watch.cpp`). Avoids reserving 3.14 GiB of immediate Windows commit charge during `nninitStartup+724` (`Result 0x1003` / `svcBreak`) on low-RAM or small-pagefile systems.
- **Cooperative `setjmp`/`longjmp` unwinding crash in board fibers (`SR-327786`, `SR-EEB5F6`, `SR-3BCE5C`, `SR-1701F4`, etc.):** replaced host C++ `throw LongJmp{}` across guest DLLs with cooperative unwinding via `CPU::unwinding == 2` (`unwind_exc` / `unwind_val`) in `runtime/include/nx/cpu.h`, `recomp/emit.py`, and `runtime/src/main.cpp` (skipping C++ LSDA landing pads, propagating across tail calls in `setjmp` functions, and dumping the active fiber's guest CPU state in crash handlers), eliminating `0x20474343` / `0xC00000FF` (`STATUS_BAD_FUNCTION_TABLE`) and `ntdll.dll+30ae2` crashes inside `libunwind.dll` during `nro_hsbd01` transitions. Bumped `kGameLibAbi` to `4` so game libraries rebuild cleanly.
- **Contributor docs no longer describe SuperWonders (#30):** bug/feature templates link to this repo, ask for the release version and OS, and point to `mps.exe`; `CONTRIBUTING.md` targets `main` and uses `private/mps`.
- **Blank button icons and missing menu fonts in the Linux release:** the fonts built into the runtime (Nunito for the in-game button labels in `runtime/src/nvn/nvn_button_icons.cpp`, Nunito and the JP / KR / SC / Arabic fallbacks for the F1 menu in `runtime/src/overlay/overlay_ui.cpp`) used `#embed`, which the Linux release's compiler (Ubuntu 24.04's Clang 18; `#embed` needs Clang 19) does not have, so `__has_embed` left them out without an error: A / B / X / Y / LB ... showed as blank discs (e.g. the board's Dice Block / Board menu, "Hold ..." minigame controls). `cmake/embed_files.cmake` now generates them as byte arrays at configure time, so every compiler builds them in.

## [0.7.0-beta.1] - 2026-12-16

### Fixed
- **Local Play "multiple players are using the same save data" between PCs (`#28`):** `svcGetInfo(RandomEntropy)` (`runtime/src/svc_process.cpp`) returned the constant `0x1234567890ABCDEF ^ sub`, so the SDK's random generator produced the same values on every install and new saves on different PCs got the same IDs. It now returns 4 values drawn once per process from `std::random_device`.
- **Button font regeneration on SteamOS / Arch / Fedora (`#34`):** `upgrade_button_font()` (`runtime/src/platform_linux.cpp`) only looked for its base font at Debian / Ubuntu paths (`/usr/share/fonts/truetype/...`), so on a Steam Deck or Steam Machine a `shared_5.ttf` missing a glyph set could never be rebuilt at run time. It now also tries `/usr/share/fonts/noto`, `TTF`, `liberation` and `dejavu-sans-fonts`, the places `tools/setup_game.py` already checks.
- **Slow Local Play over Wi-Fi (`#35`):** in a LAN room, `nn::socket::SendTo` broadcasts (the game's per-frame sync packets) now also go straight to each player as unicasts (`runtime/src/hle_net.cpp`, `runtime/src/lan_unicast.h`), because Wi-Fi access points hold broadcast frames back and release them in bursts (measured p99 gap 281 ms vs 56 ms for unicast), which made the game wait for other players' packets and run slowly at 60 fps. The real broadcast still goes out every second, and on every packet while a player has not been heard for 500 ms; Online Lobby relay traffic is unchanged; `NX_LAN_UNICAST=0` turns it off.
- **Steam Deck / Steam Controller button prompts (`#33`):** under Steam Input the Valve controllers report no SDL gamepad type, so Automatic button icons fell back to blank Keyboard keycaps. `detect_gamepad_style()` (`runtime/src/platform_linux_input.cpp`, `runtime/src/platform_win.cpp`, shared rules in `runtime/src/gamepad_style.h`) now checks the controller name first, then the SDL type, then the USB ids, and gives any other gamepad Xbox prompts; new `Steam Deck` (5) and `Steam Controller` (6) icon styles draw monochrome A/B/X/Y in Xbox positions with L1/R1, L2/R2 and Menu / View in the in-game atlas (`runtime/src/nvn/nvn_button_icons.cpp`), the button font (`tools/fonts/make_button_font.py`, set 0xE240..0xE24F) and the menus.
- **In-game button icons showed the wrong face button (`#33`):** the Xbox, PlayStation and Steam icon atlases (`runtime/src/nvn/nvn_button_icons.cpp`) labelled each game action with the button at its Switch position and ignored the controller bindings, so on the default Nintendo-position preset an Xbox pad showed "(B) Back" for the button on its south (A) face. Each cell is now drawn as the physical button its action is bound to (`runtime/src/button_labels.h`), and a preset switch or remap redraws the atlases on a worker thread and swaps them in at the next draw outside a render pass, without a restart.
- **F1 overlay hints named the wrong face button (`#33`):** the overlay hints and controller diagram (`runtime/src/overlay/overlay_ui.cpp`) used fixed Xbox / PlayStation / Steam labels, but the overlay acts on the game's buttons after the bindings, so on the default Nintendo-position preset an Xbox pad showed "A Select" for what is its B button. They now name the physical buttons the game's A, B, X, Y, L, R and + are bound to (`runtime/src/button_labels.h`).

### Added
- **Online Lobby health & stats telemetry (`tools/lobby_server.py`, `tools/lobby_stats.py`):** added privacy-safe UDP stats query (`PKT_STATS_REQ 0x09` / `PKT_STATS_RESP 0x89`) with optional `--stats-file` JSON persistence across restarts (tracking active public/private rooms, concurrent players, peaks, cumulative rooms/sessions, hashed in-memory unique IPs, and relayed packets) plus a local 1-command checker (`python tools/lobby_stats.py`).

## [0.6.3] - 2026-12-14

### Fixed
- **Automatic game library ABI rebuild detection in launcher:** unconditionally probe `game_lib_path()` in `check_status()` (`runtime/src/launcher/launcher.cpp`) and use `fs::equivalent()` instead of raw `/` vs `\` string comparison so Windows users upgrading across ABI bumps (e.g. `v0.6.1` -> `v0.6.2`) are automatically directed to rebuild instead of seeing `Ready` and hitting a fatal layout mismatch at launch.

## [0.6.2] - 2026-12-14

### Fixed
- **CI release notes race:** ensured the `windows-x64` release job applies the release title and notes via `gh release edit` when `linux-x64` creates the GitHub Release first.
- **Stale pre-v0.6.0 game library rebuild:** bumped `kGameLibAbi` from `1` to `2` in `runtime/include/nx/gamelib.h` so users upgrading from `v0.5.x` automatically rebuild their compiled game library with the `volatile` `nx::ld` PhysX spinlock fix (`main_00C7E130`).
- **Crash log preservation:** guarded `nx.log.prev` rotation in `runtime/src/loader.cpp` so short launcher/updater boots cannot overwrite a real previous crash log while `session.lock` is pending.
- **Fiber cancellation unwind crash (`SR-446868`):** replaced C++ `throw FiberCancelException{}` unwinding across guest DLLs in `__cxa_throw` with direct `nx::cancel_current_fiber()` switch back to the root fiber, preventing `0x20474343` / `0xC00000FF` (`STATUS_BAD_FUNCTION_TABLE`) crashes on scene/effect transitions.
- **4-player manual keyboard assignment & controller support guard:** deferred Player 1 keyboard fallback merging until after all 4 player slots are assigned in `runtime/src/platform_win.cpp` and `runtime/src/platform_linux_input.cpp` so assigning the keyboard to another player never duplicates keyboard inputs onto Player 1, and guarded null output pointers in `ShowControllerSupport` (`runtime/src/hle_hid.cpp`).
- **PhysX un-staged kinematic actor crash (`SR-97A6BC`, `SR-9D6244`, `SR-5A31C7`, `SR-A57BA5`, `SR-6ABCE4`):** guarded `NpRigidDynamic::setKinematicTarget` and `nn::bezel::RigidBody::SetKinematicTarget` in `runtime/src/loader.cpp` via multi-version AArch64 pattern scanning so actors not yet added to a `PxScene` (`Scb::Body::mScene == NULL`) fall back to `setGlobalPose(..., true)` instead of faulting on `NULL + 0x2210` inside `Scb::Body::setKinematicTarget` (e.g. *Balloon Burst* `nro_hsmg210` and *Mass Meteor* `nro_hsmg705`).
- **NRO ABI-mismatch silent-null crash (`nro_hsmn00+18c`):** updated `nx_nro_table()` in `tools/gamebuild.py` to return `nullptr` (`*count = 0`) when `host->layout != nx::gamelib_layout()` and made `load_nro_dll` / `load_nro_so` in `runtime/src/hle_ro.cpp` fail cleanly with an explicit rebuild error instead of loading dynamic NROs with a zeroed `g_host` table.
- **Post-unload dynamic NRO vtable UAF (`nro_hsmg210`, `nro_hsmg705`):** deferred memory/table reclamation in `unload_dynamic_module()` (`runtime/src/loader.cpp`, round-robin `kMaxRetiredNros = 8` buffer) and reused the retired NRO's exact virtual address slot on immediate reloads (e.g. Practice → Minigame transitions) so delayed `EntityBuilder::Build()` virtual destructor/listener calls after `UnloadModule` no longer access unmapped NRO vtables (`main+629a08`).
- **Null-safe `strlen` in minigame skeleton init (`nro_hsmg705`):** registered `NX_HLE("strlen", mps_strlen)` in `games/mps/game.cpp` returning `0` on null pointers, preventing a crash in `AstronautModel::AstronautModel` → `InitSkelAnim` → `ComConstrained::Update` (`main+5ae6f0`) when `strlen(NULL)` is reached without guest stack unwind side effects.
- **Cooperative guest C++ stack unwinding & character clone leak (`#26`, `nro_hsmg210`, `nro_hsmg705`):** added `.eh_frame` LSDA call-site parsing (`recomp/ehframe.py`, `analysis.py`, `recompiler.py`) and register-preserving unwind epilogues (`recomp/emit.py`) with `CPU::unwinding` (`runtime/include/nx/cpu.h`, `kGameLibAbi = 3` in `runtime/include/nx/gamelib.h`) + `_Unwind_Resume` HLE (`games/mps/game.cpp`) so cancelled Bezel fibers run all guest RAII destructors cleanly without leaking duplicate character models.
- **Windows HDR Alt+Tab dimming & DLSS/DLAA fast-motion stability:** chained `VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT` via `VK_EXT_full_screen_exclusive` on Windows swapchain creation (`runtime/src/nvn/nvn_vk.cpp`) to prevent DXGI exclusive-fullscreen HDR mode switches on Alt+Tab, flagged `NVSDK_NGX_DLSS_Feature_Flags_MVLowRes` in `runtime/src/nvn/nvn_temporal.cpp`, and added a 5×5 ultra-coarse search stage (`±42 px` at 1080p / `±84 px` at 4K) to `runtime/shaders/mv_flow.comp` so fast camera pans keep valid optical-flow motion vectors.

### Added
- **Discord report fetcher & triage (`tools/fetch_reports.py`):** incremental CLI tool to download Discord crash/bug embeds and `.log` attachments locally into `private/discord_reports/` and build an automatic `SUMMARY.md` grouped by version, GPU, NRO, and failure signature.

## [0.6.1] - 2026-12-13

### Fixed
- **Vulkan/NVN GPU hang, UAF & sync fixes (`#5`, `#9`, `#10`, `#11`, `#12`, `#14`, `#18`, `#19`, `#21`):** moved dummy view fallbacks, `FragSsbo` pipeline barriers, and button atlas layout transitions out of active render passes; replaced blocking `vkDeviceWaitIdle()` destruction in Intel depth-only placeholder views and button atlas uploads with deferred retirement; switched present semaphores to dynamic per-image acquisition with fence-retired cleanup (`VUID-vkQueueSubmit-pSignalSemaphores-00067`); fixed host-format sizing and 3D depth bounds/underflow in `replay_copy_buf_to_tex()`; synchronized `Texture::image` access and deferred snapshot resets under a dedicated lock; wired pool/static-buffer invalidation into `FragSsbo` cache; and tightened `descriptor_array_shrunk()` layout counts (`OpSpecConstant` / `OpTypeRuntimeArray`). **Tested on an NVIDIA GeForce RTX 2060** at locked 60 FPS across `nro_hsmg439`, `nro_hsmg501`, `nro_hsmg203`, `nro_hsbd01`, and `nro_hsmg428` (`#5`), with 0 runtime errors under Vulkan Validation Layers (`VK_LAYER_KHRONOS_validation` + `NX_GPU_CHECKPOINTS=1`).

## [0.6.0] - 2026-12-13

### Added
- **1-Click Discord Crash & Bug Reporting:** Automatic unexpected-exit detection (`session.lock`), sanitized diagnostic reports in `crash_reports/`, and 1-click upload via the Vercel bridge (`tools/report-bridge/`) from the Crash Recovery modal or `F1 → System → Diagnostics & Saves`.
- **Dynamic Discord Rich Presence:** Live display for all 105 minigames, all 5 boards, Mt. Minigames modes, Village Square locations, and Online Lobby player counts.
- **In-Game Save Backup Manager & Emulator Save Importer:** Restore from the last 5 automatic snapshots (`save_backups/`) or import saves from Eden, Yuzu, Suyu, Sudachi, Citron, Ryujinx, Ryubing, or a custom folder.
- **Launcher Update Screen with Changelog:** Automatic release update prompt displaying formatted release notes and download/install progress.
- **GPU Hang Diagnostics:** Added `GpuPhaseScope`, batch/set/upload context, `device_fault`, and `nv_checkpoints` logging in `runtime/src/nvn/nvn_vk.cpp` to pinpoint remaining GPU hangs (`#9`–`#12`, `#14`, `#18`, `#19`, `#21`).

### Fixed
- **Tiled Light-List 16×16 Artifacts (#7):** Fixed dark/coloured 16×16 squares in *Hot Rope Jump* and *Spotlight Swim* at locked 60 FPS (`85c5db2`) and improved integer-texture SPIR-V patching (including *Mario's Puzzle Party*).
- **Resolution-Switch GPU Hang (#13) & Missing Textures (#16):** Stabilized descriptor array handling (`shrink_descriptor_arrays`) and repeated live resolution changes.
- **Opening GPU Hang (#20, #24):** Resolved `nro_op` hang reports.
- **Controller Hotplug & 2nd Controller Detection (#22):** Re-signaled `npad` style-set updates on plug/unplug and refined keyboard/controller player assignment.
- **Broader CPU Compatibility (x86-64-v2):** Lowered baseline target from AVX2 to `x86-64-v2` (SSE4.2 + CMPXCHG16B) to prevent illegal-instruction crashes on older CPUs.
- **Concurrency & Online P2P Stability:** Fixed guest spinlock hoisting under `-O2` (`nx::ld`) and added bidirectional P2P endpoint detection with a 5s pong freshness window.
- **Faster One-Time Setup & RecompLauncher:** Single-pass shader extraction, faster NRO/ExeFS compilation, RecompLauncher manifest fixes, and optional `prod.keys` for already-extracted `exefs/romfs` folders.

## [0.5.1] - 2026-12-07
- Added crash recovery modal (`crash_recovery.cpp`), automatic save backups (`save_backups/`), and adaptive on-screen keyboard (`swkbd`).
- Fixed Online Mode crash after `swkbd` (`#8`) and Linux/Steam Deck portable sysroot linker scripts (`#2`, `#6`, `bd61799`).

## [0.5.0] - 2026-12-06
- Added NVIDIA DLSS/DLAA, native FSR 3 / Temporal AA, updated graphics presets, Ultrawide fixes, zero-config Online Multiplayer (`v0.5.0-beta.1`), faster updater, and Linux CI fixes.

## [0.4.4] - 2026-12-04
- Added built-in public Online Lobby & UDP Relay server (`77.113.253.141:49153`, no VPN required) and Linux packaging/input fixes.

## [0.4.3] - 2026-12-04
- Fixed RecompLauncher Windows Easy Setup script path, per-game `prod.keys` picker, and Title ID verification (PR `#1`).

## [0.4.2] - 2026-12-03
- Fixed Local Play / LAN / Online Lobby discovery, joining & `StateChangeEvent`; added Launcher Updates panel and Linux CI `libxtst-dev` fix.

## [0.4.1] - 2026-12-03
- Fixed Local Play room creation/joining (LDN layout, IPv4 byte order, sockets, `GetSecurityParameter`) and Linux thread priority stubs.

## [0.4.0] - 2026-12-03
- Added dynamic in-game button prompts (Nintendo / Xbox / PlayStation / Keyboard), 2× optical-flow Frame Generation, major performance fixes, and dedicated Online tab.

## [0.3.0] - 2026-12-02
- Added Online Lobby & Relay, NIS/CAS/SMAA upscaling, Linux/Steam Deck AppImage, and optional launcher updates.

## [0.2.3] - 2026-12-02
- Added 4-tap supersampling, live internal resolution scaling, editable player name, PlayStation controller detection, and fixed launcher resize crash.

## [0.2.2] - 2026-12-02
- Fixed window size overflow (`4096×1728`), DPI order, and aspect-preserving 16:9 pillarboxing.

## [0.2.1] - 2026-12-01
- Added full RecompLauncher schema validation, root `recomplauncher.json`, and official badge.

## [0.2.0] - 2026-12-01
- Added 120 FPS Frame Gen prototype, Ryujinx-style controller mapper, Ultrawide prototype, LAN LDN, `swkbd`, v1.1.x support, and Discord RPC.

## [0.1.0] - 2026-12-01
- Initial public release of **SuperstarsRecomp** (static recompilation, Vulkan NVN `NEAR_IS_ZERO` depth, raw SDK 11/12 compute shaders, DRS lock, and native Windows `.nsp`/`.xci` launcher).
