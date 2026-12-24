# Reproducible game-module builds (P2-13; ADR 0009, P2-21 amendment items 7 and 8). The same sources,
# dump and toolchain give the same module bytes whatever the repository path, source cache, build
# folder, user name or temp folder: a save state holds return addresses and function pointers of the
# module, so an equal build_id must mean an equal module.
#
# Windows (clang-cl): every C and C++ compile runs through cmake/mpt_repro_cc.cmake, which
#  - maps every root below (repository, build folder, each pinned source, the Dawn and vcpkg prefixes)
#    to a fixed name with -ffile-prefix-map, so __FILE__ (asserts) holds no host path;
#  - passes the source file relative to the longest root holding it, with -working-directory set to
#    that root: the MS ABI names an anonymous namespace after a hash of the main file's name as given
#    (?A0x<hash>), and the module's symbol table, which the state hash reads, holds those names;
#  - sets SOURCE_DATE_EPOCH=0, so __DATE__ and __TIME__ are fixed.
# /Brepro gives objects no time stamp and the image a time stamp that is a hash of its contents.
#
# Linux keeps its own track (D-2): there the anonymous-namespace names hold no path hash, but __FILE__
# and the ELF file symbols still do. Open for that track.

set_property(GLOBAL PROPERTY MPT_REPRO_ROOTS "")
set_property(GLOBAL PROPERTY MPT_REPRO_PREFIX_HEADERS "")

