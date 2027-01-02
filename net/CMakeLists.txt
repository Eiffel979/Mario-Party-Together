# net/: online play (owner: netplay, ADR 0015).
#
# mpt_net_sim   deterministic network simulator (ADR 0015 §8, P2-32): virtual time, seeded
#               per-link PRNG, no sockets, no wall clock, no threads. Plain C++20, no
#               dependencies, so every netplay test in public CI can run on it.

add_library(mpt_net_sim
  src/sim/network_sim.cpp
)
add_library(mpt::net_sim ALIAS mpt_net_sim)
target_include_directories(mpt_net_sim PUBLIC include)
mpt_set_warnings(mpt_net_sim)

# mpt_net_wire  netplay wire format (ADR 0015 §2): outer datagram framing, the inner message
#               stream, fragment reassembly and the replay window. No crypto, no sockets: every
#               parser takes a bounded span and never trusts it (§2.4).
add_library(mpt_net_wire
  src/wire/messages.cpp
  src/wire/packet.cpp
  src/wire/stun.cpp
)
add_library(mpt::net_wire ALIAS mpt_net_wire)
target_include_directories(mpt_net_wire PUBLIC include)
mpt_set_warnings(mpt_net_wire)

# mpt_net_crypto  Noise NK handshake and packet encryption on libsodium (ADR 0015 §1.2).
find_package(unofficial-sodium CONFIG REQUIRED)
add_library(mpt_net_crypto
  src/crypto/noise.cpp
)
add_library(mpt::net_crypto ALIAS mpt_net_crypto)
target_include_directories(mpt_net_crypto PUBLIC include)
target_link_libraries(mpt_net_crypto PRIVATE unofficial-sodium::sodium)
mpt_set_warnings(mpt_net_crypto)

# mpt_net_transport  the handshake on the wire (cookies, half-open table) and the encrypted
#                    data channel (ADR 0015 §1.2, §2.1).
add_library(mpt_net_transport
  src/handshake.cpp
  src/reliable.cpp
  src/socket.cpp
  src/endpoint.cpp
  src/rate_limit.cpp
  src/stun_client.cpp
  src/candidates.cpp
  src/direct_invite.cpp
  src/lan_addresses.cpp
  src/text.cpp
  src/resolver.cpp
  src/upnp.cpp
  src/upnp_miniupnpc.cpp
)
add_library(mpt::net_transport ALIAS mpt_net_transport)
target_include_directories(mpt_net_transport PUBLIC include)
find_package(Threads REQUIRED)  # the resolver's worker thread
target_link_libraries(mpt_net_transport PUBLIC mpt::net_wire mpt::net_crypto mpt::net_sim PRIVATE Threads::Threads)
find_package(miniupnpc CONFIG REQUIRED)  # UPnP-IGD (ADR 0012), used by upnp_miniupnpc.cpp only
target_link_libraries(mpt_net_transport PRIVATE miniupnpc::miniupnpc)
if(WIN32)
  target_link_libraries(mpt_net_transport PRIVATE ws2_32 iphlpapi)
endif()
mpt_set_warnings(mpt_net_transport)

# mpt_net_lockstep  input exchange, confirmation, checkpoints and delay changes over the
#                   transport, driving a Session or a bare runtime (ADR 0015 §3.3-3.5, P2-33).
add_library(mpt_net_lockstep
  src/lockstep/core.cpp
  src/lockstep/input_sender.cpp
  src/lockstep/messages.cpp
  src/lockstep/session.cpp
  src/lockstep/transfer.cpp
  src/lockstep/zstd_compressor.cpp
)
add_library(mpt::net_lockstep ALIAS mpt_net_lockstep)
target_include_directories(mpt_net_lockstep PUBLIC include)
# zstd compresses recovery transfers (ADR 0014 rule 10; BSD-3-Clause, ADR 0012).
find_package(zstd CONFIG REQUIRED)
target_link_libraries(mpt_net_lockstep PUBLIC mpt::net_transport mpt::core PRIVATE zstd::libzstd)
mpt_set_warnings(mpt_net_lockstep)

# mpt_net_lobby  the handshake and lobby messages and the host's join checks (ADR 0015 §3.1-3.2,
#                P2-34).
add_library(mpt_net_lobby
  src/lobby/auto_delay.cpp
  src/lobby/lobby.cpp
  src/lobby/local_secret.cpp
  src/lobby/messages.cpp
  src/lobby/session_gate.cpp
)
add_library(mpt::net_lobby ALIAS mpt_net_lobby)
target_include_directories(mpt_net_lobby PUBLIC include)
target_link_libraries(mpt_net_lobby PUBLIC mpt::net_lockstep mpt::core)
mpt_set_warnings(mpt_net_lobby)

