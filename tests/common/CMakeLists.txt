# SPDX-License-Identifier: AGPL-3.0-only

add_library(rr_testcommon STATIC testcase.c teststate.c)
target_include_directories(rr_testcommon PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rr_testcommon PUBLIC rr_platform rr_abi)
