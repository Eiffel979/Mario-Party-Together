# The MP4 build ID changes with every group of its inputs (ADR 0009, amendment after P1-16, point 3).
#
#   cmake -DGC_WII_DIR=<runtimes/gc_wii> -DCORE_INCLUDE_DIR=<core/include> -DWORK=<scratch dir>
#         -P build_id_test.cmake
#
# Copies the input set that build_id.cmake reports into WORK, checks that the copy gives the same id
# as the tree (so the reported set is complete), then changes one input of each group and checks that
# the id changes each time. Needs no compiler: the toolchain is given as text.
cmake_minimum_required(VERSION 3.25)
foreach(_v GC_WII_DIR CORE_INCLUDE_DIR WORK)
  if(NOT ${_v})
    message(FATAL_ERROR "build_id_test: -D${_v}=... is required")
  endif()
endforeach()
include("${GC_WII_DIR}/mp4/build_id.cmake")

set(_toolchain "clang 22.1.3 x86_64-test")
set(_build_type Release)
set(_backend null)
set(_args_hash 0123)
set(_states partyboard=pinned musyx=pinned aurora=pinned)
set(_msvc 14.51.36231)
set(_sdk 10.0.26100.0)
# A synthetic toolset and SDK: the CRT and STL libraries and headers by content (P2-21 item 7).
set(_tc_root "${WORK}-toolchain")
file(REMOVE_RECURSE "${_tc_root}")
set(_msvc_inc "${_tc_root}/MSVC/14.51.36231/include")
set(_msvc_lib "${_tc_root}/MSVC/14.51.36231/lib/x64")
set(_sdk_lib "${_tc_root}/Windows Kits/10/Lib/10.0.26100.0/um/x64")
file(MAKE_DIRECTORY "${_msvc_inc}" "${_msvc_lib}" "${_sdk_lib}")
foreach(_l msvcrt vcruntime msvcprt oldnames delayimp)
  file(WRITE "${_msvc_lib}/${_l}.lib" "${_l} 36244\n")
endforeach()
foreach(_l ucrt kernel32 advapi32)
  file(WRITE "${_sdk_lib}/${_l}.lib" "${_l} 26100\n")
endforeach()
foreach(_h crtversion.h yvals_core.h)
  file(WRITE "${_msvc_inc}/${_h}" "// ${_h} 36244\n")
endforeach()
set(_msvc_libs "${_msvc_lib}" "${_sdk_lib}")
function(id_of gc core out_var)
  mpt_mp4_build_id(ID _id GC_WII_DIR "${gc}" CORE_INCLUDE_DIR "${core}" TOOLCHAIN "${_toolchain}"
    BUILD_TYPE "${_build_type}" GX_BACKEND "${_backend}" MSVC_FRONTEND FALSE RECIPE_ARGS_HASH "${_args_hash}"
    SOURCE_STATES ${_states} MSVC_TOOLSET "${_msvc}" WINDOWS_SDK "${_sdk}"
    MSVC_INCLUDE_DIR "${_msvc_inc}" MSVC_LIB_DIRS ${_msvc_libs})
  set(${out_var} "${_id}" PARENT_SCOPE)
endfunction()

# Copy every reported input.
mpt_mp4_build_id(ID _tree_id INPUTS _inputs GC_WII_DIR "${GC_WII_DIR}" CORE_INCLUDE_DIR "${CORE_INCLUDE_DIR}"
  TOOLCHAIN "${_toolchain}" BUILD_TYPE "${_build_type}" GX_BACKEND "${_backend}" MSVC_FRONTEND FALSE
  RECIPE_ARGS_HASH "${_args_hash}" SOURCE_STATES ${_states} MSVC_TOOLSET "${_msvc}" WINDOWS_SDK "${_sdk}"
  MSVC_INCLUDE_DIR "${_msvc_inc}" MSVC_LIB_DIRS ${_msvc_libs})
# Coverage: every file under runtimes/gc_wii is a reported input or lies in a folder the module build
# never reads. A new folder (or a glob that loses one, such as cmake/ or mp4/tools/) fails here until it is
# added to build_id.cmake or to this list with its reason.
set(_not_inputs
  "^(sdk|gx|musyx|mp4)/tests/"   # tests; the recipe configures with MPT_BUILD_TESTS=OFF
  "^mp4/recipe/"                 # asset-import's recipe, built by the root project
  "^mp4/host/"                   # the host's runtime and adapter, built by the root project
  "^gx/tools/"                   # host tools (source fetcher, Dawn build), not module code; Dawn is in the args hash
  "^gx/patches/aurora/LICENSE-"  # licence text, never applied
  "(^|/)README\\.md$")
