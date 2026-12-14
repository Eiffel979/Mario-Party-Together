add_library(mpt_asset_import
  src/build.cpp
  src/byte_source.cpp
  src/dump_format.cpp
  src/fs_retry.cpp
  src/gc_disc.cpp
  src/gclient_deps.cpp
  src/git_tree.cpp
  src/handshake_identity.cpp
  src/importer.cpp
  src/known_dumps.cpp
  src/process.cpp
  src/sha1.cpp
  src/source_lock.cpp
  src/sources.cpp
  src/toolchain_pin.cpp
)
add_library(mpt::asset_import ALIAS mpt_asset_import)
target_include_directories(mpt_asset_import PUBLIC include)
target_link_libraries(mpt_asset_import
  PUBLIC mpt::core
  PRIVATE nlohmann_json::nlohmann_json)
mpt_set_warnings(mpt_asset_import)

# known_dumps.json ships next to the executable (hashes and metadata only).
set(MPT_KNOWN_DUMPS_JSON "${CMAKE_CURRENT_SOURCE_DIR}/known_dumps.json" CACHE INTERNAL "")

# asset-import's own unit tests (synthetic data only, never a real dump).
if(MPT_BUILD_TESTS)
  enable_testing()  # the root enables testing after its subdirectories; register ours too
  find_package(doctest CONFIG REQUIRED)
  add_executable(mpt_asset_import_tests
    tests/main.cpp
    tests/test_handshake_identity.cpp
    tests/test_toolchain_pin.cpp)
  target_link_libraries(mpt_asset_import_tests PRIVATE mpt::asset_import doctest::doctest)
  target_compile_definitions(mpt_asset_import_tests PRIVATE
    MPT_ASSET_IMPORT_TEST_TMP="${CMAKE_CURRENT_BINARY_DIR}/test_tmp")
  mpt_set_warnings(mpt_asset_import_tests)
  add_test(NAME asset_import_unit COMMAND mpt_asset_import_tests)
endif()
