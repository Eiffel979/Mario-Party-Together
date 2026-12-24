# MP4's build fingerprint (ADR 0009, amendment after P1-16: what build_id covers).
#
# One id, computed by mpt_mp4_build_id and used everywhere: the module's MPT_MP4_BUILD_ID (the save-state
# header field and the replay and golden-trail identity) and the asset-import recipe's
# runtime_build_version (the cache key). The module build (mp4/CMakeLists.txt) and the host build
# (mp4/host/CMakeLists.txt) call the same function with the same inputs, so a pinned recipe build gets
# the same id on both sides; the recipe's install step checks that it did.
#
# The id is "mp4-" and the first 16 hex digits of the SHA-256 of a canonical text with one line per
# component, in groups:
#   tree       the module build's files in runtimes/gc_wii, by content: of sdk, gx, musyx and mp4, the
#              CMakeLists.txt, every top-level *.cmake (which includes musyx's link-check script, run
#              only by tests: harmless, since it can only make the id change more often), locks, src,
#              include and mp4/tools. Test directories, docs, the host side and patches are left out
#              (patches have their own group)
#   core       core/include, by content
#   patches    the Party Board, aurora and musyx patch sets, each in apply order
#   sources    every lock entry (name, commit, tree) with its state: pinned, unpinned:<fingerprint>
#              (from asset-import's resolver), locked (not resolved by the recipe) or unverified (a
#              developer build outside the recipe)
#   toolchain  compiler ID, version and target, build type, CMake version, the ADR 0008 section 4 flags,
#              and with clang-cl the MSVC toolset and Windows SDK versions, and by content the CRT,
#              STL and import libraries the link resolves and the toolset's crtversion.h and
#              yvals_core.h (ADR 0009, P2-21 amendment item 7): names, versions and hashes, never paths
#   constants  GX backend, the recipe's module-build arguments, main-RAM size, fixed bases and spacing,
#              the Phase 1 gameplay boot flags
#   layout     kStateFormat (src/abi.cpp) and the ABI version (game_abi.h)
#
# It is content-based, never the git commit, so uncommitted edits count and two developers building
# the same commit get the same id. The manifest written next to the module lists every component with
# its hash, plus the repository commit and whether the tree was dirty (those two are not in the id).
#
# Script mode works too (cmake -P): tests/build_id_test.cmake checks that each group changes the id.
# The recipe builds the module in this configuration (recipe.cpp, through recipe_config.h).
set(MPT_MP4_RECIPE_BUILD_TYPE "Release")

include("${CMAKE_CURRENT_LIST_DIR}/../sdk/fp_flags.cmake")

# "clang <version> <target>" from `<compiler> --version`, as the recipe's check_toolchain reads it.
function(mpt_mp4_toolchain_of compiler out_var)
  if(NOT compiler OR NOT EXISTS "${compiler}")
    set(${out_var} "none" PARENT_SCOPE)
    return()
  endif()
  execute_process(COMMAND "${compiler}" --version OUTPUT_VARIABLE _out ERROR_QUIET RESULT_VARIABLE _rc)
  if(NOT _rc EQUAL 0 OR NOT _out MATCHES "clang version ([0-9]+\\.[0-9]+\\.[0-9]+)")
    message(FATAL_ERROR "build_id: ${compiler} --version does not report a Clang version")
  endif()
  set(_version "${CMAKE_MATCH_1}")
  if(NOT _out MATCHES "Target: ([A-Za-z0-9_.-]+)")
    message(FATAL_ERROR "build_id: ${compiler} --version does not report a target")
  endif()
  set(${out_var} "clang ${_version} ${CMAKE_MATCH_1}" PARENT_SCOPE)
endfunction()

