# runtimes/gc_wii: the shared GameCube/Wii SDK replacement layer (owner: runtime-gc-wii).
#
# ADR 0008 §4: game-facing code is built with Clang on every platform (clang-cl on
# Windows), strict IEEE floating point and no FMA contraction. The rest of the repo
# builds with the presets' compiler (MSVC on Windows), so:
#   - configured with Clang (directly, or as its own project): build the targets here;
#   - included from a non-Clang build: build this directory as a separate CMake
#     project with Clang (ExternalProject) and register its tests with CTest.
cmake_minimum_required(VERSION 3.25)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(MptGcWii LANGUAGES C CXX)
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
  set(CMAKE_CXX_EXTENSIONS OFF)
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
  option(MPT_BUILD_TESTS "Build unit tests" ON)
  option(MPT_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
  if(MPT_BUILD_TESTS)
    enable_testing()
  endif()
endif()

include("${CMAKE_CURRENT_LIST_DIR}/cmake/MptReproducible.cmake")

set(MPT_MUSYX_DIR "" CACHE PATH "musyx checkout at the commit in runtimes/gc_wii/mp4/decomp.lock (see musyx/CMakeLists.txt)")
option(MPT_REQUIRE_MUSYX "Fail the configure if MPT_MUSYX_DIR is not a pinned musyx checkout" OFF)
option(MPT_BUILD_MP4_GAME_MODULE "Build the MP4 game module from the pinned sources in mp4/decomp.lock (compile-only without a dump)" OFF)
option(MPT_REQUIRE_GC_WII "Fail the configure if the GameCube SDK layer cannot be built (no Clang); CI sets this" OFF)

set(MPT_CORE_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../core/include" CACHE PATH
  "core/ headers (the SDK uses header-only core types: InputFrame, DeterministicRng, StateHasher, Result)")

# Host tools (the verified source fetcher for aurora.lock/dawn.lock) need asset-import, which only
# the root project has. They are not game code, so they build with the root's compiler.
if(TARGET mpt::asset_import)
  if(MPT_BUILD_TESTS)
    enable_testing()  # the root enables testing after its subdirectories: register the recipe's tests
  endif()
  add_subdirectory(gx/tools)
  add_subdirectory(mp4/recipe)  # asset-import's MP4 build recipe
  add_subdirectory(mp4/host)    # Mp4Runtime, Mp4Adapter and their shell registration (P1-16)
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  enable_language(C)
  if(MPT_BUILD_TESTS)
    enable_testing()  # the root enables testing after its subdirectories; register ours too
  endif()
  # Test only (issue #124): the recipe passes MPT_MP4_SANITIZE from the host's MPT_MP4_RECIPE_SANITIZE,
  # and the checks are part of the module's build ID through the recipe's arguments hash. They cover
  # everything linked into the module (SDK, GX, MusyX and game code), as the dump lane's sanitizer runs
  # need. mp4/CMakeLists.txt links the handlers and refuses a build outside the recipe.
  set(MPT_MP4_SANITIZE "" CACHE STRING "Test only, set by the asset-import recipe: -fsanitize checks for the MP4 module build")
  if(MPT_MP4_SANITIZE)
    if(NOT MPT_BUILD_MP4_GAME_MODULE)
      message(FATAL_ERROR "MPT_MP4_SANITIZE is only for the MP4 game module build (MPT_BUILD_MP4_GAME_MODULE=ON)")
    endif()
    add_compile_options("-fsanitize=${MPT_MP4_SANITIZE}")
    # AddressSanitizer (issue #111): the module links the dynamic ASan runtime, which the host loads at
    # start (the host must be an ASan build too). The MSVC STL's container annotations stay off: Dawn's
    # prebuilt libraries are not instrumented, and the linker refuses a mix (/failifmismatch).
    if(MPT_MP4_SANITIZE MATCHES "(^|,)address(,|$)")
      if(NOT MSVC)
        message(FATAL_ERROR "MPT_MP4_SANITIZE=address is set up for clang-cl only so far")
      endif()
      # No redzones around globals: the runtime handles data and bss as byte images (state regions,
      # stateHash, save states, the pristine copies of game, REL and musyx data), and those copies cross
      # every global's redzone. Static arrays are covered by the array-bounds sweep instead.
      add_compile_options("SHELL:-mllvm -asan-globals=0")
      # A sweep run can go on past a report (ASAN_OPTIONS=halt_on_error=0), one report per site.
      add_compile_options(-fsanitize-recover=address)
      add_compile_definitions(_DISABLE_STL_ANNOTATION _DISABLE_STRING_ANNOTATION _DISABLE_VECTOR_ANNOTATION _DISABLE_OPTIONAL_ANNOTATION)
      execute_process(COMMAND "${CMAKE_CXX_COMPILER}" /clang:-print-resource-dir
                      OUTPUT_VARIABLE _mpt_clang_resource OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE _rc)
      set(_mpt_asan_dir "${_mpt_clang_resource}/lib/windows")
      if(NOT _rc EQUAL 0 OR NOT EXISTS "${_mpt_asan_dir}/clang_rt.asan_dynamic-x86_64.lib")
        message(FATAL_ERROR "MPT_MP4_SANITIZE=address: no ASan runtime in ${_mpt_asan_dir}")
      endif()
      add_link_options("${_mpt_asan_dir}/clang_rt.asan_dynamic-x86_64.lib"
                       "/wholearchive:${_mpt_asan_dir}/clang_rt.asan_dynamic_runtime_thunk-x86_64.lib")
    endif()
  endif()
  if(MPT_BUILD_MP4_GAME_MODULE)
    mpt_repro_enable()  # cmake/MptReproducible.cmake: no host path or time stamp reaches the module
  endif()
  add_subdirectory(sdk)
  add_subdirectory(gx)
  if(MPT_MP4_SANITIZE MATCHES "(^|,)address(,|$)")
    # aurora inlines abseil's SwissTable from headers that change its layout under ASan, while
    # abseil's compiled part comes prebuilt without it; the mix crashes in flat_hash_map. The GX
    # layer is built without ASan (game, SDK and musyx code keep it).
    foreach(_t mpt_gx_frontend mpt_gx_renderer_null mpt_gx_renderer_dawn)
      if(TARGET ${_t})
        target_compile_options(${_t} PRIVATE -fno-sanitize=address)
      endif()
    endforeach()
  endif()
  add_subdirectory(musyx)
  if(MPT_BUILD_MP4_GAME_MODULE)
    add_subdirectory(mp4)
    mpt_repro_write_roots()
  elseif(MPT_BUILD_TESTS)
    # The game module's own machinery tests need no Party Board checkout, so they always run.
    add_subdirectory(mp4/tests/standalone mp4/tests/standalone)
  endif()
  return()
endif()

# ---- Not Clang: build ourselves with Clang as a separate project ---------------------
if(WIN32)
  get_filename_component(_mpt_cl_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
  find_program(MPT_GC_WII_CLANG_CXX NAMES clang-cl
    HINTS "${_mpt_cl_dir}/../../../../../Llvm/x64/bin" "$ENV{ProgramFiles}/LLVM/bin")
  set(MPT_GC_WII_CLANG_C "${MPT_GC_WII_CLANG_CXX}" CACHE FILEPATH "C compiler for runtimes/gc_wii")
else()
  find_program(MPT_GC_WII_CLANG_CXX NAMES clang++ clang++-18 clang++-17)
  find_program(MPT_GC_WII_CLANG_C NAMES clang clang-18 clang-17)
endif()

if(NOT MPT_GC_WII_CLANG_CXX OR NOT MPT_GC_WII_CLANG_C)
  if(MPT_REQUIRE_GC_WII)
    message(FATAL_ERROR "runtimes/gc_wii: no Clang toolchain found and MPT_REQUIRE_GC_WII is ON (ADR 0008 §4). "
                        "Install Clang (clang-cl on Windows) or set MPT_GC_WII_CLANG_CXX / MPT_GC_WII_CLANG_C.")
  endif()
  message(WARNING "runtimes/gc_wii: no Clang toolchain found (ADR 0008 §4 requires it); the GameCube SDK layer is not built. "
                  "Set MPT_GC_WII_CLANG_CXX / MPT_GC_WII_CLANG_C.")
  return()
endif()
message(STATUS "runtimes/gc_wii: building with ${MPT_GC_WII_CLANG_CXX}")

include(ExternalProject)
set(_mpt_gc_bin "${CMAKE_CURRENT_BINARY_DIR}/clang")
set(_mpt_gc_prefix "")
if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
  set(_mpt_gc_prefix "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
endif()
# CMAKE_CACHE_ARGS are written into an initial-cache script, where a native Windows path such as
# C:\Users\... is an invalid escape. Forward every path in CMake form.
foreach(_mpt_gc_path_var MPT_CORE_INCLUDE_DIR MPT_DAWN_PREFIX MPT_SOURCE_CACHE MPT_AURORA_DIR MPT_MUSYX_DIR)
  if(${_mpt_gc_path_var})
    file(TO_CMAKE_PATH "${${_mpt_gc_path_var}}" ${_mpt_gc_path_var})
  endif()
endforeach()
ExternalProject_Add(mpt_gc_wii_clang
  SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}"
  BINARY_DIR "${_mpt_gc_bin}"
  CMAKE_GENERATOR "${CMAKE_GENERATOR}"
  CMAKE_CACHE_ARGS
    "-DCMAKE_C_COMPILER:FILEPATH=${MPT_GC_WII_CLANG_C}"
    "-DCMAKE_CXX_COMPILER:FILEPATH=${MPT_GC_WII_CLANG_CXX}"
    "-DCMAKE_MAKE_PROGRAM:FILEPATH=${CMAKE_MAKE_PROGRAM}"
    "-DCMAKE_BUILD_TYPE:STRING=${CMAKE_BUILD_TYPE}"
    "-DCMAKE_PREFIX_PATH:PATH=${_mpt_gc_prefix}"
    # Without vcpkg's toolchain nothing maps RelWithDebInfo/MinSizeRel onto vcpkg's release
    # packages, and CMake falls back to the debug ones (fmtd.lib): _ITERATOR_DEBUG_LEVEL mismatch.
    "-DCMAKE_MAP_IMPORTED_CONFIG_RELWITHDEBINFO:STRING=Release"
    "-DCMAKE_MAP_IMPORTED_CONFIG_MINSIZEREL:STRING=Release"
    "-DMPT_CORE_INCLUDE_DIR:PATH=${MPT_CORE_INCLUDE_DIR}"
    "-DMPT_BUILD_TESTS:BOOL=${MPT_BUILD_TESTS}"
    "-DMPT_WARNINGS_AS_ERRORS:BOOL=${MPT_WARNINGS_AS_ERRORS}"
    "-DMPT_REQUIRE_GC_WII:BOOL=${MPT_REQUIRE_GC_WII}"
    # GX layer (runtimes/gc_wii/gx, ADR 0007 section 6)
    "-DMPT_GX_BACKEND:STRING=${MPT_GX_BACKEND}"
    "-DMPT_DAWN_PREFIX:PATH=${MPT_DAWN_PREFIX}"
    "-DMPT_REQUIRE_GX:BOOL=${MPT_REQUIRE_GX}"
    "-DMPT_SOURCE_CACHE:PATH=${MPT_SOURCE_CACHE}"
    "-DMPT_AURORA_DIR:PATH=${MPT_AURORA_DIR}"
    "-DMPT_MUSYX_DIR:PATH=${MPT_MUSYX_DIR}"
    "-DMPT_REQUIRE_MUSYX:BOOL=${MPT_REQUIRE_MUSYX}"
    "-DMPT_BUILD_MP4_GAME_MODULE:BOOL=${MPT_BUILD_MP4_GAME_MODULE}"
  INSTALL_COMMAND ""
  BUILD_ALWAYS ON
  USES_TERMINAL_BUILD ON)

if(MPT_BUILD_TESTS)
  enable_testing()  # the root enables testing after its subdirectories
  add_test(NAME gc_wii_sdk
    COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${_mpt_gc_bin}" --output-on-failure --no-tests=error)
endif()
