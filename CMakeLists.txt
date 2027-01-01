cmake_minimum_required(VERSION 3.25)
project(SwitchGamesRecomp C CXX)
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The game this build is for: games/<NX_GAME>/ holds what only that game needs (game.cpp: nx/game.h), the shared
# runtime is the rest. One build directory per game.
set(NX_GAME "hades" CACHE STRING "Game to build (a folder under games/)")
set(NX_GAME_DIR "${CMAKE_SOURCE_DIR}/games/${NX_GAME}")
if(WIN32 AND NX_GAME STREQUAL "wonder")
    enable_language(RC)
endif()
if(NOT EXISTS "${NX_GAME_DIR}/game.cpp")
    message(FATAL_ERROR "games/${NX_GAME}/game.cpp not found")
endif()

# Generated code of the game (python -m recomp <nso> <gen dir>/<module> --name <module> --base ...). Never committed.
# Hades keeps the layout from before there were other games (private/gen); the others use private/<game>/gen.
if(NX_GAME STREQUAL "hades")
    set(NX_GEN_DEFAULT "${CMAKE_SOURCE_DIR}/private/gen")
else()
    set(NX_GEN_DEFAULT "${CMAKE_SOURCE_DIR}/private/${NX_GAME}/gen")
endif()
set(NX_GEN_DIR "${NX_GEN_DEFAULT}" CACHE PATH "Recompiled module sources")

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Localized source strings are UTF-8 and narrow literals must remain UTF-8 in the executable too.
    # Setting only the input charset still lets Clang convert unrepresentable scripts to '?' on Windows.
    add_compile_options(-finput-charset=UTF-8 -fexec-charset=UTF-8)
    add_compile_options(-Wno-unused-label -Wno-unused-value -Wno-parentheses-equality -Wno-unused-variable
                        -Wno-unused-but-set-variable -Wno-constant-logical-operand -Wno-unused-function)
endif()
if(MSVC)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # x86-64-v2 (SSE4.2 + POPCNT + CMPXCHG16B): avoids STATUS_ILLEGAL_INSTRUCTION on pre-AVX2 CPUs (#1103).
        add_compile_options(-march=x86-64-v2)
    endif()
elseif(MINGW)
    add_compile_options(-march=x86-64-v2)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    # x86-64-v2 (Nehalem/Bulldozer and later): SSE4.2, POPCNT and CMPXCHG16B (without which the recompiled code's
    # 128-bit __atomic_compare_exchange_n becomes a libatomic call), without requiring AVX2.
    add_compile_options(-march=x86-64-v2)