get_filename_component(_src_gc_abs "${GC_WII_DIR}" ABSOLUTE)
file(GLOB_RECURSE _all_files LIST_DIRECTORIES false "${_src_gc_abs}/*")
set(_uncovered "")
foreach(_f IN LISTS _all_files)
  list(FIND _inputs "${_f}" _at)
  if(_at GREATER_EQUAL 0)
    continue()
  endif()
  file(RELATIVE_PATH _rel "${_src_gc_abs}" "${_f}")
  set(_excused FALSE)
  foreach(_re IN LISTS _not_inputs)
    if(_rel MATCHES "${_re}")
      set(_excused TRUE)
      break()
    endif()
  endforeach()
  if(NOT _excused)
    list(APPEND _uncovered "${_rel}")
  endif()
endforeach()
if(_uncovered)
  list(JOIN _uncovered "\n  " _list)
  message(FATAL_ERROR "build_id_test: files in no build ID group and in no excused folder:\n  ${_list}")
endif()

file(REMOVE_RECURSE "${WORK}")
set(_gc "${WORK}/runtimes/gc_wii")
set(_core "${WORK}/core/include")
get_filename_component(_src_gc "${GC_WII_DIR}" ABSOLUTE)
get_filename_component(_src_core "${CORE_INCLUDE_DIR}" ABSOLUTE)
foreach(_f IN LISTS _inputs)
  string(FIND "${_f}" "${_src_core}/" _in_core)
  if(_in_core EQUAL 0)
    file(RELATIVE_PATH _rel "${_src_core}" "${_f}")
    set(_dest "${_core}/${_rel}")
  else()
    file(RELATIVE_PATH _rel "${_src_gc}" "${_f}")
    set(_dest "${_gc}/${_rel}")
  endif()
  get_filename_component(_dir "${_dest}" DIRECTORY)
  file(MAKE_DIRECTORY "${_dir}")
  file(COPY_FILE "${_f}" "${_dest}" ONLY_IF_DIFFERENT)
endforeach()

id_of("${_gc}" "${_core}" _base)
if(NOT _base STREQUAL _tree_id)
  message(FATAL_ERROR "build_id_test: the copied inputs give ${_base}, the tree ${_tree_id}: the input set is incomplete")
endif()
id_of("${_gc}" "${_core}" _again)
if(NOT _again STREQUAL _base)
  message(FATAL_ERROR "build_id_test: the id is not stable (${_base}, then ${_again})")
endif()

set(_failures 0)
set(_ref "${_base}")
macro(expect_change what)
  id_of("${_gc}" "${_core}" _changed)
  if(_changed STREQUAL _ref)
    message(SEND_ERROR "build_id_test: changing ${what} kept the id ${_ref}")
    math(EXPR _failures "${_failures} + 1")
  else()
    message(STATUS "build_id_test: ${what}: ${_ref} -> ${_changed}")
  endif()
endmacro()

# Puts a copied input back from the tree (file(WRITE) would change its line endings on Windows).
macro(restore path)
  file(RELATIVE_PATH _r "${WORK}" "${path}")
  if(_r MATCHES "^core/include/(.*)$")
    file(COPY_FILE "${_src_core}/${CMAKE_MATCH_1}" "${path}")
  else()
    string(REGEX REPLACE "^runtimes/gc_wii/" "" _r "${_r}")
    file(COPY_FILE "${_src_gc}/${_r}" "${path}")
  endif()
endmacro()

# One byte more at the end of a file of a group (file(APPEND) adds exactly that byte), then the original.
macro(change_file group path)
  file(APPEND "${path}" " ")
  expect_change("${group} (${path})")
  restore("${path}")
endmacro()

# A targeted edit of a file: the reference is the same file rewritten unchanged, so only the edit counts.
macro(change_text what path from to)
  file(READ "${path}" _orig)
  string(REGEX REPLACE "${from}" "${to}" _edited "${_orig}")
  if(_edited STREQUAL _orig)
    message(FATAL_ERROR "build_id_test: '${from}' is not in ${path}")
  endif()
  file(WRITE "${path}" "${_orig}")
  id_of("${_gc}" "${_core}" _ref)
  file(WRITE "${path}" "${_edited}")
  expect_change("${what}")
  restore("${path}")
  set(_ref "${_base}")
