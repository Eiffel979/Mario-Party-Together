cmake_minimum_required(VERSION 3.25)

project(MarioPartyTogether
  VERSION 0.0.0
  DESCRIPTION "Host shell that runs mainline Mario Party titles natively from user-supplied dumps"
  LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# MSVC 14.52 (cl 19.52) loses `a.member = {}` in optimized code when `a` is a copy and is copied again
# (issue #217). This undocumented switch turns off the optimization at fault; cl 19.44 does not know it.
# tests/unit/test_compiler.cpp fails where the switch is missing or no longer helps, and will show
# whether a newer compiler needs it too, but only in an optimized build (not in windows-debug).
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 19.52
   AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19.53)
  add_compile_options(/d2aliased-copy-prop-)
endif()

option(MPT_BUILD_TESTS "Build unit tests" ON)
option(MPT_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

# Common warning set, applied per target via mpt_set_warnings().
function(mpt_set_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
    if(MPT_WARNINGS_AS_ERRORS)
      target_compile_options(${target} PRIVATE /WX)
    endif()
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)
    if(MPT_WARNINGS_AS_ERRORS)
      target_compile_options(${target} PRIVATE -Werror)
    endif()
  endif()
endfunction()

# Title registration for the shell (P1-06 a). A runtime's CMakeLists.txt calls
#   mpt_register_title(TARGET <library> FUNCTION <name>)
# where <library> defines `void <name>(mpt::shell::ShellTitles&)` (core/shell/titles.h)
# at global scope, with C++ linkage. The shell's register_titles() is generated from
# these calls at the end of this file.
#
# <library> is the title's HOST-SIDE runtime and adapter, built by this tree's compiler
# like the shell. Code that ADR 0008 requires to be built with Clang (the SDK layer, the
# GX front end and the game module) is never a registration target: the host side reaches
# it only through the game module's C ABI (ADR 0008, amendment after P1-06).
function(mpt_register_title)
  cmake_parse_arguments(ARG "" "TARGET;FUNCTION" "" ${ARGN})
  if(NOT ARG_TARGET OR NOT ARG_FUNCTION)
    message(FATAL_ERROR "mpt_register_title needs TARGET and FUNCTION")
  endif()
  if(NOT ARG_FUNCTION MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
    message(FATAL_ERROR "mpt_register_title: FUNCTION '${ARG_FUNCTION}' must be a plain identifier "
                        "(it is declared at global scope in the generated file)")
  endif()
  if(NOT TARGET ${ARG_TARGET})
    message(FATAL_ERROR "mpt_register_title: '${ARG_TARGET}' is not a target (call it after add_library)")
  endif()
  get_target_property(_imported ${ARG_TARGET} IMPORTED)
  if(_imported)
    message(FATAL_ERROR "mpt_register_title: '${ARG_TARGET}' is imported; register the host-side "
                        "runtime library built by this tree instead")
  endif()
  set_property(GLOBAL APPEND PROPERTY MPT_TITLE_TARGETS ${ARG_TARGET})
  set_property(GLOBAL APPEND PROPERTY MPT_TITLE_FUNCTIONS ${ARG_FUNCTION})
endfunction()

find_package(SDL3 CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(nlohmann_json_schema_validator CONFIG REQUIRED)

# asset-import first: core/ reads MPT_KNOWN_DUMPS_JSON from it.
add_subdirectory(asset-import)
add_subdirectory(core)
add_subdirectory(input)
# Player-facing launcher (ADR 0010, P1-23). After core/ and input/: it links their public
# targets only, never a runtime or adapter.
add_subdirectory(ui)
# Online play (owner: netplay, ADR 0015). The network simulator has no dependencies.
add_subdirectory(net)
# The room-listing service (owner: netplay, ADR 0015 section 5): the self-hosted reference server.
add_subdirectory(server)
# GX renderer for runtimes/gc_wii (ADR 0007 §6, P1-14 gate amendment). `null` needs no GPU
# and no Dawn build; `dawn` needs Dawn installed at MPT_DAWN_PREFIX by
# runtimes/gc_wii/gx/tools/build_dawn.cmake.
set(MPT_GX_BACKEND "null" CACHE STRING "GX renderer for runtimes/gc_wii: null or dawn")
set_property(CACHE MPT_GX_BACKEND PROPERTY STRINGS null dawn)
set(MPT_DAWN_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/external/dawn" CACHE PATH
  "Dawn install prefix made by runtimes/gc_wii/gx/tools/build_dawn.cmake")
option(MPT_REQUIRE_GX "Fail the configure if the GX layer cannot be built (always on for MPT_GX_BACKEND=dawn)" OFF)
# The MP4 game module (ADR 0009). OFF: only the module's dump-free machinery tests are built
# (mp4/tests/standalone). ON: mp4_game and all of its tests are built from the pins in
# runtimes/gc_wii/mp4/decomp.lock, found under MPT_SOURCE_CACHE. No dump is read and nothing from
# the game is produced. Public CI may build it but not run it (ADR 0009, Consequences), so a CI
# job leaves out mp4_game_abi, the one test that loads the module. runtimes/gc_wii
# declares the same option for its stand-alone and Clang sub-builds, and owns the gate itself.
option(MPT_BUILD_MP4_GAME_MODULE "Build the MP4 game module from the pinned sources in mp4/decomp.lock (compile-only without a dump)" OFF)

# GameCube/Wii SDK layer: built with Clang as its own project (ADR 0008 §4).
add_subdirectory(runtimes/gc_wii)
# ON must not be skipped silently: without Clang (and MPT_REQUIRE_GC_WII OFF), runtimes/gc_wii
# builds nothing. With Clang, a missing pin already fails the configure (Clang root) or the
# mpt_gc_wii_clang sub-build's configure (other roots).
if(MPT_BUILD_MP4_GAME_MODULE AND NOT TARGET mp4_game AND NOT TARGET mpt_gc_wii_clang)
  message(FATAL_ERROR "MPT_BUILD_MP4_GAME_MODULE is ON, but runtimes/gc_wii was not built (no Clang toolchain; ADR 0008 §4). "
                      "Install Clang, or set MPT_GC_WII_CLANG_CXX / MPT_GC_WII_CLANG_C.")
endif()

# Rulesets (P2-40): schema, validator, resolver and presets. After the runtimes, so its tests can
# cross-check its title data against an adapter catalog when one is built (mpt::mp4_adapter).
add_subdirectory(rules)

# Every runtime is added above, so the shell's title list is complete.
mpt_generate_title_registration(mpt_shell)

if(MPT_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
