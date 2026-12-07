# SPDX-License-Identifier: AGPL-3.0-only

add_executable(test_ratchetize_load test_ratchetize_load.c)
target_link_libraries(test_ratchetize_load PRIVATE rr_abi)

add_test(NAME ratchetize
	COMMAND ${CMAKE_COMMAND}
		-DSRC_DIR=${PROJECT_SOURCE_DIR}
		-DBUILD_DIR=${PROJECT_BINARY_DIR}
		-DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/work
		-DC_COMPILER=${CMAKE_C_COMPILER}
		-DOSX_SYSROOT=${CMAKE_OSX_SYSROOT}
		-DLOADER=$<TARGET_FILE:test_ratchetize_load>
		-DRRD=$<TARGET_FILE:rrd>
		-DSYSCONFDIR=${RR_INSTALL_SYSCONFDIR}
		-DCONF_EXAMPLE=${PROJECT_BINARY_DIR}/conf/rr.conf.example
		-P ${CMAKE_CURRENT_SOURCE_DIR}/test_ratchetize.cmake)
add_dependencies(test_ratchetize_load rrd)

find_program(RR_TEST_BASH bash)
find_program(RR_TEST_OPENSSL openssl)

if(RR_TEST_BASH AND RR_TEST_OPENSSL)
	add_test(NAME rr_certgen
		COMMAND ${RR_TEST_BASH} ${PROJECT_SOURCE_DIR}/tools/test_rr_certgen.sh
			${PROJECT_BINARY_DIR}/tools/rr_certgen ${CMAKE_CURRENT_BINARY_DIR}/testdata/certgen
			$<TARGET_FILE:rr_topic>)
endif()

add_executable(fake_rrd fake_rrd.c)
target_link_libraries(fake_rrd PRIVATE rr_flags)
set_target_properties(fake_rrd PROPERTIES OUTPUT_NAME rrd
	RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/fake)

if(RR_TEST_BASH)
	add_test(NAME rr_ctl
		COMMAND ${RR_TEST_BASH} ${PROJECT_SOURCE_DIR}/tools/test_rr_ctl.sh
			${PROJECT_BINARY_DIR}/tools/rr_ctl $<TARGET_FILE:fake_rrd>
			${CMAKE_CURRENT_BINARY_DIR}/testdata/ctl)
	set_tests_properties(rr_ctl PROPERTIES TIMEOUT 120)
endif()

rr_apply_quarantine()