endmacro()

# A file group's first file, by name.
macro(first_file out_var pattern)
  file(GLOB_RECURSE _matches LIST_DIRECTORIES false "${pattern}")
  list(SORT _matches)
  list(GET _matches 0 ${out_var})
endmacro()

change_file(tree "${_gc}/sdk/src/sdk.cpp")
change_file(tree "${_gc}/mp4/tools/isolate_rel.cmake")
change_file(tree "${_gc}/cmake/mpt_repro_cc.cmake")
first_file(_core_file "${_core}/*")
change_file(core "${_core_file}")
first_file(_patch "${_gc}/mp4/patches/partyboard/*.patch")
change_file(patches "${_patch}")
first_file(_patch "${_gc}/gx/patches/aurora/*.patch")
change_file(patches "${_patch}")

# sources: a pin's state (an unpinned override), and a lock entry's commit.
set(_states partyboard=pinned musyx=unpinned:tree:0000 aurora=pinned)
expect_change("sources (musyx unpinned)")
set(_states partyboard=pinned musyx=pinned aurora=pinned)
change_text("sources (partyboard commit)" "${_gc}/mp4/decomp.lock"
            "98ac07fd1e8f7ab938bbb6fe75789fad99419010" "98ac07fd1e8f7ab938bbb6fe75789fad99419011")

# toolchain
set(_toolchain "clang 22.1.4 x86_64-test")
expect_change("toolchain (compiler version)")
set(_toolchain "clang 22.1.3 x86_64-test")
set(_build_type RelWithDebInfo)
expect_change("toolchain (build type)")
set(_build_type Release)
set(_msvc 14.51.36232)
expect_change("toolchain (MSVC toolset)")
set(_msvc 14.51.36231)
set(_sdk 10.0.26101.0)
expect_change("toolchain (Windows SDK)")
set(_sdk 10.0.26100.0)

# The CRT by content: a folder of the same version holding another CRT package (another Visual Studio
# update) gives another id, through each library and header; LIB's order decides which file counts.
macro(expect_tc_change what path)
  file(READ "${path}" _tc_orig)
  file(APPEND "${path}" "36254\n")
  expect_change("toolchain (${what})")
  file(WRITE "${path}" "${_tc_orig}")
endmacro()
expect_tc_change("msvcrt.lib of another update" "${_msvc_lib}/msvcrt.lib")
expect_tc_change("vcruntime.lib of another update" "${_msvc_lib}/vcruntime.lib")
expect_tc_change("msvcprt.lib of another update" "${_msvc_lib}/msvcprt.lib")
expect_tc_change("delayimp.lib of another update" "${_msvc_lib}/delayimp.lib")
expect_tc_change("the SDK's ucrt.lib" "${_sdk_lib}/ucrt.lib")
expect_tc_change("an SDK import library" "${_sdk_lib}/kernel32.lib")
expect_tc_change("crtversion.h" "${_msvc_inc}/crtversion.h")
expect_tc_change("yvals_core.h" "${_msvc_inc}/yvals_core.h")
set(_other_lib "${_tc_root}/other update/14.51.36231/lib/x64")
file(MAKE_DIRECTORY "${_other_lib}")
file(WRITE "${_other_lib}/msvcrt.lib" "msvcrt 36254\n")
set(_msvc_libs "${_other_lib}" "${_msvc_lib}" "${_sdk_lib}")
expect_change("toolchain (LIB names another folder of the same version first)")
set(_msvc_libs "${_msvc_lib}" "${_other_lib}" "${_sdk_lib}")
id_of("${_gc}" "${_core}" _later)
if(NOT _later STREQUAL _base)
  message(SEND_ERROR "build_id_test: a library behind the first one LIB names changed the id")
  math(EXPR _failures "${_failures} + 1")
endif()
set(_msvc_libs "${_msvc_lib}" "${_sdk_lib}")

# The toolset and SDK versions come from clang-cl's include search list, wherever Visual Studio and the
# SDK are installed and whatever the folder names' language (ADR 0009, P2-21 amendment item 7).
function(expect_versions what text want_msvc want_sdk want_include)
  mpt_mp4_msvc_versions_from_text("${text}" _m _s)
  if(NOT _m STREQUAL want_msvc OR NOT _s STREQUAL want_sdk)
    message(SEND_ERROR "build_id_test: ${what}: read ${_m} and ${_s}, not ${want_msvc} and ${want_sdk}")
  endif()
  mpt_mp4_msvc_include_dir_from_text("${text}" _i)
  if(NOT _i STREQUAL want_include)
    message(SEND_ERROR "build_id_test: ${what}: read the toolset headers at '${_i}', not '${want_include}'")
  endif()