# The versions in clang-cl's include search list (`-v` output). Only the layout below each root is
# fixed (VC/Tools/MSVC/<version>/include, <SDK root>/Include/<version>/ucrt); where Visual Studio and
# the SDK are installed, and in what language, is not, so the roots are never matched.
function(mpt_mp4_msvc_versions_from_text text toolset_var sdk_var)
  string(REPLACE "\\" "/" _t "${text}")
  string(REGEX REPLACE "/+" "/" _t "${_t}")
  string(TOLOWER "${_t}" _t)
  if(NOT _t MATCHES "/vc/tools/msvc/([0-9]+\\.[0-9]+\\.[0-9]+)/include")
    message(FATAL_ERROR "build_id: clang-cl uses no MSVC toolset headers; run it from a Visual Studio developer environment")
  endif()
  set(${toolset_var} "${CMAKE_MATCH_1}" PARENT_SCOPE)
  if(NOT _t MATCHES "/include/([0-9]+\\.[0-9]+\\.[0-9]+\\.[0-9]+)/ucrt")
    message(FATAL_ERROR "build_id: clang-cl uses no Windows SDK headers; install the Windows SDK")
  endif()
  set(${sdk_var} "${CMAKE_MATCH_1}" PARENT_SCOPE)
endfunction()

# The MSVC toolset's include folder in clang-cl's include search list (`-v` output), as printed, or "".
function(mpt_mp4_msvc_include_dir_from_text text out_var)
  string(REPLACE "\r" "" _t "${text}")
  string(REPLACE ";" "\\;" _t "${_t}")
  string(REPLACE "\n" ";" _lines "${_t}")
  set(_dir "")
  foreach(_l IN LISTS _lines)
    string(STRIP "${_l}" _l)
    string(REPLACE "\\" "/" _n "${_l}")
    string(REGEX REPLACE "/+" "/" _n "${_n}")
    string(TOLOWER "${_n}" _low)
    if(_low MATCHES "/vc/tools/msvc/[0-9]+\\.[0-9]+\\.[0-9]+/include/?$")
      string(REGEX REPLACE "/$" "" _dir "${_n}")
      break()
    endif()
  endforeach()
  set(${out_var} "${_dir}" PARENT_SCOPE)
endfunction()

# The MSVC toolset and Windows SDK versions clang-cl compiles against (ADR 0009, P2-21 amendment
# item 7), read from the include search list it prints with -v: the same list it uses, whether it took
# INCLUDE from the environment (the recipe bakes the host's) or found Visual Studio itself. "none" for
# a compiler that is not clang-cl.
function(mpt_mp4_msvc_versions_of compiler toolset_var sdk_var)
  set(_toolset none)
  set(_sdk none)
  set(_include "")
  get_filename_component(_name "${compiler}" NAME_WE)
  if(compiler AND EXISTS "${compiler}" AND _name MATCHES "^clang-cl")
    if(CMAKE_SCRIPT_MODE_FILE)
      set(_dir "${CMAKE_CURRENT_BINARY_DIR}")
    else()
      set(_dir "${CMAKE_BINARY_DIR}/CMakeFiles")
    endif()
    # A name of its own per call: configures in parallel (two build trees, or script-mode tests in one
    # folder) never share the probe file.
    string(RANDOM LENGTH 16 _tag)
    set(_probe "${_dir}/mpt_msvc_versions_${_tag}.c")
    file(WRITE "${_probe}" "")
    execute_process(COMMAND "${compiler}" -nologo -v -E "${_probe}"
                    OUTPUT_QUIET ERROR_VARIABLE _err RESULT_VARIABLE _rc)
    file(REMOVE "${_probe}")
    if(NOT _rc EQUAL 0)
      message(FATAL_ERROR "build_id: ${compiler} -v -E failed")
    endif()
    mpt_mp4_msvc_versions_from_text("${_err}" _toolset _sdk)
    mpt_mp4_msvc_include_dir_from_text("${_err}" _include)
  endif()
  set(${toolset_var} "${_toolset}" PARENT_SCOPE)
  set(${sdk_var} "${_sdk}" PARENT_SCOPE)
  if(ARGC GREATER 3)
    set(${ARGV3} "${_include}" PARENT_SCOPE)  # the toolset's include folder
  endif()
