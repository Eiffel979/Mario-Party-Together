# asset-import's MP4 build recipe (host side; built with the tree's compiler, see recipe.h).
add_library(mpt_mp4_recipe STATIC src/recipe.cpp include/mpt/mp4/recipe.h)
add_library(mpt::mp4_recipe ALIAS mpt_mp4_recipe)
target_include_directories(mpt_mp4_recipe PUBLIC include)
target_link_libraries(mpt_mp4_recipe PUBLIC mpt::asset_import)
mpt_set_warnings(mpt_mp4_recipe)

if(MPT_BUILD_TESTS)
  find_package(doctest CONFIG REQUIRED)
  add_executable(mpt_mp4_recipe_tests tests/test_recipe.cpp)
  target_link_libraries(mpt_mp4_recipe_tests PRIVATE mpt::mp4_recipe doctest::doctest)
  target_compile_definitions(mpt_mp4_recipe_tests PRIVATE
    MPT_GC_WII_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../.."
    MPT_RECIPE_TEST_TMP="${CMAKE_CURRENT_BINARY_DIR}/test_tmp")
  mpt_set_warnings(mpt_mp4_recipe_tests)
  add_test(NAME mp4_recipe COMMAND mpt_mp4_recipe_tests)
  # The build ID changes with each group of its inputs (ADR 0009 amendment after P1-16, point 3).
  add_test(NAME mp4_build_id_groups
    COMMAND "${CMAKE_COMMAND}" "-DGC_WII_DIR=${CMAKE_CURRENT_SOURCE_DIR}/../.."
            "-DCORE_INCLUDE_DIR=${MPT_CORE_INCLUDE_DIR}" "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/build_id_test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/build_id_test.cmake")
  add_test(NAME mp4_abseil_pin
    COMMAND "${CMAKE_COMMAND}" "-DGC_WII_DIR=${CMAKE_CURRENT_SOURCE_DIR}/../.."
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/abseil_pin_test.cmake")
  add_test(NAME mp4_module_link_check
    COMMAND "${CMAKE_COMMAND}" "-DCHECK=${CMAKE_CURRENT_SOURCE_DIR}/../tools/check_module_link.cmake"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/module_link_test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/module_link_test.cmake")
  add_test(NAME mp4_compare_module_dirs
    COMMAND "${CMAKE_COMMAND}" "-DCOMPARE=${CMAKE_CURRENT_SOURCE_DIR}/../tools/compare_module_dirs.cmake"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/compare_module_dirs_test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/compare_module_dirs_test.cmake")
  # The reproducible-build compiler launcher (P2-13): prefix maps, deepest root, exit code, dependency file.
  add_test(NAME mp4_repro_launcher
    COMMAND "${CMAKE_COMMAND}" "-DLAUNCHER=${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/mpt_repro_cc.cmake"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/mpt_repro_cc_test"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/mpt_repro_cc_test.cmake")
endif()