endfunction()
expect_versions("default install, vcvars spelling" [=[
#include <...> search starts here:
 C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\Llvm\x64\lib\clang\22\include
 C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.51.36231\include
 C:\Program Files (x86)\Windows Kits\10\include\10.0.26100.0\ucrt
 C:\Program Files (x86)\Windows Kits\10\\include\10.0.26100.0\\um
End of search list.
]=] 14.51.36231 10.0.26100.0
  "C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC/14.51.36231/include")
expect_versions("other drive, non-English folders, own SDK root" [=[
#include <...> search starts here:
 D:\Entwicklung\Visual Studio Gemeinschaft\VC\Tools\Llvm\x64\lib\clang\22\include
 D:\Entwicklung\Visual Studio Gemeinschaft\VC\Tools\MSVC\14.50.35717\include
 E:\Kits de développement\Include\10.0.22621.0\ucrt
End of search list.
]=] 14.50.35717 10.0.22621.0
  "D:/Entwicklung/Visual Studio Gemeinschaft/VC/Tools/MSVC/14.50.35717/include")

# constants
set(_backend dawn)
expect_change("constants (GX backend)")
set(_backend null)
set(_args_hash 0124)
expect_change("constants (recipe arguments)")
set(_args_hash 0123)
change_text("constants (main RAM)" "${_gc}/mp4/layout.cmake" "MAIN_RAM_BYTES \"[0-9]+\"" "MAIN_RAM_BYTES \"125829120\"")
change_text("constants (module base)" "${_gc}/mp4/layout.cmake" "MODULE_BASE \"0x[0-9a-fA-F]+\"" "MODULE_BASE \"0x600000000000\"")

# layout versions
change_text("layout (kStateFormat)" "${_gc}/mp4/src/abi.cpp" "kStateFormat = ([0-9]+);" "kStateFormat = 99;")
change_text("layout (ABI version)" "${_gc}/mp4/include/mpt/mp4/game_abi.h" "MPT_MP4_ABI_VERSION ([0-9]+)u" "MPT_MP4_ABI_VERSION 99u")