endfunction()

# The CRT, STL and SDK files the module is built from, by content (ADR 0009, P2-21 amendment item 7):
# a toolset folder's version does not name its CRT (one folder version has shipped more than one CRT
# package across Visual Studio updates), so every static and import library the link resolves, and the
# toolset headers that say which CRT and STL the code compiles against, are hashed. Names and hashes
# go into the id, never paths. The libraries are resolved as lld-link resolves a bare name that no
# /LIBPATH names: the first folder of LIB holding it. The link itself checks that it read no other
# toolchain library than these, and these with the hashes found here (tools/check_module_link.cmake).
set(MPT_MP4_TOOLCHAIN_LIBS
  msvcrt vcruntime msvcprt oldnames delayimp                      # the toolset's CRT, STL, delay loading
  ucrt                                                            # the SDK's universal CRT
  kernel32 advapi32 dbghelp user32 gdi32 winspool shell32 ole32   # SDK import libraries: CMake's defaults,
  oleaut32 uuid comdlg32 imm32 setupapi version winmm winsqlite3) # the module's and the Dawn renderer's
set(MPT_MP4_TOOLSET_HEADERS crtversion.h yvals_core.h)

# mpt_mp4_toolchain_files(TEXT <var> RECORD <var> [LIB_DIRS <dir>...] [INCLUDE_DIR <dir>])
# TEXT receives the toolchain lines, RECORD "<path>=<sha256>" for every library found (for the link
# check: paths stay out of the id).
function(mpt_mp4_toolchain_files)
  cmake_parse_arguments(PARSE_ARGV 0 A "" "TEXT;RECORD;INCLUDE_DIR" "LIB_DIRS")
  set(_text "")
  set(_record "")
  foreach(_name IN LISTS MPT_MP4_TOOLCHAIN_LIBS)
    set(_hash none)
    foreach(_dir IN LISTS A_LIB_DIRS)
      string(REPLACE "\\" "/" _dir "${_dir}")
      if(_dir STREQUAL "" OR NOT EXISTS "${_dir}/${_name}.lib")
        continue()
      endif()
      set(_path "${_dir}/${_name}.lib")
      file(REAL_PATH "${_path}" _path)
      file(SHA256 "${_path}" _hash)
      list(APPEND _record "${_path}=${_hash}")
      break()
    endforeach()
    string(APPEND _text "toolchain lib ${_name}.lib ${_hash}\n")
  endforeach()
  foreach(_h IN LISTS MPT_MP4_TOOLSET_HEADERS)
    set(_hash none)
    if(A_INCLUDE_DIR)
      if(NOT EXISTS "${A_INCLUDE_DIR}/${_h}")
        message(FATAL_ERROR "build_id: the MSVC toolset at ${A_INCLUDE_DIR} has no ${_h}")
      endif()
      file(SHA256 "${A_INCLUDE_DIR}/${_h}" _hash)
    endif()
    string(APPEND _text "toolchain header ${_h} ${_hash}\n")
  endforeach()
  set(${A_TEXT} "${_text}" PARENT_SCOPE)
  set(${A_RECORD} "${_record}" PARENT_SCOPE)
endfunction()

function(_mpt_mp4_build_id_group text_var group_var name)
  string(SHA256 _h "${${group_var}}")
  set(${text_var} "${${text_var}}group ${name} ${_h}\n${${group_var}}" PARENT_SCOPE)
endfunction()