endif()
if(WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# Vulkan headers (the same registry version tools/gen_vk.py generated from). The loader comes with the GPU driver.
if(DEFINED ENV{VULKAN_SDK})
    set(NX_VULKAN_SDK "$ENV{VULKAN_SDK}" CACHE PATH "Vulkan SDK")
else()
    set(NX_VULKAN_SDK "C:/VulkanSDK/1.4.357.0" CACHE PATH "Vulkan SDK")
endif()

# The runtime's own compute shaders (runtime/shaders), compiled to SPIR-V here and #included as word lists: nothing is
# compiled when the game runs. glslc comes with the Vulkan SDK (the NDK's shader-tools on Android, shaderc on macOS).
set(NX_SHADER_OUT "${CMAKE_BINARY_DIR}/shaders")
file(GLOB NX_NDK_SHADER_TOOLS "${ANDROID_NDK}/shader-tools/*")
# glslc, else glslangValidator (Ubuntu 22.04, the AppImage's build container, has no glslc): both write the SPIR-V as a
# list of words to #include (glslc's is optimized, glslangValidator's isn't; either is valid).
# (each in a cache variable of its own: a reconfigure must not hand glslc's arguments to glslangValidator)
find_program(NX_GLSLC glslc HINTS "${NX_VULKAN_SDK}/Bin" "${NX_VULKAN_SDK}/bin" ${NX_NDK_SHADER_TOOLS})
if(NX_GLSLC)
    set(NX_GLSL_TOOL "${NX_GLSLC}")
    set(NX_GLSL_ARGS -O --target-env=vulkan1.0 -mfmt=num -o)
else()
    find_program(NX_GLSLANG glslangValidator HINTS "${NX_VULKAN_SDK}/Bin" "${NX_VULKAN_SDK}/bin" REQUIRED)
    set(NX_GLSL_TOOL "${NX_GLSLANG}")
    set(NX_GLSL_ARGS -V --target-env vulkan1.0 -x -o)
endif()
foreach(shader astc_decode.comp hdr_present.vert hdr_present.frag framegen_flow.comp framegen.comp mv_flow.comp mv_upsample.comp temporal_resolve.comp)
    set(out "${NX_SHADER_OUT}/${shader}.inc")
    add_custom_command(OUTPUT "${out}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${NX_SHADER_OUT}"
        COMMAND "${NX_GLSL_TOOL}" ${NX_GLSL_ARGS} "${out}" "${CMAKE_SOURCE_DIR}/runtime/shaders/${shader}"
        DEPENDS "${CMAKE_SOURCE_DIR}/runtime/shaders/${shader}"
        COMMENT "glslc ${shader}")
    list(APPEND NX_SHADER_SOURCES "${out}")
endforeach()

# RecompAchievements (third_party/rl_achievements, Recomp Achievements License 1.1; rcheevos & cJSON MIT):
# local IPC client for RecompLauncher achievements and rich presence.
set(RL_ACH_RETROACHIEVEMENTS OFF CACHE BOOL "" FORCE)
set(RL_ACH_SAMPLES OFF CACHE BOOL "" FORCE)
set(RL_ACH_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/rl_achievements/sdk EXCLUDE_FROM_ALL)
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(rl_achievements PRIVATE -Wno-macro-redefined)
endif()

# Unit tests of runtime pieces that build without the game (docs/nvn/WINDOWS-PLAN.md, "Test plan"): ctest.
option(NX_TESTS "Build the standalone unit tests" OFF)
if(NX_TESTS AND NOT ANDROID)
    enable_testing()
    add_executable(input_settings_test tests/input_settings_test.cpp runtime/src/overlay/settings.cpp)
    target_include_directories(input_settings_test PRIVATE runtime/src)
    add_test(NAME input_settings COMMAND input_settings_test)
    add_executable(button_font_remap_test tests/button_font_remap_test.cpp runtime/src/ttf_cmap_remap.cpp)
    target_include_directories(button_font_remap_test PRIVATE runtime/src)
    add_test(NAME button_font_remap COMMAND button_font_remap_test)
    add_executable(gamepad_style_test tests/gamepad_style_test.cpp)
    target_include_directories(gamepad_style_test PRIVATE runtime/src)
    add_test(NAME gamepad_style COMMAND gamepad_style_test)
    add_executable(button_labels_test tests/button_labels_test.cpp runtime/src/overlay/settings.cpp)
    target_include_directories(button_labels_test PRIVATE runtime/src)
    add_test(NAME button_labels COMMAND button_labels_test)
    add_executable(user_profiles_test tests/user_profiles_test.cpp runtime/src/user_profiles.cpp runtime/src/profile_image.cpp)
    target_include_directories(user_profiles_test PRIVATE runtime/src)
    add_test(NAME user_profiles COMMAND user_profiles_test)
    add_executable(lan_unicast_test tests/lan_unicast_test.cpp)
    target_include_directories(lan_unicast_test PRIVATE runtime/src)
    add_test(NAME lan_unicast COMMAND lan_unicast_test)
    add_executable(game_version_test tests/game_version_test.cpp runtime/src/launcher/game_version.cpp)
    target_include_directories(game_version_test PRIVATE runtime/src)
    add_test(NAME game_version COMMAND game_version_test)
    add_executable(settings_service_test tests/settings_service_test.cpp runtime/src/svc_settings.cpp)
    target_include_directories(settings_service_test PRIVATE runtime/include runtime/src)
    add_test(NAME settings_service COMMAND settings_service_test)
    add_executable(coop_longjmp_test tests/coop_longjmp_test.cpp)
    target_include_directories(coop_longjmp_test PRIVATE runtime/include)
    add_test(NAME coop_longjmp COMMAND coop_longjmp_test)
    add_executable(fiber_longjmp_test tests/fiber_longjmp_test.cpp runtime/src/svc_fiber.cpp)
    target_include_directories(fiber_longjmp_test PRIVATE runtime/include)
    add_test(NAME fiber_longjmp COMMAND fiber_longjmp_test)
    add_executable(crash_diagnostics_test tests/crash_diagnostics_test.cpp)
    target_include_directories(crash_diagnostics_test PRIVATE runtime/src)
    add_test(NAME crash_diagnostics COMMAND crash_diagnostics_test)
    add_executable(mps_achievements_test tests/mps_achievements_test.cpp)
    target_include_directories(mps_achievements_test PRIVATE runtime/src)
    target_link_libraries(mps_achievements_test PRIVATE rl_achievements)
    add_test(NAME mps_achievements COMMAND mps_achievements_test)
    add_executable(connect_internet_guard_test tests/connect_internet_guard_test.cpp)
    target_include_directories(connect_internet_guard_test PRIVATE runtime/include runtime/src)
    add_test(NAME connect_internet_guard COMMAND connect_internet_guard_test)
    add_executable(openpak_client_test tests/openpak_client_test.cpp runtime/src/openpak_client.cpp)
    target_include_directories(openpak_client_test PRIVATE runtime/src)
    if(WIN32)
        target_link_libraries(openpak_client_test PRIVATE winhttp ws2_32 bcrypt shell32)
    else()
        find_package(Threads REQUIRED)
        target_link_libraries(openpak_client_test PRIVATE Threads::Threads)
    endif()
    add_test(NAME openpak_client COMMAND openpak_client_test)
    add_executable(fast_forward_test tests/fast_forward_test.cpp)
    target_include_directories(fast_forward_test PRIVATE runtime/src)
    add_test(NAME fast_forward COMMAND fast_forward_test)
    add_executable(spirv_int_texture_format_test tests/spirv_int_texture_format_test.cpp runtime/src/nvn/nvn_spirv_int_textures.cpp)
    target_include_directories(spirv_int_texture_format_test PRIVATE runtime/include runtime/src runtime/src/nvn "${NX_VULKAN_SDK}/Include")
    add_test(NAME spirv_int_texture_format COMMAND spirv_int_texture_format_test)
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        execute_process(COMMAND "${Python3_EXECUTABLE}" -c "import fontTools" RESULT_VARIABLE NX_FONTTOOLS_MISSING
                        OUTPUT_QUIET ERROR_QUIET)
        if(NOT NX_FONTTOOLS_MISSING)
            add_test(NAME overlay_font_coverage COMMAND "${Python3_EXECUTABLE}"
                     "${CMAKE_SOURCE_DIR}/tests/overlay_font_coverage_test.py")
        endif()
        add_test(NAME recomp_setjmp COMMAND "${Python3_EXECUTABLE}"
                 "${CMAKE_SOURCE_DIR}/tests/recomp_setjmp_test.py")
    endif()
    add_executable(gpu_pick_test tests/gpu_pick_test.cpp runtime/src/nvn/nvn_gpu_pick.cpp)
    target_compile_definitions(gpu_pick_test PRIVATE NX_GPU_PICK_STANDALONE)
    target_include_directories(gpu_pick_test PRIVATE runtime/src/nvn)
    add_test(NAME gpu_pick COMMAND gpu_pick_test)
    add_executable(tiling_test tests/tiling_test.cpp runtime/src/nvn/nvn_tiling.cpp)
    target_include_directories(tiling_test PRIVATE runtime/src/nvn)
    add_test(NAME tiling COMMAND tiling_test --selftest)
    add_executable(astc_test tests/astc_test.cpp runtime/src/nvn/nvn_astc.cpp)
    target_include_directories(astc_test PRIVATE runtime/src/nvn)
    add_test(NAME astc COMMAND astc_test --selftest)
    if(WIN32)  # the GPU decoder against the CPU one (needs a Vulkan device)
        add_executable(astc_gpu_test tests/astc_gpu_test.cpp runtime/src/nvn/nvn_astc.cpp
                       "${NX_SHADER_OUT}/astc_decode.comp.inc")
        target_include_directories(astc_gpu_test PRIVATE runtime/src/nvn "${NX_SHADER_OUT}" "${NX_VULKAN_SDK}/Include")
        target_link_libraries(astc_gpu_test PRIVATE "${NX_VULKAN_SDK}/Lib/vulkan-1.lib")
        add_test(NAME astc_gpu COMMAND astc_gpu_test)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")  # the same, with the system's Vulkan loader and headers
        add_executable(astc_gpu_test tests/astc_gpu_test.cpp runtime/src/nvn/nvn_astc.cpp
                       "${NX_SHADER_OUT}/astc_decode.comp.inc")
        target_include_directories(astc_gpu_test PRIVATE runtime/src/nvn "${NX_SHADER_OUT}")
        target_link_libraries(astc_gpu_test PRIVATE vulkan)
        add_test(NAME astc_gpu COMMAND astc_gpu_test)
    endif()
    add_executable(shader_cache_test tests/shader_cache_test.cpp runtime/src/nvn/nvn_shaders.cpp
                   runtime/src/nvn/nvn_spirv_reflect.cpp)
    target_compile_definitions(shader_cache_test PRIVATE NX_SHADERS_STANDALONE)
    target_include_directories(shader_cache_test PRIVATE runtime/src/nvn)
    if(EXISTS "${CMAKE_SOURCE_DIR}/private/wonder/spirv")  # the game's own shaders: never in the repository
        add_test(NAME shader_cache COMMAND shader_cache_test "${CMAKE_SOURCE_DIR}/private/wonder")
    endif()
    if(WIN32)
        add_executable(memguard_test tests/memguard_test.cpp)
        target_link_libraries(memguard_test PRIVATE psapi)
        add_test(NAME memguard COMMAND memguard_test)
        add_executable(heap_demand_commit_test tests/heap_demand_commit_test.cpp)
        target_link_libraries(heap_demand_commit_test PRIVATE psapi)
        if(MSVC)
            target_compile_options(heap_demand_commit_test PRIVATE /EHa)
        endif()
        add_test(NAME heap_demand_commit COMMAND heap_demand_commit_test)
    endif()
endif()

# The game code library (nx/gamelib.h): the program holds the runtime only and loads the recompiled modules from
# <game>_game.dll / lib<game>_game.so / lib<game>_game.dylib, built from the player's own files. So the program
# builds, and can ship, without any generated code. OFF: one program with the game code linked in (Android).
if(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux" OR APPLE)
    set(NX_GAME_LIBRARY_DEFAULT ON)
else()
    set(NX_GAME_LIBRARY_DEFAULT OFF)
endif()
option(NX_GAME_LIBRARY "Load the game code from a library of its own" ${NX_GAME_LIBRARY_DEFAULT})
if(NX_GAME_LIBRARY AND ANDROID)
    message(FATAL_ERROR "NX_GAME_LIBRARY is not supported on Android")
endif()
if(WIN32)
    set(NX_GAMELIB_FILE "${NX_GAME}_game.dll")
elseif(APPLE)
    set(NX_GAMELIB_FILE "lib${NX_GAME}_game.dylib")
else()
    set(NX_GAMELIB_FILE "lib${NX_GAME}_game.so")
endif()

if(NX_TESTS)
    # SuperWonders Update's plain logic (launcher/update_core.c, update_crypto.c): versions, releases, file lists,
    # paths, launcher installs
    add_executable(update_core_test tests/update_core_test.c runtime/src/launcher/update_core.c
                   runtime/src/launcher/update_crypto.c)
    add_test(NAME update_core COMMAND update_core_test)
endif()

# Without the generated code (a checkout with no game data) only the tests above are built, and the program when it
# loads the game code from a library.
file(GLOB NX_GEN_PROBE "${NX_GEN_DIR}/main/*.cpp")
if(NOT NX_GEN_PROBE AND NOT NX_GAME_LIBRARY)
    message(WARNING "No generated code in ${NX_GEN_DIR}/main: building the unit tests only")
    return()
elseif(NOT NX_GEN_PROBE)
    message(STATUS "No generated code in ${NX_GEN_DIR}/main: building the program only, not ${NX_GAMELIB_FILE}")
endif()

if(NX_GEN_PROBE)
set(NX_MOD_LIST main sdk)
set(NX_SUBSDK_DEFS "")
foreach(sub subsdk0 subsdk1)
    file(GLOB NX_SUB_PROBE "${NX_GEN_DIR}/${sub}/*.cpp")
    if(NX_SUB_PROBE)
        list(APPEND NX_MOD_LIST ${sub})
        string(TOUPPER ${sub} SUB_UPPER)
        list(APPEND NX_SUBSDK_DEFS "NX_HAS_${SUB_UPPER}=1")
    endif()
endforeach()
set(NX_ALL_GAME_LIBS "")
foreach(mod ${NX_MOD_LIST})
    file(GLOB src CONFIGURE_DEPENDS "${NX_GEN_DIR}/${mod}/*.cpp")
    add_library(game_${mod} STATIC ${src})
    list(APPEND NX_ALL_GAME_LIBS game_${mod})
    target_include_directories(game_${mod} PRIVATE runtime/include "${NX_GEN_DIR}/${mod}")
    if(NX_GAME_LIBRARY AND NOT WIN32)
        # Linked into a shared library. Hidden visibility keeps the calls between recompiled functions direct.
        set_target_properties(game_${mod} PROPERTIES POSITION_INDEPENDENT_CODE ON)
    endif()
    if(ANDROID)
        # Hidden visibility: calls between recompiled functions are direct, not through the PLT.
        # armv8.2-a+crypto: cpu.h's AES/SHA paths need __ARM_FEATURE_AES/SHA2 (the NDK default armv8-a has neither).
        target_compile_options(game_${mod} PRIVATE -O2 -fPIC -fvisibility=hidden -fno-semantic-interposition
                               -march=armv8.2-a+crypto)
    elseif(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_compile_options(game_${mod} PRIVATE -O2 -fvisibility=hidden)
        if(NX_GAME_LIBRARY)
            target_compile_options(game_${mod} PRIVATE -fno-semantic-interposition)
        endif()
    endif()
endforeach()

if(NX_GAME_LIBRARY)
    # wonder_game.dll / libwonder_game.so: the two modules and the jumps to the runtime (runtime/src/gamelib_entry.cpp).
    # Nothing else of the runtime is in it, and it exports only nx_gamelib_bind.
    add_library(${NX_GAME}_game SHARED runtime/src/gamelib_entry.cpp)
    target_include_directories(${NX_GAME}_game PRIVATE runtime/include)
    target_compile_definitions(${NX_GAME}_game PRIVATE NX_GAME_NAME="${NX_GAME}" ${NX_SUBSDK_DEFS})
    target_link_libraries(${NX_GAME}_game PRIVATE ${NX_ALL_GAME_LIBS})
    if(WIN32)
        set_target_properties(${NX_GAME}_game PROPERTIES PREFIX "" IMPORT_PREFIX "")
    endif()
    if(MINGW)
        # The C++ runtime as DLLs (libc++.dll, libunwind.dll, next to the program), shared with it: the runtime throws
        # LongJmp, the recompiled code catches it. A map for tools/symbolize.py, like the program's.
        target_link_options(${NX_GAME}_game PRIVATE "-Wl,-Map,$<TARGET_FILE_DIR:${NX_GAME}_game>/${NX_GAME}_game.map")
    elseif(APPLE)
        target_compile_options(${NX_GAME}_game PRIVATE -fvisibility=hidden)
        target_link_options(${NX_GAME}_game PRIVATE -Wl,-undefined,error)
    elseif(NOT WIN32)
        target_compile_options(${NX_GAME}_game PRIVATE -fvisibility=hidden)
        target_link_options(${NX_GAME}_game PRIVATE -Wl,-Bsymbolic -Wl,--no-undefined)
    endif()
    # Optional pre-recompiled dynamic NROs library (e.g. Mario Party Superstars romfs/nro/*.nro).
    if(EXISTS "${NX_GEN_DIR}/nros/nro_registry.cpp")
        file(GLOB_RECURSE NX_NRO_SRCS CONFIGURE_DEPENDS "${NX_GEN_DIR}/nros/*.cpp")
        add_library(${NX_GAME}_nros SHARED ${NX_NRO_SRCS})
        target_include_directories(${NX_GAME}_nros PRIVATE runtime/include)
        if(WIN32)
            set_target_properties(${NX_GAME}_nros PROPERTIES PREFIX "" IMPORT_PREFIX "")
        endif()
    endif()
endif()
endif()  # NX_GEN_PROBE

# Fonts built into the runtime: the in-game menu's (overlay_ui.cpp) and the button-label font (nvn_button_icons.cpp).
include(cmake/embed_files.cmake)
nx_embed_files("${CMAKE_BINARY_DIR}/generated/nx_embedded_fonts.h"
    kNunitoSemiBold third_party/fonts/Nunito/Nunito-SemiBold.ttf
    kNunitoExtraBold third_party/fonts/Nunito/Nunito-ExtraBold.ttf
    kNotoMenuJP third_party/fonts/NotoFallback/NotoSansJP-menu.ttf
    kNotoMenuKR third_party/fonts/NotoFallback/NotoSansKR-menu.ttf
    kNotoMenuSC third_party/fonts/NotoFallback/NotoSansSC-menu.ttf
    kNotoMenuSans third_party/fonts/NotoFallback/NotoSans-menu.ttf
    kNotoMenuArabic third_party/fonts/NotoFallback/NotoSansArabic-menu.ttf)
include_directories("${CMAKE_BINARY_DIR}/generated")

set(NX_RUNTIME_SOURCES
    runtime/src/main.cpp
    runtime/src/crash_recovery.cpp
    runtime/src/discord_rpc.cpp
    runtime/src/recomp_achievements.cpp
    runtime/src/loader.cpp
    runtime/src/memory.cpp
    runtime/src/kernel.cpp
    runtime/src/kernel_watch.cpp
    runtime/src/ipc.cpp
    runtime/src/svc_am.cpp
    runtime/src/svc_settings.cpp
    runtime/src/svc_nfp.cpp
    runtime/src/svc_misc.cpp
    runtime/src/svc_time.cpp
    runtime/src/svc_process.cpp
    runtime/src/hle_fs.cpp
    runtime/src/svc_account.cpp
    runtime/src/svc_fiber.cpp
    runtime/src/svc_friends.cpp
    runtime/src/svc_ssl.cpp
    runtime/src/nextendo_client.cpp
    runtime/src/openpak_client.cpp
    runtime/src/user_profiles.cpp
    runtime/src/profile_image.cpp
    runtime/src/hle_ro.cpp
    runtime/src/hle_vi.cpp
    runtime/src/hle_hid.cpp
    runtime/src/hle_net.cpp
    runtime/src/hle_ldn.cpp
    runtime/src/lobby_client.cpp
    runtime/src/hle_audio.cpp
    runtime/src/hle_pl.cpp
    runtime/src/ttf_cmap_remap.cpp
    runtime/src/input_script.cpp
    runtime/src/play.cpp
    runtime/src/touch_layout.cpp
    runtime/src/perf_hint.cpp
    runtime/src/frame_stats.cpp
    runtime/src/frametrace.cpp
    runtime/src/write_watch.cpp
    runtime/src/nvn/nvn_caps.cpp
    runtime/src/nvn/nvn_renderpass.cpp
    runtime/src/nvn/nvn_gpu_busy.cpp
    runtime/src/nvn/nvn_janitor.cpp
    runtime/src/nvn/nvn_trace.cpp
    runtime/src/nvn/nvn_device.cpp
    runtime/src/nvn/nvn_objects.cpp
    runtime/src/nvn/nvn_incarnation.cpp
    runtime/src/nvn/nvn_texture_layout.cpp
    runtime/src/nvn/nvn_program.cpp
    runtime/src/nvn/nvn_queue.cpp
    runtime/src/nvn/nvn_cmd.cpp
    runtime/src/nvn/nvn_state.cpp
    runtime/src/nvn/nvn_format.cpp
    runtime/src/nvn/nvn_enums.cpp
    runtime/src/nvn/nvn_sampler.cpp
    runtime/src/nvn/nvn_sampler_objects.cpp
    runtime/src/nvn/nvn_draw_state.cpp
    runtime/src/nvn/nvn_raster.cpp
    runtime/src/nvn/nvn_worker.cpp
    runtime/src/nvn/nvn_shaders.cpp
    runtime/src/nvn/nvn_shader_prepare.cpp
    runtime/src/nvn/nvn_spirv_reflect.cpp
    runtime/src/nvn/nvn_tiling.cpp
    runtime/src/nvn/nvn_vk.cpp
    runtime/src/nvn/nvn_gpu_pick.cpp
    runtime/src/nvn/nvn_image.cpp
    runtime/src/nvn/nvn_frames.cpp
    runtime/src/nvn/nvn_dedup.cpp
    runtime/src/nvn/nvn_written.cpp
    runtime/src/nvn/nvn_replay.cpp
    runtime/src/nvn/nvn_debug.cpp
    runtime/src/nvn/nvn_binds.cpp
    runtime/src/nvn/nvn_copy.cpp
    runtime/src/nvn/nvn_pipeline.cpp
    runtime/src/nvn/nvn_dummy.cpp
    runtime/src/nvn/nvn_fsr.cpp
    runtime/src/nvn/nvn_fxaa.cpp
    runtime/src/nvn/nvn_framegen.cpp
    runtime/src/nvn/nvn_temporal.cpp
    runtime/src/nvn/nvn_button_icons.cpp
    runtime/src/nvn/nvn_compare_twin.cpp
    runtime/src/nvn/nvn_pipeline_cache.cpp
    runtime/src/nvn/nvn_upload.cpp
    runtime/src/nvn/nvn_astc.cpp
    runtime/src/nvn/nvn_spirv_patch.cpp
    runtime/src/nvn/nvn_spirv_int_textures.cpp
    runtime/src/nvn/nvn_spirv_locals.cpp
    runtime/src/nvn/nvn_spirv_unused.cpp
    runtime/src/nvn/nvn_pipeline_async.cpp
    runtime/src/nvn/nvn_spirv_clip.cpp
    runtime/src/nvn/nvn_ultrawide.cpp
    runtime/src/nvn/nvn_present.cpp
    runtime/src/nvn/nvn_hdr.cpp
    runtime/src/nvn/nvn_pipeline_cache.cpp
    runtime/src/nvn/nvn_bc.cpp
    runtime/src/nvn/nvn_draw.cpp
    runtime/src/nvn/nvn_sets.cpp
    runtime/src/nvn/nvn_clears.cpp
    runtime/src/nvn/nvn_mask_clear.cpp
    runtime/src/nvn/nvn_draw_trace.cpp
    runtime/src/vk_bridge.cpp
    runtime/src/vk_swapchain.cpp
    runtime/src/vk_gen.cpp
    runtime/src/vk_present.cpp
    runtime/src/overlay/settings.cpp
    runtime/src/overlay/overlay.cpp
    runtime/src/overlay/overlay_menu.cpp
    runtime/src/overlay/overlay_progress.cpp
    runtime/src/overlay/overlay_ui.cpp
    runtime/src/overlay/option_rows.cpp
    runtime/src/overlay/overlay_vk.cpp
    third_party/imgui/imgui.cpp
    third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_vulkan.cpp
)
# Dear ImGui (third_party/imgui, MIT): the overlay menu. Its Vulkan backend loads functions through the runtime's
# loader (ImGui_ImplVulkan_LoadFunctions), like the rest of the runtime.
set_source_files_properties(third_party/imgui/backends/imgui_impl_vulkan.cpp PROPERTIES
    COMPILE_DEFINITIONS "VK_NO_PROTOTYPES;IMGUI_IMPL_VULKAN_NO_PROTOTYPES")
# AMD FidelityFX FSR 1 (third_party/fsr1, MIT): its CPU-side constant setup (FsrEasuCon, FsrRcasCon).
set_source_files_properties(runtime/src/nvn/nvn_fsr.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/third_party/fsr1")
if(WIN32)
    set(_temporal_defs "$<IF:$<BOOL:${MSVC}>,NX_HAVE_DLSS=1,NX_HAVE_DLSS_DYN=1>")
    set_source_files_properties(runtime/src/nvn/nvn_temporal.cpp PROPERTIES
        INCLUDE_DIRECTORIES "${CMAKE_SOURCE_DIR}/third_party/dlss/include"
        COMPILE_DEFINITIONS "${_temporal_defs}")
endif()
set_source_files_properties(runtime/src/overlay/overlay_vk.cpp PROPERTIES
    COMPILE_DEFINITIONS "IMGUI_IMPL_VULKAN_NO_PROTOTYPES")
file(GLOB NX_GAME_SOURCES CONFIGURE_DEPENDS "${NX_GAME_DIR}/*.cpp")
list(APPEND NX_RUNTIME_SOURCES ${NX_GAME_SOURCES} ${NX_SHADER_SOURCES} runtime/src/gamelib.cpp)
if(NX_GAME_LIBRARY)
    # SuperWonders Launcher: the start screen before the game (setup, settings, mods, updates; launcher/launcher.h)
    list(APPEND NX_RUNTIME_SOURCES runtime/src/launcher/launcher.cpp runtime/src/launcher/game_version.cpp
         runtime/src/launcher/updates.cpp runtime/src/launcher/workshop.cpp runtime/src/launcher/test_pad.cpp
         runtime/src/launcher/update_core.c runtime/src/launcher/update_crypto.c)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        list(APPEND NX_RUNTIME_SOURCES runtime/src/launcher/update_appimage.c)  # (an AppImage updates itself)
    endif()
endif()
# The release's version (VERSION): the launcher shows it, the updater compares it with the newest release's.
file(STRINGS "${CMAKE_SOURCE_DIR}/VERSION" NX_VERSION LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/VERSION")
# The recompiled modules: linked into the program, or loaded from the game code library (above).
if(NX_GAME_LIBRARY)
    set(NX_GAME_MODULES "")
else()
    set(NX_GAME_MODULES game_main game_sdk)
endif()

if(ANDROID)
    # NativeActivity app: lib<game>.so, entry android_main (android_native_app_glue).
    set(GLUE "${ANDROID_NDK}/sources/android/native_app_glue")
    add_library(${NX_GAME} SHARED ${NX_RUNTIME_SOURCES} runtime/src/platform_android.cpp
        runtime/src/platform_android_input.cpp runtime/src/platform_android_audio.cpp runtime/src/memguard_android.cpp
        "${GLUE}/android_native_app_glue.c")
    target_include_directories(${NX_GAME} PRIVATE runtime/include runtime/src third_party/imgui "${NX_GAME_DIR}" "${NX_VULKAN_SDK}/Include" "${GLUE}")
    # Our ANativeActivity_onCreate (platform_android.cpp) runs first, on the UI thread, then calls the glue's.
    set_source_files_properties("${GLUE}/android_native_app_glue.c" PROPERTIES
        COMPILE_DEFINITIONS "ANativeActivity_onCreate=glue_ANativeActivity_onCreate")
    target_link_libraries(${NX_GAME} PRIVATE ${NX_GAME_MODULES} rl_achievements android log aaudio)
    target_compile_options(${NX_GAME} PRIVATE -fvisibility=hidden -fno-semantic-interposition -march=armv8.2-a+crypto)
    # The glue's ANativeActivity_onCreate must be exported. 16 KB page alignment: Android 15+ devices with 16 KB pages.
    target_link_options(${NX_GAME} PRIVATE -u ANativeActivity_onCreate -Wl,-z,max-page-size=16384)
elseif(APPLE)
    # macOS (Apple silicon): SDL3 (window, input, audio) and the Vulkan loader + MoltenVK.
    # NX_SDL_BUNDLED builds SDL3 statically from its release tarball (CI/portable package); OFF uses Homebrew SDL3.
    find_package(Threads REQUIRED)
    option(NX_SDL_BUNDLED "Build SDL3 from source and link it statically" OFF)
    if(NX_SDL_BUNDLED)
        include(FetchContent)
        set(SDL_SHARED OFF CACHE BOOL "" FORCE)
        set(SDL_STATIC ON CACHE BOOL "" FORCE)
        set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
        set(SDL_TESTS OFF CACHE BOOL "" FORCE)
        set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(SDL3
            URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.18/SDL3-3.4.18.tar.gz
            URL_HASH SHA256=9c75cf16330322c217dedd2e0609f1124f1b54b8633e763467b4684d0f4334a3
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
        FetchContent_MakeAvailable(SDL3)
        if(NOT TARGET SDL3::SDL3)
            add_library(SDL3::SDL3 ALIAS SDL3-static)
        endif()
    else()
        find_package(SDL3 REQUIRED CONFIG)
    endif()
    # vk_gen.{h,cpp} require Vulkan headers matching tools/gen_vk.py (1.4.357).
    if(DEFINED ENV{VULKAN_SDK})
        set(NX_VULKAN_INCLUDE "$ENV{VULKAN_SDK}/include")
    else()
        include(FetchContent)
        FetchContent_Declare(VulkanHeaders
            GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
            GIT_TAG v1.4.357
            GIT_SHALLOW TRUE)
        FetchContent_MakeAvailable(VulkanHeaders)
        set(NX_VULKAN_INCLUDE "${vulkanheaders_SOURCE_DIR}/include")
    endif()
    add_executable(${NX_GAME} ${NX_RUNTIME_SOURCES} runtime/src/platform_mac.cpp runtime/src/platform_linux_input.cpp
                   runtime/src/memguard_mac.cpp)
    target_include_directories(${NX_GAME} PRIVATE runtime/include runtime/src third_party/imgui "${NX_GAME_DIR}" "${NX_VULKAN_INCLUDE}")
    target_link_libraries(${NX_GAME} PRIVATE ${NX_GAME_MODULES} rl_achievements SDL3::SDL3 Threads::Threads ${CMAKE_DL_LIBS})
    target_compile_options(${NX_GAME} PRIVATE -fvisibility=hidden)
    # The executable loads near 0x1_0000_0000, below the guest ranges (0x40_0000_0000 and up). The game runs on its
    # own thread with a 64 MiB stack (platform_mac.cpp), so the main thread's stack size does not matter.
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Linux: SDL3 (window, input, audio, the Vulkan surface) and the Vulkan headers from the distribution
    # (Ubuntu/Debian: apt install libsdl3-dev libvulkan-dev). The loader comes with the GPU driver (libvulkan1).
    # The F1 settings menu (pc_menu_win.cpp) is Win32 drawing code and is not built here.
    find_package(Threads REQUIRED)
    # NX_SDL_BUNDLED: SDL3 built from its release here and linked in (the AppImage, built on Ubuntu 22.04, which has no
    # SDL3; tools/linux/package.sh). Off: the distribution's (apt install libsdl3-dev).
    option(NX_SDL_BUNDLED "Build SDL3 from source and link it statically" OFF)
    if(NX_SDL_BUNDLED)
        include(FetchContent)
        set(SDL_SHARED OFF CACHE BOOL "" FORCE)
        set(SDL_STATIC ON CACHE BOOL "" FORCE)
        set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
        set(SDL_TESTS OFF CACHE BOOL "" FORCE)
        set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(SDL3
            URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.18/SDL3-3.4.18.tar.gz
            URL_HASH SHA256=9c75cf16330322c217dedd2e0609f1124f1b54b8633e763467b4684d0f4334a3
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
        FetchContent_MakeAvailable(SDL3)
        if(NOT TARGET SDL3::SDL3)  # (SDL 3.4 as a subproject defines it itself)
            add_library(SDL3::SDL3 ALIAS SDL3-static)
        endif()
    else()
        find_package(SDL3 REQUIRED CONFIG)
    endif()
    # vk_gen.{h,cpp} need the registry version tools/gen_vk.py generated from (1.4.357); distributions ship older
    # headers (Ubuntu 26.04: 1.4.341). Use the LunarG SDK when VULKAN_SDK is set, else Khronos' headers at that tag.
    if(DEFINED ENV{VULKAN_SDK})
        set(NX_VULKAN_INCLUDE "$ENV{VULKAN_SDK}/include")
    else()
        include(FetchContent)
        FetchContent_Declare(VulkanHeaders
            GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
            GIT_TAG v1.4.357
            GIT_SHALLOW TRUE)
        FetchContent_MakeAvailable(VulkanHeaders)
        set(NX_VULKAN_INCLUDE "${vulkanheaders_SOURCE_DIR}/include")
    endif()
    add_executable(${NX_GAME} ${NX_RUNTIME_SOURCES} runtime/src/platform_linux.cpp runtime/src/platform_linux_input.cpp
                   runtime/src/memguard_linux.cpp)
    target_include_directories(${NX_GAME} PRIVATE runtime/include runtime/src third_party/imgui "${NX_GAME_DIR}" "${NX_VULKAN_INCLUDE}")
    target_link_libraries(${NX_GAME} PRIVATE ${NX_GAME_MODULES} rl_achievements SDL3::SDL3 Threads::Threads ${CMAKE_DL_LIBS})
    target_compile_options(${NX_GAME} PRIVATE -fvisibility=hidden)
    # The executable is position dependent and loads at 0x40_0000, far below the guest ranges (0x40_0000_0000 and
    # up); shared libraries and the host heap are mapped top-down from near 0x7fff_ffff_ffff. The game runs on its
    # own thread with a 64 MiB stack (platform_linux.cpp).
    target_link_options(${NX_GAME} PRIVATE -no-pie)
else()
    if(WIN32)
        # SDL's HIDAPI gamepad backend provides native DualSense support without a driver wrapper.
        include(FetchContent)
        set(SDL_SHARED OFF CACHE BOOL "" FORCE)
        set(SDL_STATIC ON CACHE BOOL "" FORCE)
        set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
        set(SDL_TESTS OFF CACHE BOOL "" FORCE)
        set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
        set(SDL3_BUNDLED_SOURCE "${CMAKE_SOURCE_DIR}/tools/portable/source/SDL3-3.4.18")
        if(EXISTS "${SDL3_BUNDLED_SOURCE}/CMakeLists.txt")
            # FetchContent's explicit source override avoids interpreting a Windows path as a file URL.
            set(FETCHCONTENT_SOURCE_DIR_SDL3 "${SDL3_BUNDLED_SOURCE}" CACHE PATH "Bundled SDL source" FORCE)
        endif()
        FetchContent_Declare(SDL3
            URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.18/SDL3-3.4.18.tar.gz
            URL_HASH SHA256=9c75cf16330322c217dedd2e0609f1124f1b54b8633e763467b4684d0f4334a3
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
        FetchContent_MakeAvailable(SDL3)
    endif()
    add_executable(${NX_GAME} ${NX_RUNTIME_SOURCES} runtime/src/platform_win.cpp runtime/src/pc_menu_win.cpp
                   runtime/src/memguard_win.cpp runtime/src/dualsense_haptics.cpp)
    target_include_directories(${NX_GAME} PRIVATE runtime/include runtime/src third_party/imgui "${NX_GAME_DIR}" "${NX_VULKAN_SDK}/Include")
    if(MINGW)
        # LLVM-MinGW ships the XAudio2 2.9 import library under its SDK name. Its plain "xinput" is XInput 1.3 (the
        # DirectX 2010 redistributable, missing on a clean Windows); 1.4 ships with Windows 8 and later.
        target_link_libraries(${NX_GAME} PRIVATE ${NX_GAME_MODULES} rl_achievements xinput1_4 xaudio2_9 advapi32 ole32 psapi shell32 uuid winhttp ws2_32 secur32 crypt32 bcrypt)
        if(NX_GAME_LIBRARY)
            # The C++ runtime shared with the game code library (one copy: LongJmp is thrown here and caught there),
            # so libc++.dll and libunwind.dll go next to the program. The UCRT stays a system DLL.
            get_filename_component(NX_MINGW_BIN "${CMAKE_CXX_COMPILER}" DIRECTORY)
            add_custom_command(TARGET ${NX_GAME} POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${NX_MINGW_BIN}/libc++.dll" "${NX_MINGW_BIN}/libunwind.dll"
                        "$<TARGET_FILE_DIR:${NX_GAME}>")
            if(EXISTS "${NX_MINGW_BIN}/libwinpthread-1.dll")
                add_custom_command(TARGET ${NX_GAME} POST_BUILD
                    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${NX_MINGW_BIN}/libwinpthread-1.dll"
                            "$<TARGET_FILE_DIR:${NX_GAME}>")
            endif()
        else()
            # libc++ and libunwind linked in: without it wonder.exe needs libc++.dll and libunwind.dll next to it, which
            # nothing copies there (the portable pack copies the MSVC runtime). The UCRT stays a system DLL.
            target_link_options(${NX_GAME} PRIVATE -static)
        endif()
    else()
        target_link_libraries(${NX_GAME} PRIVATE ${NX_GAME_MODULES} rl_achievements xinput xaudio2 ole32 psapi winhttp ws2_32 secur32 crypt32 bcrypt)
    endif()
    if(WIN32)
        target_link_libraries(${NX_GAME} PRIVATE SDL3::SDL3-static)
        # Switch 2 controllers over Bluetooth LE (runtime/src/switch2/): WinRT through its C ABI, whose headers come
        # with llvm-mingw; other Windows toolchains get a stub (no such controllers, everything else as before).
        if(MINGW)
            target_sources(${NX_GAME} PRIVATE runtime/src/switch2/switch2.c runtime/src/switch2/switch2_win.c)
            target_link_libraries(${NX_GAME} PRIVATE runtimeobject)
        else()
            target_sources(${NX_GAME} PRIVATE runtime/src/switch2/switch2_stub.c)
        endif()
        # A DualSense's voice coils (runtime/src/dualsense_haptics.cpp) are played by RenHDrum, loaded at run time from
        # beside the program (third_party/renhdrum): replacing the DLL updates it.
        add_custom_command(TARGET ${NX_GAME} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/renhdrum/renhdrum.dll" "$<TARGET_FILE_DIR:${NX_GAME}>"
            VERBATIM)
        if(MSVC)
            target_link_libraries(${NX_GAME} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dlss/lib/nvsdk_ngx_d.lib")
        endif()
        add_custom_command(TARGET ${NX_GAME} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dlss/bin/nvngx_dlss.dll"
                "$<TARGET_FILE_DIR:${NX_GAME}>"
            VERBATIM)
        if(NX_GAME_LIBRARY AND NX_GAME STREQUAL "wonder")
            add_custom_command(TARGET ${NX_GAME} POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "$<TARGET_FILE:${NX_GAME}>" "$<TARGET_FILE_DIR:${NX_GAME}>/wonder-launcher.exe"
                VERBATIM)
        endif()
        if(NX_GAME STREQUAL "wonder")
            file(TO_CMAKE_PATH "${CMAKE_SOURCE_DIR}/assets/wonder_app.ico" WONDER_APP_ICON_PATH)
            configure_file(assets/wonder_app.rc.in "${CMAKE_CURRENT_BINARY_DIR}/wonder_app.rc" @ONLY)
            target_sources(${NX_GAME} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/wonder_app.rc")
        endif()
    endif()
    # The runtime uses the portable C library (getenv, fopen, ...) on every host: no "_s" variants.
    target_compile_definitions(${NX_GAME} PRIVATE _CRT_SECURE_NO_WARNINGS _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING)
    if(MSVC)
        # Keep host allocations low so the guest ranges (0x40_0000_0000..0x70_0000_0000) are always free; a big
        # main-thread stack (recompiled calls nest deeply); a link map for tools/symbolize.py.
        target_link_options(${NX_GAME} PRIVATE /STACK:67108864 /HIGHENTROPYVA:NO /MAP)
    elseif(MINGW)
        # llvm-mingw portable-toolchain equivalents of the MSVC linker options above.
        target_link_options(${NX_GAME} PRIVATE -Wl,--stack,67108864 -Wl,--disable-high-entropy-va
                            "-Wl,-Map,$<TARGET_FILE_DIR:${NX_GAME}>/${NX_GAME}.map")
    endif()
endif()

target_include_directories(${NX_GAME} PRIVATE "${NX_SHADER_OUT}")
target_compile_definitions(${NX_GAME} PRIVATE NX_GAME_NAME="${NX_GAME}" NX_GAMELIB_FILE="${NX_GAMELIB_FILE}"
                           NX_GAME_LIBRARY=$<BOOL:${NX_GAME_LIBRARY}> NX_VERSION_STRING="${NX_VERSION}")
# SuperWonders Update (launcher/updates.cpp): with a release key's public half (tools/sign_update.py --public), only
# signed releases are installed; without one, GitHub's SHA-256 of the archive is still required.
set(SUPERWONDERS_UPDATE_PUBKEY "" CACHE STRING "Release signing key, public half (128 hex digits); empty: not required")
if(SUPERWONDERS_UPDATE_PUBKEY)
    target_compile_definitions(${NX_GAME} PRIVATE SUPERWONDERS_UPDATE_PUBKEY="${SUPERWONDERS_UPDATE_PUBKEY}")
endif()
set(NX_REPORT_ENDPOINT "https://superstarsrecomp.vercel.app/api/report" CACHE STRING "HTTPS endpoint URL for 1-click Discord bug/crash report bridge")
if(NX_REPORT_ENDPOINT)
    target_compile_definitions(${NX_GAME} PRIVATE NX_REPORT_ENDPOINT="${NX_REPORT_ENDPOINT}")
endif()

if(NX_GAME STREQUAL "mps" AND NOT ANDROID)
    add_executable(mps_art_decode tools/mps_art_decode.cpp runtime/src/nvn/nvn_tiling.cpp runtime/src/nvn/nvn_astc.cpp)
    target_include_directories(mps_art_decode PRIVATE runtime/src/nvn third_party/stb)
    if(MINGW)
        target_link_options(mps_art_decode PRIVATE -static)
    endif()
endif()