# The recipe's arguments (mpt_mp4_recipe_args_identity, issue #124): a sanitizer build and its handler
# source's content change the arguments' identity; the paths of the handlers and of Dawn do not.
set(_rt_a "${WORK}/sanitize/a/handlers.c")
set(_rt_b "${WORK}/sanitize/b/handlers.c")
file(WRITE "${_rt_a}" "/* synthetic handlers */
")
file(WRITE "${_rt_b}" "/* synthetic handlers */
")
function(args_hash out_var)
  mpt_mp4_recipe_args_identity(TEXT _t PATHS _p ARGS ${ARGN})
  string(SHA256 _h "${_t}")
  set(${out_var} "${_h}" PARENT_SCOPE)
endfunction()
macro(expect_args what expect a b)
  if("${a}" STREQUAL "${b}")
    set(_got same)
  else()
    set(_got differ)
  endif()
  if(_got STREQUAL "${expect}")
    message(STATUS "build_id_test: recipe arguments, ${what}: ${expect}")
  else()
    message(SEND_ERROR "build_id_test: recipe arguments, ${what}: expected ${expect}")
    math(EXPR _failures "${_failures} + 1")
  endif()
endmacro()
args_hash(_plain -DMPT_GX_BACKEND=null "-DMPT_DAWN_PREFIX=")
args_hash(_san -DMPT_GX_BACKEND=null "-DMPT_DAWN_PREFIX=" -DMPT_MP4_SANITIZE=float-cast-overflow "-DMPT_MP4_SANITIZE_RUNTIME=${_rt_a}")
args_hash(_san2 -DMPT_GX_BACKEND=null "-DMPT_DAWN_PREFIX=" -DMPT_MP4_SANITIZE=float-cast-overflow,array-bounds "-DMPT_MP4_SANITIZE_RUNTIME=${_rt_a}")
args_hash(_san_moved -DMPT_GX_BACKEND=null "-DMPT_DAWN_PREFIX=" -DMPT_MP4_SANITIZE=float-cast-overflow "-DMPT_MP4_SANITIZE_RUNTIME=${_rt_b}")
expect_args("sanitizer on" differ "${_plain}" "${_san}")
expect_args("other checks" differ "${_san}" "${_san2}")
expect_args("handlers moved" same "${_san}" "${_san_moved}")
file(APPEND "${_rt_b}" " ")
args_hash(_san_edited -DMPT_GX_BACKEND=null "-DMPT_DAWN_PREFIX=" -DMPT_MP4_SANITIZE=float-cast-overflow "-DMPT_MP4_SANITIZE_RUNTIME=${_rt_b}")
expect_args("handlers edited" differ "${_san}" "${_san_edited}")
args_hash(_dawn_a -DMPT_GX_BACKEND=dawn "-DMPT_DAWN_PREFIX=${WORK}/dawn-a")
args_hash(_dawn_b -DMPT_GX_BACKEND=dawn "-DMPT_DAWN_PREFIX=${WORK}/dawn-b")
expect_args("Dawn prefix moved" same "${_dawn_a}" "${_dawn_b}")
# vcpkg headers by content, never by the prefix's path (ADR 0009, P2-21 amendment item 8).
foreach(_v a b)
  file(MAKE_DIRECTORY "${WORK}/vcpkg ${_v}/include/fmt")
  file(WRITE "${WORK}/vcpkg ${_v}/include/fmt/format.h" "// fmt\n")
  file(WRITE "${WORK}/vcpkg ${_v}/include/xxhash.h" "// xxhash\n")
endforeach()
args_hash(_hdr_a -DMPT_GX_BACKEND=null "-DCMAKE_PREFIX_PATH=${WORK}/vcpkg a")
args_hash(_hdr_b -DMPT_GX_BACKEND=null "-DCMAKE_PREFIX_PATH=${WORK}/vcpkg b")
expect_args("vcpkg prefix moved" same "${_hdr_a}" "${_hdr_b}")
file(APPEND "${WORK}/vcpkg b/include/fmt/format.h" "// stale\n")
args_hash(_hdr_edited -DMPT_GX_BACKEND=null "-DCMAKE_PREFIX_PATH=${WORK}/vcpkg b")
expect_args("vcpkg header edited" differ "${_hdr_a}" "${_hdr_edited}")
file(WRITE "${WORK}/vcpkg a/include/fmt/extra.h" "// overlay\n")
args_hash(_hdr_added -DMPT_GX_BACKEND=null "-DCMAKE_PREFIX_PATH=${WORK}/vcpkg a")
expect_args("vcpkg header added" differ "${_hdr_a}" "${_hdr_added}")
file(REMOVE "${WORK}/vcpkg a/include/fmt/extra.h")
# A header's name counts as well as its bytes: the same content under another name is another tree.
file(RENAME "${WORK}/vcpkg a/include/fmt/format.h" "${WORK}/vcpkg a/include/fmt/core.h")
args_hash(_hdr_renamed -DMPT_GX_BACKEND=null "-DCMAKE_PREFIX_PATH=${WORK}/vcpkg a")
expect_args("vcpkg header renamed" differ "${_hdr_a}" "${_hdr_renamed}")
file(RENAME "${WORK}/vcpkg a/include/fmt/core.h" "${WORK}/vcpkg a/include/fmt/format.h")
# Only the ports the module includes count (MPT_MP4_VCPKG_HEADERS): another port's headers do not.
file(MAKE_DIRECTORY "${WORK}/vcpkg a/include/nlohmann")
file(WRITE "${WORK}/vcpkg a/include/nlohmann/json.hpp" "// another port\n")
file(WRITE "${WORK}/vcpkg a/include/zlib.h" "// another port\n")
args_hash(_hdr_other -DMPT_GX_BACKEND=null "-DCMAKE_PREFIX_PATH=${WORK}/vcpkg a")
expect_args("another port's headers added" same "${_hdr_a}" "${_hdr_other}")

id_of("${_gc}" "${_core}" _restored)
if(NOT _restored STREQUAL _base)
  message(FATAL_ERROR "build_id_test: restoring every input gave ${_restored}, not ${_base}")
endif()
if(_failures GREATER 0)
  message(FATAL_ERROR "build_id_test: ${_failures} change(s) kept the id")
endif()
message(STATUS "build_id_test: every group changes the id")
