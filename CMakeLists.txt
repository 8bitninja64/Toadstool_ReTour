cmake_minimum_required(VERSION 3.25)
project(ToadstoolReTourRecomp C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Generated C++ from the user's main.dol (tools/build.ps1 runs the recompiler first).
set(MGTT_GEN_DIR "${CMAKE_SOURCE_DIR}/build/recomp_gen" CACHE PATH "Recompiler output directory")
file(GLOB MGTT_GEN_SOURCES CONFIGURE_DEPENDS "${MGTT_GEN_DIR}/*.cpp")

# The game module: code recompiled from the user's disc, loaded by the executable at run time.
# Without generated sources (a fresh clone, CI) only the runtime is built; the module is compiled
# from the player's disc (tools/build.ps1, tools/make_module.ps1, tools/build_linux.sh).
if (MGTT_GEN_SOURCES)
  add_library(mgtt_game SHARED ${MGTT_GEN_SOURCES} src/runtime/module_rt.cpp)
  target_include_directories(mgtt_game PRIVATE src/runtime "${MGTT_GEN_DIR}")
  if (CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(mgtt_game PRIVATE -Wno-unused-label -Wno-unused-variable -Wno-unreachable-code
      -Wno-parentheses-equality -Wno-tautological-compare)
  endif()
  if (NOT WIN32)
    # mgtt_game.so like mgtt_game.dll; its runtime-facing names (guest::g_mem ...) stay its own.
    set_target_properties(mgtt_game PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden)
    target_link_options(mgtt_game PRIVATE -Wl,-Bsymbolic)
  endif()
endif()

set(MGTT_RUNTIME_SOURCES
  src/runtime/audio_out.cpp
  src/runtime/boot.cpp
  src/runtime/boot_args.cpp
  src/runtime/cpu.cpp
  src/runtime/disc.cpp
  src/runtime/dsp_ax.cpp
  src/runtime/gx_fifo.cpp
  src/runtime/hle_card.cpp
  src/runtime/hle_registry.cpp
  src/runtime/hle_dvd.cpp
  src/runtime/hle_os.cpp
  src/runtime/hle_pad.cpp
  src/runtime/hle_thread.cpp
  src/runtime/hle_widescreen.cpp
  src/runtime/game_options.cpp
  src/runtime/overlay.cpp
  src/runtime/hw.cpp
  src/runtime/log.cpp
  src/runtime/memory.cpp
  src/runtime/module_loader.cpp
  src/runtime/native_menu.cpp
  src/runtime/pad_input.cpp
  src/runtime/sched.cpp
  src/runtime/settings.cpp
)

# Aurora: GX on WebGPU (Dawn) + SDL3 window/input.
set(AURORA_ENABLE_DVD ON CACHE BOOL "" FORCE)
set(AURORA_ENABLE_THP OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(extern/aurora EXCLUDE_FROM_ALL)
option(MGTT_AURORA_CHECKS "Build Aurora's GX with debug logging/validation" OFF)
if (MGTT_AURORA_CHECKS)
  target_compile_options(aurora_gx PRIVATE -UNDEBUG)
  target_compile_options(aurora_core PRIVATE -UNDEBUG)
endif()

# An object library so every HLE implementation (self-registering by name) is linked in.
add_library(mgtt_runtime OBJECT ${MGTT_RUNTIME_SOURCES})
target_include_directories(mgtt_runtime PUBLIC src/runtime)
target_link_libraries(mgtt_runtime PUBLIC aurora::card aurora::dvd)
if (WIN32)
  target_link_libraries(mgtt_runtime PUBLIC winmm)
endif()

# Headless runner: no graphics/audio, for bring-up of CPU/OS/HLE.
add_executable(mgtt_headless src/app/main_headless.cpp)
if (NOT WIN32)
  set_target_properties(mgtt_headless PROPERTIES EXCLUDE_FROM_ALL TRUE)  # GNU ld: circular Aurora deps
endif()
if (TARGET mgtt_game)
  add_dependencies(mgtt_headless mgtt_game)
endif()
target_link_libraries(mgtt_headless PRIVATE mgtt_runtime aurora::gx aurora::vi aurora::core)

# The game: Aurora window, GX via gx_bridge.
add_library(mgtt_gx OBJECT src/runtime/gx_bridge.cpp src/runtime/gx_interp.cpp)
target_link_libraries(mgtt_gx PUBLIC mgtt_runtime aurora::core aurora::gx aurora::vi aurora::pad)
# RelWithDebInfo's /Ob1 (MSVC-style flags) only inlines functions marked inline: the runtime's small
# helpers (field, be32, ...) on the GX FIFO path became real calls. Full inlining there.
foreach(_t mgtt_runtime mgtt_gx)
  target_compile_options(${_t} PRIVATE $<$<CXX_COMPILER_FRONTEND_VARIANT:MSVC>:/Ob2>)
endforeach()
add_executable(mgtt src/app/main_window.cpp src/app/overlay.cpp src/app/frame_shot.cpp src/app/update_check.cpp
                    src/app/screenshot.cpp src/app/pad_glyphs.cpp src/app/test_pad.cpp
                    src/app/discord_presence.cpp src/app/prepare_step.cpp)
# The version the updater compares with the latest GitHub release (CI passes the release tag).
# The environment wins over the cache: CI reuses a cached build folder (Linux), whose CMakeCache.txt
# kept "dev" from an untagged build, so the v0.1.0/v0.1.1 Linux releases called themselves "dev".
set(MGTT_VERSION "dev" CACHE STRING "Version of this build (a release tag such as v1.0)")
if (DEFINED ENV{MGTT_VERSION} AND NOT "$ENV{MGTT_VERSION}" STREQUAL "")
  set(MGTT_VERSION "$ENV{MGTT_VERSION}" CACHE STRING "Version of this build (a release tag such as v1.0)" FORCE)
endif()
target_compile_definitions(mgtt PRIVATE MGTT_VERSION="${MGTT_VERSION}")
# nlohmann/json (MIT) for the GitHub API answer: the official single header, checksum pinned.
set(MGTT_JSON_DIR "${CMAKE_BINARY_DIR}/_deps/nlohmann_json/include")
if (NOT EXISTS "${MGTT_JSON_DIR}/nlohmann/json.hpp")
  file(DOWNLOAD https://github.com/nlohmann/json/releases/download/v3.11.3/json.hpp
       "${MGTT_JSON_DIR}/nlohmann/json.hpp"
       EXPECTED_HASH SHA256=9bea4c8066ef4a1c206b2be5a36302f8926f7fdc6087af5d20b417d0cf103ea6)
endif()
target_include_directories(mgtt PRIVATE "${MGTT_JSON_DIR}")
if (TARGET mgtt_game)
  add_dependencies(mgtt mgtt_game)
endif()
target_link_libraries(mgtt PRIVATE mgtt_gx mgtt_runtime aurora::main PNG::PNG)  # PNG: F12 screenshots
target_include_directories(mgtt PRIVATE extern/aurora/lib)
set_target_properties(mgtt PROPERTIES OUTPUT_NAME "ToadstoolReTour")
# Shader fingerprint (tools/cmake/shader_fingerprint.cmake): the shader caches are cleared only when it changes.
file(GLOB_RECURSE MGTT_AURORA_SHADER_SOURCES CONFIGURE_DEPENDS extern/aurora/lib/gx/*.cpp extern/aurora/lib/gx/*.hpp
     extern/aurora/lib/gfx/*.cpp extern/aurora/lib/gfx/*.hpp extern/aurora/lib/webgpu/*.cpp extern/aurora/lib/webgpu/*.hpp)
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/gen/shader_fingerprint.h"
  COMMAND "${CMAKE_COMMAND}" -DAURORA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/extern/aurora"
          -DOUT="${CMAKE_CURRENT_BINARY_DIR}/gen/shader_fingerprint.h" -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/shader_fingerprint.cmake"
  DEPENDS ${MGTT_AURORA_SHADER_SOURCES} "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmake/shader_fingerprint.cmake"
  COMMENT "Shader fingerprint")
target_sources(mgtt PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/gen/shader_fingerprint.h")
target_include_directories(mgtt PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/gen")
if (NOT WIN32)
  target_sources(mgtt PRIVATE src/app/first_start.cpp)
endif()
if (WIN32)
  target_link_libraries(mgtt PRIVATE comdlg32 psapi winhttp shell32 ole32)
  # Shared libraries (Dawn, DXC, SDL3, ...) next to the executable.
  add_custom_command(TARGET mgtt POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_RUNTIME_DLLS:mgtt> $<TARGET_FILE_DIR:mgtt>
    COMMAND_EXPAND_LISTS)
else()
  # Find the game module and shared libraries next to the executable.
  set_target_properties(mgtt mgtt_headless PROPERTIES BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
endif()
# The shader list Aurora seeds the player's pipeline cache from (tools/dev/merge_pipeline_cache.py).
add_custom_command(TARGET mgtt POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_CURRENT_SOURCE_DIR}/assets/initial_pipeline_cache.db
          $<TARGET_FILE_DIR:mgtt>)
file(GLOB MGTT_EXTRA_DLLS "${CMAKE_BINARY_DIR}/_deps/dawn_prebuilt-src/bin/*.dll")
if (MGTT_EXTRA_DLLS)
  add_custom_command(TARGET mgtt POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${MGTT_EXTRA_DLLS} $<TARGET_FILE_DIR:mgtt>)
endif()