# Registers a folder whose paths must not reach the module, under a fixed name. A folder given in
# another spelling than its long name (an 8.3 short name such as C:/PROGRA~1, a "..", a link) is
# registered under both, so a path in either spelling is mapped to the same name.
function(mpt_repro_root name path)
  if(path STREQUAL "")
    return()
  endif()
  # As given (get_filename_component would already expand a short name), without "." and "..".
  set(_abs "${path}")
  cmake_path(ABSOLUTE_PATH _abs BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
  string(REPLACE "\\" "/" _abs "${_abs}")
  string(REGEX REPLACE "/+$" "" _abs "${_abs}")
  set_property(GLOBAL APPEND PROPERTY MPT_REPRO_ROOTS "${name}=${_abs}")
  if(EXISTS "${_abs}")
    file(REAL_PATH "${_abs}" _long)
    string(REPLACE "\\" "/" _long "${_long}")
    string(REGEX REPLACE "/+$" "" _long "${_long}")
    string(TOLOWER "${_abs}" _a)
    string(TOLOWER "${_long}" _l)
    if(NOT _a STREQUAL _l)
      set_property(GLOBAL APPEND PROPERTY MPT_REPRO_ROOTS "${name}.long=${_long}")
    endif()
  endif()
endfunction()

# The headers a compile may read below a prefix root (CMAKE_PREFIX_PATH, registered as prefix<i>):
# regular expressions for the path below its include/ folder. Every compile's dependency file is checked
# against them, so a header from a port whose content is not in the build ID fails the build.
function(mpt_repro_prefix_headers)
  set_property(GLOBAL PROPERTY MPT_REPRO_PREFIX_HEADERS "${ARGN}")
endfunction()

# Turns the launcher on for every target created after this call (module builds only).
macro(mpt_repro_enable)
  if(CMAKE_C_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC" AND CMAKE_C_COMPILER_ID STREQUAL "Clang")
    set(MPT_REPRO_ACTIVE ON)
    set(_mpt_repro_launcher "${CMAKE_COMMAND}" "-DMPT_REPRO_ROOTS=${CMAKE_BINARY_DIR}/mpt_repro_roots.cmake"
                            -P "${CMAKE_CURRENT_LIST_DIR}/cmake/mpt_repro_cc.cmake" --)
    set(CMAKE_C_COMPILER_LAUNCHER ${_mpt_repro_launcher})
    set(CMAKE_CXX_COMPILER_LAUNCHER ${_mpt_repro_launcher})
    add_compile_options(/Brepro)
    add_link_options(/Brepro)
    mpt_repro_root(build "${CMAKE_BINARY_DIR}")
    get_filename_component(_mpt_repro_repo "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
    mpt_repro_root(mpt "${_mpt_repro_repo}")
    mpt_repro_root(core_include "${MPT_CORE_INCLUDE_DIR}")
    set(_mpt_repro_i 0)
    foreach(_p IN LISTS CMAKE_PREFIX_PATH)
      mpt_repro_root("prefix${_mpt_repro_i}" "${_p}")
      math(EXPR _mpt_repro_i "${_mpt_repro_i} + 1")
    endforeach()
  else()
    set(MPT_REPRO_ACTIVE OFF)
  endif()
endmacro()

# The targets of a directory and of every directory below it.
function(_mpt_repro_targets dir out_var)
  get_property(_t DIRECTORY "${dir}" PROPERTY BUILDSYSTEM_TARGETS)
  get_property(_subs DIRECTORY "${dir}" PROPERTY SUBDIRECTORIES)
  foreach(_s IN LISTS _subs)
    _mpt_repro_targets("${_s}" _st)
    list(APPEND _t ${_st})
  endforeach()
  set(${out_var} ${_t} PARENT_SCOPE)
endfunction()

# Writes the roots for the launcher; call after every root is registered. Every compiling target then
# gets the launcher with a tag: a content hash of mpt_repro_cc.cmake and of the root names. Ninja does
# not know that the launcher's script or the roots file feed each compile, so a changed launcher or a
# renamed, added or dropped root changes every compile command and rebuilds every object. The tag
# holds no path, and only Ninja's command lines carry it: nothing of it reaches an object or the id.
function(mpt_repro_write_roots)
  if(NOT MPT_REPRO_ACTIVE)
    return()
  endif()
  get_property(_roots GLOBAL PROPERTY MPT_REPRO_ROOTS)
  set(_names "")
  set(_text "# Written by runtimes/gc_wii/cmake/MptReproducible.cmake; read by mpt_repro_cc.cmake.\n")
  foreach(_r IN LISTS _roots)
    string(FIND "${_r}" "=" _eq)
    string(SUBSTRING "${_r}" 0 ${_eq} _name)
    math(EXPR _from "${_eq} + 1")
    string(SUBSTRING "${_r}" ${_from} -1 _path)
    if(_path MATCHES "[;=]")
      message(FATAL_ERROR "runtimes/gc_wii: a reproducible build needs a path without ';' or '=' (${_name}: ${_path})")
    endif()
    if(_name IN_LIST _names)
      message(FATAL_ERROR "runtimes/gc_wii: reproducible-build root ${_name} registered twice")
    endif()
    list(APPEND _names "${_name}")
    string(APPEND _text "set(MPT_REPRO_ROOT_${_name} \"${_path}\")\n")
  endforeach()
  string(APPEND _text "set(MPT_REPRO_ROOT_NAMES \"${_names}\")\n")
  get_property(_hdrs GLOBAL PROPERTY MPT_REPRO_PREFIX_HEADERS)
  string(REPLACE "\\" "\\\\" _hdrs "${_hdrs}")
  string(APPEND _text "set(MPT_REPRO_PREFIX_HEADERS \"${_hdrs}\")\n")
  file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/mpt_repro_roots.cmake" CONTENT "${_text}" @ONLY)

  set(_script "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/mpt_repro_cc.cmake")
  file(SHA256 "${_script}" _script_hash)
  list(SORT _names)
  string(SHA256 _tag "${_script_hash}\n${_names}")
  string(SUBSTRING "${_tag}" 0 16 _tag)
  set(_launcher "${CMAKE_COMMAND}" "-DMPT_REPRO_ROOTS=${CMAKE_BINARY_DIR}/mpt_repro_roots.cmake"
                "-DMPT_REPRO_TAG=${_tag}" -P "${_script}" --)
  _mpt_repro_targets("${CMAKE_SOURCE_DIR}" _targets)
  foreach(_t IN LISTS _targets)
    get_target_property(_type ${_t} TYPE)
    if(_type MATCHES "^(STATIC_LIBRARY|SHARED_LIBRARY|MODULE_LIBRARY|OBJECT_LIBRARY|EXECUTABLE)$")
      set_target_properties(${_t} PROPERTIES C_COMPILER_LAUNCHER "${_launcher}" CXX_COMPILER_LAUNCHER "${_launcher}")
    endif()
  endforeach()
  set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_script}")
endfunction()
