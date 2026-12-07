# SPDX-License-Identifier: AGPL-3.0-only

add_library(rr_testcommon STATIC testcase.c testport.c teststate.c testtime.c)
target_include_directories(rr_testcommon PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rr_testcommon PUBLIC rr_platform rr_abi)

add_executable(test_testport test_testport.c)
target_link_libraries(test_testport PRIVATE rr_testcommon)
add_test(NAME testport COMMAND test_testport)

rr_apply_quarantine()