# mpt_mp4_build_id(ID <var> [MANIFEST <var>] [INPUTS <var>]
#                  GC_WII_DIR <dir> CORE_INCLUDE_DIR <dir>
#                  COMPILER <path> | TOOLCHAIN "<clang version target>"
#                  BUILD_TYPE <type> GX_BACKEND <backend> MSVC_FRONTEND <bool>
#                  [RECIPE_ARGS_HASH <hash>] [SOURCE_STATES <name>=<state>...]
#                  [MSVC_TOOLSET <version> WINDOWS_SDK <version>]
#                  [MSVC_INCLUDE_DIR <dir> MSVC_LIB_DIRS <dir>...] [TOOLCHAIN_RECORD <var>])
# MSVC_TOOLSET, WINDOWS_SDK, MSVC_INCLUDE_DIR and MSVC_LIB_DIRS go with TOOLCHAIN (script-mode tests);
# with COMPILER (clang-cl) they are read from it and from LIB. TOOLCHAIN_RECORD receives the libraries'
# paths and hashes (mpt_mp4_toolchain_files).
# INPUTS receives every file that went into the id, for CMAKE_CONFIGURE_DEPENDS.
function(mpt_mp4_build_id)
  cmake_parse_arguments(PARSE_ARGV 0 A ""
    "ID;MANIFEST;INPUTS;GC_WII_DIR;CORE_INCLUDE_DIR;COMPILER;TOOLCHAIN;BUILD_TYPE;GX_BACKEND;MSVC_FRONTEND;RECIPE_ARGS_HASH;MSVC_TOOLSET;WINDOWS_SDK;MSVC_INCLUDE_DIR;TOOLCHAIN_RECORD"
    "SOURCE_STATES;MSVC_LIB_DIRS")
  foreach(_req ID GC_WII_DIR CORE_INCLUDE_DIR GX_BACKEND)
    if(NOT A_${_req})
      message(FATAL_ERROR "mpt_mp4_build_id: ${_req} is required")
    endif()
  endforeach()
  get_filename_component(_gc "${A_GC_WII_DIR}" ABSOLUTE)
  # In a configure, the globs re-run at build time, so an added or removed input (a new patch) re-runs
  # the configure too; script mode (the group test) has no build to re-run.
  if(CMAKE_SCRIPT_MODE_FILE)
    set(_cd "")
  else()
    set(_cd CONFIGURE_DEPENDS)
  endif()
  get_filename_component(_core "${A_CORE_INCLUDE_DIR}" ABSOLUTE)
  set(_inputs "")

  # ---- tree ----
  # Each folder's own build files (not recursive: tests/ and tools/ below them are not module inputs),
  # then the folders the module build reads as a whole. build_id_test checks that every other file
  # under runtimes/gc_wii is in a folder it excuses.
  file(GLOB _tree_files LIST_DIRECTORIES false ${_cd}
    "${_gc}/CMakeLists.txt"
    "${_gc}/sdk/CMakeLists.txt" "${_gc}/sdk/*.cmake"
    "${_gc}/gx/CMakeLists.txt" "${_gc}/gx/*.cmake" "${_gc}/gx/*.lock"
    "${_gc}/musyx/CMakeLists.txt" "${_gc}/musyx/*.cmake"
    "${_gc}/mp4/CMakeLists.txt" "${_gc}/mp4/*.cmake" "${_gc}/mp4/*.lock")
  file(GLOB_RECURSE _tree_dirs LIST_DIRECTORIES false ${_cd}
    "${_gc}/cmake/*"
    "${_gc}/sdk/src/*" "${_gc}/sdk/include/*"
    "${_gc}/gx/src/*" "${_gc}/gx/include/*"
    "${_gc}/musyx/src/*" "${_gc}/musyx/include/*"
    "${_gc}/mp4/src/*" "${_gc}/mp4/include/*" "${_gc}/mp4/tools/*")
  list(APPEND _tree_files ${_tree_dirs})
  list(SORT _tree_files)
  set(_tree "")
  foreach(_f IN LISTS _tree_files)
    file(SHA256 "${_f}" _h)
    file(RELATIVE_PATH _rel "${_gc}" "${_f}")
    string(APPEND _tree "tree ${_rel} ${_h}\n")
  endforeach()
  list(APPEND _inputs ${_tree_files})

  # ---- core ----
  file(GLOB_RECURSE _core_files LIST_DIRECTORIES false ${_cd} "${_core}/*")
  list(SORT _core_files)
  set(_core_text "")
  foreach(_f IN LISTS _core_files)
    file(SHA256 "${_f}" _h)
    file(RELATIVE_PATH _rel "${_core}" "${_f}")
    string(APPEND _core_text "core core/include/${_rel} ${_h}\n")
  endforeach()
  list(APPEND _inputs ${_core_files})

  # ---- patches, per set in apply order (each set is applied sorted by name) ----
  set(_patches "")
  foreach(_set "mp4/patches/partyboard" "gx/patches/aurora" "musyx/patches")
    file(GLOB _set_files LIST_DIRECTORIES false ${_cd} "${_gc}/${_set}/*.patch")
    list(SORT _set_files)
    foreach(_f IN LISTS _set_files)
      file(SHA256 "${_f}" _h)
      file(RELATIVE_PATH _rel "${_gc}" "${_f}")
      string(APPEND _patches "patch ${_rel} ${_h}\n")
    endforeach()
    list(APPEND _inputs ${_set_files})
  endforeach()

  # ---- sources ----
  set(_states "")
  foreach(_s IN LISTS A_SOURCE_STATES)
    if(_s MATCHES "^([^=]+)=(.+)$")
      set(_state_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
    else()
      message(FATAL_ERROR "mpt_mp4_build_id: SOURCE_STATES entry '${_s}' is not name=state")
    endif()
  endforeach()
  set(_sources "")
  foreach(_lock "mp4/decomp.lock" "gx/aurora.lock" "gx/dawn.lock")
    if(NOT EXISTS "${_gc}/${_lock}")
      continue()
    endif()
    file(READ "${_gc}/${_lock}" _json)
    string(JSON _n LENGTH "${_json}" sources)
    if(_n EQUAL 0)
      continue()
    endif()
    math(EXPR _last "${_n} - 1")
    foreach(_i RANGE ${_last})
      string(JSON _name GET "${_json}" sources ${_i} name)
      string(JSON _commit GET "${_json}" sources ${_i} commit)
      string(JSON _treeid ERROR_VARIABLE _no_tree GET "${_json}" sources ${_i} tree)
      if(_no_tree)
        set(_treeid "-")
      endif()
      if(_lock STREQUAL "mp4/decomp.lock")
        if(DEFINED _state_${_name})
          set(_st "${_state_${_name}}")
        else()
          set(_st "unverified")
        endif()
      else()
        set(_st "locked")
      endif()
      string(APPEND _sources "source ${_lock} ${_name} ${_commit} ${_treeid} ${_st}\n")
    endforeach()
  endforeach()

  # ---- toolchain ----
  if(A_TOOLCHAIN)
    set(_tc "${A_TOOLCHAIN}")
    set(_msvc_toolset none)
    set(_windows_sdk none)
    if(A_MSVC_TOOLSET)
      set(_msvc_toolset "${A_MSVC_TOOLSET}")
    endif()
    if(A_WINDOWS_SDK)
      set(_windows_sdk "${A_WINDOWS_SDK}")
    endif()
    set(_msvc_include "${A_MSVC_INCLUDE_DIR}")
    set(_msvc_lib_dirs ${A_MSVC_LIB_DIRS})
  else()
    mpt_mp4_toolchain_of("${A_COMPILER}" _tc)
    mpt_mp4_msvc_versions_of("${A_COMPILER}" _msvc_toolset _windows_sdk _msvc_include)
    set(_msvc_lib_dirs "")
    if(NOT _msvc_toolset STREQUAL "none")
      set(_msvc_lib_dirs "$ENV{LIB}")
    endif()
  endif()
  set(_tc_files "")
  set(_tc_record "")
  if(NOT _msvc_toolset STREQUAL "none")
    mpt_mp4_toolchain_files(TEXT _tc_files RECORD _tc_record LIB_DIRS ${_msvc_lib_dirs} INCLUDE_DIR "${_msvc_include}")
  endif()
  if(A_MSVC_FRONTEND)
    mpt_gc_fp_flags(_fp TRUE)
  else()
    mpt_gc_fp_flags(_fp FALSE)
  endif()
  string(JOIN " " _fp ${_fp})
  set(_toolchain "toolchain compiler ${_tc}\ntoolchain build_type ${A_BUILD_TYPE}\ntoolchain cmake ${CMAKE_VERSION}\n")
  string(APPEND _toolchain "toolchain fp_flags ${_fp}\n")
  string(APPEND _toolchain "toolchain msvc_toolset ${_msvc_toolset}\ntoolchain windows_sdk ${_windows_sdk}\n")
  string(APPEND _toolchain "${_tc_files}")

  # ---- constants ----
  include("${_gc}/mp4/layout.cmake")
  math(EXPR _spacing "${MPT_MP4_MODULE_BASE} - ${MPT_MP4_ARENA_BASE}" OUTPUT_FORMAT HEXADECIMAL)
  file(READ "${_gc}/mp4/include/mpt/mp4/game_abi.h" _abi_h)
  if(NOT _abi_h MATCHES "#define MPT_MP4_PHASE1_GAMEPLAY_FLAGS (0x[0-9A-Fa-f]+)u")
    message(FATAL_ERROR "build_id: no MPT_MP4_PHASE1_GAMEPLAY_FLAGS in game_abi.h")
  endif()
  set(_flags "${CMAKE_MATCH_1}")
  set(_constants "constant gx_backend ${A_GX_BACKEND}\nconstant recipe_args ${A_RECIPE_ARGS_HASH}\n")
  string(APPEND _constants "constant main_ram_bytes ${MPT_MP4_MAIN_RAM_BYTES}\n")
  string(APPEND _constants "constant module_base ${MPT_MP4_MODULE_BASE}\nconstant arena_base ${MPT_MP4_ARENA_BASE}\n")
  string(APPEND _constants "constant base_spacing ${_spacing}\nconstant phase1_gameplay_flags ${_flags}\n")

  # ---- layout versions ----
  if(NOT _abi_h MATCHES "#define MPT_MP4_ABI_VERSION ([0-9]+)u")
    message(FATAL_ERROR "build_id: no MPT_MP4_ABI_VERSION in game_abi.h")
  endif()
  set(_abi "${CMAKE_MATCH_1}")
  file(READ "${_gc}/mp4/src/abi.cpp" _abi_cpp)
  if(NOT _abi_cpp MATCHES "kStateFormat = ([0-9]+);")
    message(FATAL_ERROR "build_id: no kStateFormat in src/abi.cpp")
  endif()
  set(_layout "layout state_format ${CMAKE_MATCH_1}\nlayout abi_version ${_abi}\n")

  set(_text "mpt-mp4-build-id 1\n")
  _mpt_mp4_build_id_group(_text _tree tree)
  _mpt_mp4_build_id_group(_text _core_text core)
  _mpt_mp4_build_id_group(_text _patches patches)
  _mpt_mp4_build_id_group(_text _sources sources)
  _mpt_mp4_build_id_group(_text _toolchain toolchain)
  _mpt_mp4_build_id_group(_text _constants constants)
  _mpt_mp4_build_id_group(_text _layout layout)
  string(SHA256 _full "${_text}")
  string(SUBSTRING "${_full}" 0 16 _short)
  set(${A_ID} "mp4-${_short}" PARENT_SCOPE)
  if(A_MANIFEST)
    set(${A_MANIFEST} "build_id mp4-${_short}\nsha256 ${_full}\n${_text}" PARENT_SCOPE)
  endif()
  if(A_TOOLCHAIN_RECORD)
    set(${A_TOOLCHAIN_RECORD} "${_tc_record}" PARENT_SCOPE)
  endif()
  if(A_INPUTS)
    list(APPEND _inputs "${_gc}/mp4/layout.cmake" "${_gc}/mp4/build_id.cmake" "${_gc}/sdk/fp_flags.cmake")
    list(REMOVE_DUPLICATES _inputs)
    set(${A_INPUTS} "${_inputs}" PARENT_SCOPE)
  endif()
endfunction()

# The vcpkg headers the module compiles against, as paths below a prefix's include/ (regular
# expressions): SDL3's types, fmt (header-only), xxHash (inlined) and Tracy's markers.
set(MPT_MP4_VCPKG_HEADERS "^SDL3/" "^fmt/" "^xxhash\\.h$" "^xxh3\\.h$" "^tracy/")

# mpt_mp4_recipe_args_identity(TEXT <var> PATHS <var> [INPUTS <var>]
#                              [VCPKG_TRIPLET <triplet>] [VCPKG_MANIFEST_DIR <dir>] ARGS <arg>...)
# The path-independent identity of the recipe's module-build arguments, one line each, whose SHA-256 is
# the build ID's recipe_args constant: two developers building the same commit get the same id (#55
# review).
#  - MPT_DAWN_PREFIX: whether one is given. Dawn's pin is gx/dawn.lock, in the id's tree group, and the
#    backend is a constant.
#  - CMAKE_PREFIX_PATH (vcpkg's installed tree): the triplet, vcpkg.json and vcpkg-configuration.json
#    from VCPKG_MANIFEST_DIR, which hold the packages and the registry baseline that fix their versions.
#  - MPT_MP4_SANITIZE_RUNTIME (test only, issue #124): the UBSan handler source's content. The checks
#    themselves (MPT_MP4_SANITIZE) are an ordinary argument.
#  - Every other argument as it is.
# PATHS receives the paths themselves (for the host's manifest only), INPUTS the files read.
function(mpt_mp4_recipe_args_identity)
  cmake_parse_arguments(PARSE_ARGV 0 A "" "TEXT;PATHS;INPUTS;VCPKG_TRIPLET;VCPKG_MANIFEST_DIR" "ARGS")
  set(_text "")
  set(_paths "")
  set(_inputs "")
  foreach(_a IN LISTS A_ARGS)
    string(REPLACE "\\" "/" _a "${_a}")
    if(_a MATCHES "^-DMPT_DAWN_PREFIX=(.*)$")
      if(CMAKE_MATCH_1)
        string(APPEND _text "dawn_prefix set\n")
      else()
        string(APPEND _text "dawn_prefix unset\n")
      endif()
      string(APPEND _paths "path MPT_DAWN_PREFIX ${CMAKE_MATCH_1}\n")
    elseif(_a MATCHES "^-DCMAKE_PREFIX_PATH=(.*)$")
      string(APPEND _paths "path CMAKE_PREFIX_PATH ${CMAKE_MATCH_1}\n")
      string(APPEND _text "vcpkg triplet ${A_VCPKG_TRIPLET}\n")
      foreach(_vf vcpkg.json vcpkg-configuration.json)
        set(_vp "${A_VCPKG_MANIFEST_DIR}/${_vf}")
        if(A_VCPKG_MANIFEST_DIR AND EXISTS "${_vp}")
          file(SHA256 "${_vp}" _vh)
          list(APPEND _inputs "${_vp}")
        else()
          set(_vh none)
        endif()
        string(APPEND _text "vcpkg ${_vf} ${_vh}\n")
      endforeach()
      # The installed headers by content (ADR 0009, P2-21 amendment item 8): the module links no vcpkg
      # library but compiles against vcpkg headers, and an installed tree can be stale or overlaid while
      # the manifest is unchanged. Only the ports the module includes count (MPT_MP4_VCPKG_HEADERS), each
      # file by its path below include/ and its bytes; the prefix itself never does. The compiler
      # launcher checks every compile's dependency file against the same list (mpt_repro_cc.cmake), so a
      # new include of another port fails the build instead of slipping past the id.
      string(REPLACE ";" "\n" _prefixes "${CMAKE_MATCH_1}")
      string(REPLACE "\n" ";" _prefixes "${_prefixes}")
      set(_hdr_text "")
      foreach(_pre IN LISTS _prefixes)
        if(_pre STREQUAL "" OR NOT IS_DIRECTORY "${_pre}/include")
          continue()
        endif()
        file(GLOB_RECURSE _hdrs LIST_DIRECTORIES false RELATIVE "${_pre}/include" "${_pre}/include/*")
        list(SORT _hdrs)
        foreach(_h IN LISTS _hdrs)
          set(_used FALSE)
          foreach(_re IN LISTS MPT_MP4_VCPKG_HEADERS)
            if(_h MATCHES "${_re}")
              set(_used TRUE)
              break()
            endif()
          endforeach()
          if(NOT _used)
            continue()
          endif()
          file(SHA256 "${_pre}/include/${_h}" _hh)
          string(APPEND _hdr_text "${_h} ${_hh}\n")
          list(APPEND _inputs "${_pre}/include/${_h}")
        endforeach()
        string(APPEND _hdr_text "--\n")
      endforeach()
      string(SHA256 _hdr_hash "${_hdr_text}")
      string(APPEND _text "vcpkg headers ${_hdr_hash}\n")
    elseif(_a MATCHES "^-DMPT_MP4_SANITIZE_RUNTIME=(.*)$")
      set(_rt "${CMAKE_MATCH_1}")
      if(NOT EXISTS "${_rt}")
        message(FATAL_ERROR "mpt_mp4_recipe_args_identity: no sanitizer runtime source at ${_rt}")
      endif()
      file(SHA256 "${_rt}" _rh)
      string(APPEND _text "sanitize_runtime ${_rh}\n")
      string(APPEND _paths "path MPT_MP4_SANITIZE_RUNTIME ${_rt}\n")
      list(APPEND _inputs "${_rt}")
    else()
      string(APPEND _text "${_a}\n")
    endif()
  endforeach()
  set(${A_TEXT} "${_text}" PARENT_SCOPE)
  set(${A_PATHS} "${_paths}" PARENT_SCOPE)
  if(A_INPUTS)
    set(${A_INPUTS} "${_inputs}" PARENT_SCOPE)
  endif()
endfunction()

# The repository commit and whether the module's inputs differ from it: recorded in the manifest next
# to the id (ADR 0009 amendment point 5), never part of it. "none" outside a git checkout.
function(mpt_mp4_tree_state gc_wii_dir core_include_dir out_var)
  find_package(Git QUIET)
  set(_state "commit none\ndirty unknown\n")
  if(GIT_EXECUTABLE)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${gc_wii_dir}" rev-parse HEAD
                    OUTPUT_VARIABLE _head OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE _rc)
    if(_rc EQUAL 0)
      execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${gc_wii_dir}" status --porcelain -- . "${core_include_dir}"
                      OUTPUT_VARIABLE _dirty ERROR_QUIET RESULT_VARIABLE _rc2)
      if(_rc2 EQUAL 0 AND _dirty STREQUAL "")
        set(_state "commit ${_head}\ndirty no\n")
      elseif(_rc2 EQUAL 0)
        set(_state "commit ${_head}\ndirty yes\n")
      else()
        set(_state "commit ${_head}\ndirty unknown\n")
      endif()
    endif()
  endif()
  set(${out_var} "${_state}" PARENT_SCOPE)
endfunction()