# mpt_net_rooms  the app's client of the room-listing service (ADR 0015 §5, P2-36). HTTPS through
#                WinHTTP on Windows (R15-3); none elsewhere until the Linux track adds libcurl.
add_library(mpt_net_rooms
  src/rooms/api_call.cpp
  src/rooms/http_client.cpp
  src/rooms/room_client.cpp
)
add_library(mpt::net_rooms ALIAS mpt_net_rooms)
target_include_directories(mpt_net_rooms PUBLIC include PRIVATE src/rooms)
target_link_libraries(mpt_net_rooms PUBLIC mpt::net_transport
                      PRIVATE nlohmann_json::nlohmann_json unofficial-sodium::sodium)
if(WIN32)
  target_sources(mpt_net_rooms PRIVATE src/rooms/http_client_winhttp.cpp)
  target_link_libraries(mpt_net_rooms PRIVATE winhttp)
endif()
mpt_set_warnings(mpt_net_rooms)

if(MPT_BUILD_TESTS)
  find_package(doctest CONFIG REQUIRED)
  enable_testing()

  add_executable(mpt_net_sim_tests
    tests/main.cpp
    tests/test_sim_rng.cpp
    tests/test_network_sim.cpp
  )
  target_link_libraries(mpt_net_sim_tests PRIVATE mpt::net_sim doctest::doctest)
  mpt_set_warnings(mpt_net_sim_tests)
  add_test(NAME net_sim_selftest COMMAND mpt_net_sim_tests)

  add_executable(mpt_net_wire_tests
    tests/main.cpp
    tests/test_wire_packet.cpp
    tests/test_wire_messages.cpp
    tests/test_stun_codec.cpp
  )
  target_link_libraries(mpt_net_wire_tests PRIVATE mpt::net_wire doctest::doctest)
  mpt_set_warnings(mpt_net_wire_tests)
  add_test(NAME net_wire COMMAND mpt_net_wire_tests)

  add_executable(mpt_net_crypto_tests
    tests/main.cpp
    tests/test_noise.cpp
  )
  target_link_libraries(mpt_net_crypto_tests PRIVATE mpt::net_crypto doctest::doctest nlohmann_json::nlohmann_json)
  target_compile_definitions(mpt_net_crypto_tests PRIVATE MPT_NET_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
  mpt_set_warnings(mpt_net_crypto_tests)
  add_test(NAME net_crypto COMMAND mpt_net_crypto_tests)

  add_executable(mpt_net_transport_tests
    tests/main.cpp
    tests/test_handshake.cpp
    tests/test_reliable.cpp
    tests/test_endpoint.cpp
    tests/test_rate_limit.cpp
    tests/test_stun_client.cpp
    tests/test_candidates.cpp
    tests/test_direct_invite.cpp
    tests/test_lan_addresses.cpp
    tests/test_resolver.cpp
    tests/test_upnp.cpp
  )
  target_link_libraries(mpt_net_transport_tests PRIVATE mpt::net_transport mpt::net_sim doctest::doctest)
  mpt_set_warnings(mpt_net_transport_tests)
  add_test(NAME net_transport COMMAND mpt_net_transport_tests)

  add_executable(mpt_net_lockstep_tests
    tests/main.cpp
    tests/test_lockstep.cpp
    tests/test_lockstep_pacing.cpp
    tests/test_lockstep_sim.cpp
    tests/test_recovery_model.cpp
    tests/test_transfer.cpp
    tests/test_zstd.cpp
  )
  # FakeRuntime is qa's test runtime (tests/support), used read-only.
  target_include_directories(mpt_net_lockstep_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/support)
  # zstd.h directly too, to build frames the backend must refuse.
  target_link_libraries(mpt_net_lockstep_tests PRIVATE mpt::net_lockstep zstd::libzstd doctest::doctest)
  mpt_set_warnings(mpt_net_lockstep_tests)
  add_test(NAME net_lockstep COMMAND mpt_net_lockstep_tests --test-case-exclude=net_sim_fake*,recovery_model*)
  add_test(NAME net_sim_fake_lockstep COMMAND mpt_net_lockstep_tests --test-case=net_sim_fake*
           "--test-case-exclude=net_sim_fake pacing*")
  # PCs whose clocks are not in line (#195): a minute or two in Debug, so on its own.
  add_test(NAME net_sim_fake_pacing COMMAND mpt_net_lockstep_tests "--test-case=net_sim_fake pacing*")
  # qa's randomized recovery model (#167): fixed seeds, about a minute in Debug.
  add_test(NAME net_sim_fake_recovery_model COMMAND mpt_net_lockstep_tests --test-case=recovery_model*)

  add_executable(mpt_net_lobby_tests
    tests/main.cpp
    tests/test_auto_delay.cpp
    tests/test_lobby_messages.cpp
    tests/test_lobby.cpp
    tests/test_lobby_session.cpp
    tests/test_local_secret.cpp
    tests/test_session_gate.cpp
  )
  # FakeRuntime is qa's test runtime (tests/support), used read-only.
  target_include_directories(mpt_net_lobby_tests PRIVATE ${PROJECT_SOURCE_DIR}/tests/support)
  target_link_libraries(mpt_net_lobby_tests PRIVATE mpt::net_lobby mpt::net_sim doctest::doctest)
  mpt_set_warnings(mpt_net_lobby_tests)
  add_test(NAME net_lobby COMMAND mpt_net_lobby_tests --test-case-exclude=net_sim_fake*)
  add_test(NAME net_sim_fake_lobby COMMAND mpt_net_lobby_tests --test-case=net_sim_fake*
           --test-case-exclude=net_sim_fake_lobby_b1*,net_sim_fake_lobby_b2*)
  # B1 (#182): lobby-to-lockstep handover over many rooms, one profile per test so they run side by side.
  foreach(profile o2 o6 bad)
    add_test(NAME net_sim_fake_lobby_b1_${profile}
             COMMAND mpt_net_lobby_tests "--test-case=net_sim_fake_lobby_b1 ${profile}:*")
  endforeach()
  # B2 (#182): 60 s floods at 8, 32 and 128 calls a tick, a member's and the host's.
  foreach(who member host)
    add_test(NAME net_sim_fake_lobby_b2_${who} COMMAND mpt_net_lobby_tests "--test-case=net_sim_fake_lobby_b2 ${who}:*")
  endforeach()

  add_executable(mpt_net_rooms_tests
    tests/main.cpp
    tests/test_room_client.cpp
  )
  target_link_libraries(mpt_net_rooms_tests PRIVATE mpt::net_rooms doctest::doctest nlohmann_json::nlohmann_json)
  mpt_set_warnings(mpt_net_rooms_tests)
  add_test(NAME net_rooms COMMAND mpt_net_rooms_tests)

  # The wire fuzz target replayed over seeded mutations: runs everywhere as a plain test. qa
  # runs the libFuzzer build in CI (P2-73).
  add_executable(mpt_net_fuzz_replay
    fuzz/fuzz_wire.cpp
    fuzz/replay_main.cpp
  )
  target_link_libraries(mpt_net_fuzz_replay PRIVATE mpt::net_lobby mpt::net_sim)
  mpt_set_warnings(mpt_net_fuzz_replay)
  # fuzz/regressions holds inputs that once failed a check, replayed before the mutations.
  # 200,000 mutations in CI (RelWithDebInfo); 50,000 in Debug builds, where one pass would run past
  # the timeout on a loaded machine.
  add_test(NAME net_fuzz_wire_replay
           COMMAND mpt_net_fuzz_replay --iterations $<IF:$<CONFIG:Debug>,50000,200000>
                   ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/regressions)
  set_tests_properties(net_fuzz_wire_replay PROPERTIES TIMEOUT 600)
endif()

# libFuzzer build of the wire fuzz target (clang only):
#   cmake -DMPT_NET_LIBFUZZER=ON -DCMAKE_CXX_COMPILER=clang++ ...
#   ./mpt_net_fuzz_wire -max_total_time=60 corpus_dir
option(MPT_NET_LIBFUZZER "Build the netplay wire parser as a libFuzzer target (clang)" OFF)
if(MPT_NET_LIBFUZZER)
  add_executable(mpt_net_fuzz_wire fuzz/fuzz_wire.cpp)
  target_link_libraries(mpt_net_fuzz_wire PRIVATE mpt::net_lobby)
  target_compile_options(mpt_net_fuzz_wire PRIVATE -fsanitize=fuzzer,address,undefined)
  target_link_options(mpt_net_fuzz_wire PRIVATE -fsanitize=fuzzer,address,undefined)
  mpt_set_warnings(mpt_net_fuzz_wire)
endif()
