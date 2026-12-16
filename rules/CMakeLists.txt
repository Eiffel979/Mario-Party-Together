# rules/: ruleset schema v1, validator, resolver, canonical hash and built-in presets (P2-40, P2-41).
# Owner: rules-engine. Links core only (never an adapter or runtime), so the shell, the UI and
# netplay can all use it without a game module.

# Data files compiled into the library, relative to this directory. A new preset or title-rules
# file must be listed here (the unit tests check that every file in presets/ and titles/ is).
set(MPT_RULES_DATA
  schema/ruleset.v1.schema.json
  titles/mp4.json
  presets/mp4_couch_keys_cup.json
  presets/mp4_only.json
  presets/mp4_quick_spin.json
  presets/mp4_star_market.json
)
set(_mpt_rules_data_paths "")
foreach(_f IN LISTS MPT_RULES_DATA)
  list(APPEND _mpt_rules_data_paths "${CMAKE_CURRENT_SOURCE_DIR}/${_f}")
endforeach()
string(REPLACE ";" "|" _mpt_rules_data_arg "${MPT_RULES_DATA}")
set(_mpt_rules_embedded "${CMAKE_CURRENT_BINARY_DIR}/embedded_files.cpp")
add_custom_command(
  OUTPUT "${_mpt_rules_embedded}"
  COMMAND ${CMAKE_COMMAND} "-DOUTPUT=${_mpt_rules_embedded}" "-DBASE=${CMAKE_CURRENT_SOURCE_DIR}"
          "-DFILES=${_mpt_rules_data_arg}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_files.cmake"
  DEPENDS ${_mpt_rules_data_paths} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_files.cmake"
  COMMENT "Embedding rules/ data files"
  VERBATIM)

add_library(mpt_rules STATIC
  include/mpt/rules/canonical.h
  include/mpt/rules/diagnostic.h
  include/mpt/rules/presets.h
  include/mpt/rules/resolve.h
  include/mpt/rules/ruleset.h
  include/mpt/rules/title_rules.h
  src/canonical.cpp
  src/canonical_io.h
  src/embedded.h
  src/presets.cpp
  src/resolve.cpp
  src/ruleset.cpp
  src/title_rules.cpp
  "${_mpt_rules_embedded}"
)
add_library(mpt::rules ALIAS mpt_rules)
target_include_directories(mpt_rules PUBLIC include PRIVATE src)
target_link_libraries(mpt_rules
  PUBLIC mpt::core
  PRIVATE nlohmann_json::nlohmann_json nlohmann_json_schema_validator::validator)
mpt_set_warnings(mpt_rules)

if(MPT_BUILD_TESTS)
  enable_testing()
  find_package(doctest CONFIG REQUIRED)
  add_executable(mpt_rules_tests
    tests/main.cpp
    tests/test_canonical.cpp
    tests/test_canonical_io.cpp
    tests/test_presets.cpp
    tests/test_resolve.cpp
    tests/test_schema.cpp
    tests/test_title_rules.cpp
  )
  target_link_libraries(mpt_rules_tests PRIVATE mpt::rules doctest::doctest)
  # canonical_io.h is internal to the codec; its tests read it directly.
  target_include_directories(mpt_rules_tests PRIVATE src)
  target_compile_definitions(mpt_rules_tests PRIVATE
    MPT_RULES_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    "MPT_RULES_DATA=\"${_mpt_rules_data_arg}\"")
  # The built-in MP4 title rules against the adapter's own catalog, when the adapter is built.
  if(TARGET mpt::mp4_adapter)
    target_sources(mpt_rules_tests PRIVATE tests/test_mp4_catalog.cpp)
    target_link_libraries(mpt_rules_tests PRIVATE mpt::mp4_adapter)
  endif()
  mpt_set_warnings(mpt_rules_tests)
  add_test(NAME rules COMMAND mpt_rules_tests)
endif()
