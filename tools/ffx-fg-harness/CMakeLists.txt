# Standalone harness for per-eye AMD FSR 3.1 frame generation without a
# swapchain. Not part of the main cmake.toml / ctest build.
#
#   cmake -S tools/ffx-fg-harness -B tools/ffx-fg-harness/build -G "Visual Studio 17 2022" -A x64
#   cmake --build tools/ffx-fg-harness/build --config Release
#   tools/ffx-fg-harness/build/Release/ffx_fg_harness.exe [--decoy-dir <older signedbin>] [--only <substr>]
#
# Phase 0 cases drive the FFX API directly. The "module-*" cases (mode C) compile
# and drive the REAL UU3D modules, src/mods/vr/flat3d/Flat3DFrameGen.cpp and
# Flat3DFrameGenInputs.cpp, through their public API.
cmake_minimum_required(VERSION 3.20)
project(ffx_fg_harness LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: the loader tests copy the exe into other folders and run it there.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

get_filename_component(FFX_HARNESS_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(FFX_HARNESS_FLAT3D_DIR "${FFX_HARNESS_REPO_ROOT}/src/mods/vr/flat3d")

add_executable(ffx_fg_harness main.cpp cl_vtable_indices.c
    "${FFX_HARNESS_FLAT3D_DIR}/Flat3DFrameGen.cpp"
    "${FFX_HARNESS_FLAT3D_DIR}/Flat3DFrameGenInputs.cpp")
target_include_directories(ffx_fg_harness PRIVATE
    "${FFX_HARNESS_REPO_ROOT}/dependencies/vendor/ffx-api"
    "${FFX_HARNESS_FLAT3D_DIR}")
target_compile_definitions(ffx_fg_harness PRIVATE
    UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
    FFX_HARNESS_DEFAULT_DLL_DIR="${FFX_HARNESS_REPO_ROOT}/dependencies"
    FFX_HARNESS_DEFAULT_OUT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/out")
target_compile_options(ffx_fg_harness PRIVATE /W3 /utf-8 /EHsc)
# No ffx import library on purpose: the FSR DLLs are loaded by full path and the
# entry points resolved with GetProcAddress, as the real integration does.
target_link_libraries(ffx_fg_harness PRIVATE d3d12 dxgi version d3dcompiler)
