# SPDX-License-Identifier: AGPL-3.0-only

include(common/test_cases.cmake)
include(quarantine.cmake)

add_subdirectory(common)

add_subdirectory(core)
add_subdirectory(platform)
add_subdirectory(crypto)
add_subdirectory(format)
add_subdirectory(storage)
add_subdirectory(config)
add_subdirectory(consensus)
add_subdirectory(txn)
add_subdirectory(net)
add_subdirectory(abi)
add_subdirectory(server)
add_subdirectory(client)
add_subdirectory(ext_protobuf)
add_subdirectory(tools)

if(RR_BENCH)
  add_subdirectory(bench)
endif()

foreach(check no_raw_alloc layering private_headers raft_include layout host_limit node_uri
    license_map server_clock_use client_globals cli_parser package)
  add_test(NAME ${check}
    COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${PROJECT_SOURCE_DIR}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/checks/check_${check}.cmake)
endforeach()

rr_apply_quarantine()
rr_check_quarantine()
