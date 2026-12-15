# net/: online play (owner: netplay, ADR 0015).
#
# mpt_net_sim  deterministic network simulator (ADR 0015 §8, P2-32): virtual time, seeded
#              per-link PRNG, no sockets, no wall clock, no threads. Plain C++20, no
#              dependencies, so every netplay test in public CI can run on it.

add_library(mpt_net_sim
  src/sim/network_sim.cpp
)
add_library(mpt::net_sim ALIAS mpt_net_sim)
target_include_directories(mpt_net_sim PUBLIC include)
mpt_set_warnings(mpt_net_sim)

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
endif()
