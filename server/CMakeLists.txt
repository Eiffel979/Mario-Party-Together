# server/: the room-listing service (owner: netplay, ADR 0015 §5). The Cloudflare Worker that
# players use is in worker/ and is not built by CMake.
#
# mpt_room_service  every rule of API v1, without sockets, clock or random source.
# The word filter's data is embedded from data/name_filter.json, the file the Worker imports.
set(MPT_NAME_FILTER_JSON "${CMAKE_CURRENT_SOURCE_DIR}/data/name_filter.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${MPT_NAME_FILTER_JSON}")
file(READ "${MPT_NAME_FILTER_JSON}" _hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _bytes "${_hex}")
string(REGEX REPLACE "((0x[0-9a-f][0-9a-f],){24})" "\\1\n" _bytes "${_bytes}")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/gen/name_filter_json.h"
     CONTENT "// Generated from server/data/name_filter.json. Do not edit.\n#pragma once\n\ninline constexpr unsigned char kNameFilterJson[] = {\n@_bytes@\n};\n"
     @ONLY)

find_package(unofficial-sodium CONFIG REQUIRED)
add_library(mpt_room_service
  src/clients.cpp
  src/json_in.cpp
  src/names.cpp
  src/random.cpp
  src/rate_limiter.cpp
  src/room_service.cpp
)
add_library(mpt::room_service ALIAS mpt_room_service)
target_include_directories(mpt_room_service PUBLIC include PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/gen")
# net_transport for candidates only (IP literals and the 4-per-side list).
target_link_libraries(mpt_room_service PUBLIC mpt::net_transport nlohmann_json::nlohmann_json
                                       PRIVATE unofficial-sodium::sodium)
mpt_set_warnings(mpt_room_service)

# mpt_room_http  the thin HTTP front on cpp-httplib (MIT, ADR 0012).
find_package(httplib CONFIG REQUIRED)
add_library(mpt_room_http src/http_front.cpp)
target_link_libraries(mpt_room_http PUBLIC mpt::room_service PRIVATE httplib::httplib)
mpt_set_warnings(mpt_room_http)

add_executable(mpt_room_server src/main.cpp)
target_link_libraries(mpt_room_server PRIVATE mpt_room_http)
mpt_set_warnings(mpt_room_server)

if(MPT_BUILD_TESTS)
  find_package(doctest CONFIG REQUIRED)
  enable_testing()

  add_executable(mpt_room_service_tests
    tests/main.cpp
    tests/test_clients.cpp
    tests/test_http_front.cpp
    tests/test_names.cpp
    tests/test_requests.cpp
    tests/test_room_service.cpp
  )
  target_link_libraries(mpt_room_service_tests PRIVATE mpt_room_http doctest::doctest httplib::httplib)
  mpt_set_warnings(mpt_room_service_tests)
  add_test(NAME room_service COMMAND mpt_room_service_tests)

  # The app's client in net/ against this server.
  add_executable(mpt_room_client_tests tests/main.cpp tests/test_client.cpp)
  target_link_libraries(mpt_room_client_tests PRIVATE mpt_room_http mpt::net_rooms doctest::doctest httplib::httplib)
  mpt_set_warnings(mpt_room_client_tests)
  add_test(NAME room_service_client COMMAND mpt_room_client_tests)

  # The server the HTTP conformance suite runs against.
  add_executable(mpt_room_test_server tests/test_server.cpp)
  target_link_libraries(mpt_room_test_server PRIVATE mpt_room_http)
  mpt_set_warnings(mpt_room_test_server)
  find_program(MPT_NODE node DOC "Node 22 or newer, for the room service's HTTP conformance suite")
  if(MPT_NODE)
    # It uses Node's standard library only. Left out without Node; the Worker's CI job runs the
    # same suite against the Worker.
    add_test(NAME room_service_conformance
             COMMAND ${CMAKE_COMMAND} -E env "MPT_ROOMS_SERVER=$<TARGET_FILE:mpt_room_test_server>"
                     "${MPT_NODE}" --test "${CMAKE_CURRENT_SOURCE_DIR}/tests/conformance/api.test.mjs")
    set_tests_properties(room_service_conformance PROPERTIES TIMEOUT 300)
    # Both servers side by side. Only where the Worker's development packages are installed
    # (`npm ci --ignore-scripts` in server/worker, then configure again).
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/worker/node_modules/miniflare/package.json")
      add_test(NAME room_service_differential
               COMMAND ${CMAKE_COMMAND} -E env "MPT_ROOMS_SERVER=$<TARGET_FILE:mpt_room_test_server>"
                       "${MPT_NODE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/conformance/differential.mjs")
      set_tests_properties(room_service_differential PROPERTIES TIMEOUT 600)
    endif()
  endif()

  # Request handling replayed over seeded mutations: runs everywhere as a plain test. qa runs the
  # libFuzzer build in CI (P2-73).
  add_executable(mpt_room_fuzz_replay fuzz/fuzz_requests.cpp fuzz/replay_main.cpp)
  target_link_libraries(mpt_room_fuzz_replay PRIVATE mpt::room_service mpt::net_sim)
  target_include_directories(mpt_room_fuzz_replay PRIVATE tests)
  mpt_set_warnings(mpt_room_fuzz_replay)
  add_test(NAME room_service_fuzz_replay
           COMMAND mpt_room_fuzz_replay --iterations $<IF:$<CONFIG:Debug>,20000,200000>
                   ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/regressions)
  set_tests_properties(room_service_fuzz_replay PROPERTIES TIMEOUT 600)
endif()

# libFuzzer build (clang only), as net/'s:
#   cmake -DMPT_SERVER_LIBFUZZER=ON -DCMAKE_CXX_COMPILER=clang++ ...
#   ./mpt_room_fuzz_requests -max_total_time=60 corpus_dir
option(MPT_SERVER_LIBFUZZER "Build the room service's request handling as a libFuzzer target (clang)" OFF)
if(MPT_SERVER_LIBFUZZER)
  add_executable(mpt_room_fuzz_requests fuzz/fuzz_requests.cpp)
  target_link_libraries(mpt_room_fuzz_requests PRIVATE mpt::room_service)
  target_include_directories(mpt_room_fuzz_requests PRIVATE tests)
  target_compile_options(mpt_room_fuzz_requests PRIVATE -fsanitize=fuzzer,address,undefined)
  target_link_options(mpt_room_fuzz_requests PRIVATE -fsanitize=fuzzer,address,undefined)
  mpt_set_warnings(mpt_room_fuzz_requests)
endif()
