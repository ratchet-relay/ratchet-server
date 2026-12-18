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

	if(RR_INSTALL_KEYS)
		add_test(NAME install_ca_chain
			COMMAND ${RR_TEST_BASH} ${PROJECT_SOURCE_DIR}/tools/test_install_ca_chain.sh
				${CMAKE_COMMAND} ${PROJECT_BINARY_DIR} ${CMAKE_CURRENT_BINARY_DIR}/testdata/ca_chain
				/opt/rr-ca-chain ${RR_INSTALL_SYSCONFDIR} $<TARGET_FILE:rrd>
				${PROJECT_BINARY_DIR}/tools/rr_certgen $<TARGET_FILE:rr_topic>)
	endif()

	add_test(NAME install_twice
		COMMAND ${RR_TEST_BASH} ${PROJECT_SOURCE_DIR}/tools/test_install_twice.sh
			${CMAKE_COMMAND} ${PROJECT_BINARY_DIR} ${CMAKE_CURRENT_BINARY_DIR}/testdata/install_twice
			/opt/rr-install-twice ${RR_INSTALL_BINDIR} $<TARGET_FILE:rr_topic>
			${RR_VERSION_TEXT_FILE})

	add_test(NAME install_root_prefix
		COMMAND ${RR_TEST_BASH} ${PROJECT_SOURCE_DIR}/tools/test_install_root_prefix.sh
			${CMAKE_COMMAND} ${PROJECT_BINARY_DIR}
			${CMAKE_CURRENT_BINARY_DIR}/testdata/install_root_prefix ${RR_INSTALL_SYSCONFDIR}
			${RR_INSTALL_BINDIR} ${RR_INSTALL_KEYS})

	rr_join_prefix(_rr_comp_bindir "${CMAKE_INSTALL_PREFIX}" "${RR_INSTALL_BINDIR}")
	rr_join_prefix(_rr_comp_libdir "${CMAKE_INSTALL_PREFIX}" "${RR_INSTALL_LIBDIR}")
	rr_join_prefix(_rr_comp_includedir "${CMAKE_INSTALL_PREFIX}" "${RR_INSTALL_INCLUDEDIR}")
	add_test(NAME install_components
		COMMAND ${RR_TEST_BASH} ${PROJECT_SOURCE_DIR}/tools/test_install_components.sh
			${CMAKE_COMMAND} ${PROJECT_BINARY_DIR}
			${CMAKE_CURRENT_BINARY_DIR}/testdata/install_components ${CMAKE_INSTALL_PREFIX}
			${_rr_comp_bindir} ${_rr_comp_libdir} ${_rr_comp_includedir})

	find_program(RR_TEST_PKG_CONFIG NAMES pkg-config pkgconf)

	if(RR_TEST_PKG_CONFIG)
		rr_join_prefix(_rr_pc_libdir "${CMAKE_INSTALL_PREFIX}" "${RR_INSTALL_LIBDIR}")
		rr_join_prefix(_rr_pc_includedir "${CMAKE_INSTALL_PREFIX}" "${RR_INSTALL_INCLUDEDIR}")
		string(REPLACE ";" " " _rr_pc_san "${RR_SANITIZE_FLAGS}")
		add_test(NAME install_pkg_config
			COMMAND ${RR_TEST_BASH} ${PROJECT_SOURCE_DIR}/tools/test_install_pkg_config.sh
				${CMAKE_COMMAND} ${PROJECT_BINARY_DIR}
				${CMAKE_CURRENT_BINARY_DIR}/testdata/install_pkg_config ${CMAKE_INSTALL_PREFIX}
				${_rr_pc_libdir} ${_rr_pc_includedir} ${PROJECT_VERSION} ${RR_TEST_PKG_CONFIG}
				${CMAKE_C_COMPILER} "${CMAKE_C_FLAGS} ${_rr_pc_san}"
				"${CMAKE_EXE_LINKER_FLAGS} ${_rr_pc_san}" ${RR_VERSION_TEXT_FILE}
				${RR_CLIENT_SOVERSION})
	else()
		message(STATUS "No pkg-config: the install_pkg_config test is not built")
	endif()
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

# A build copy of ratchetize for the command-line rules; its folders are never used there.
file(READ ${PROJECT_SOURCE_DIR}/tools/cli_common.sh RR_CLI_SH)
set(RR_EXT_CMAKE_DIR ${CMAKE_CURRENT_BINARY_DIR}/cli_rules/none)
set(RR_EXT_DIR ${CMAKE_CURRENT_BINARY_DIR}/cli_rules/none)
set(RR_SYSCONF_DIR ${CMAKE_CURRENT_BINARY_DIR}/cli_rules/none)
set(RR_BIN_DIR ${CMAKE_CURRENT_BINARY_DIR}/cli_rules/none)
rr_version_configure(${PROJECT_SOURCE_DIR}/tools/ratchetize.in
	${CMAKE_CURRENT_BINARY_DIR}/cli_rules/ratchetize EXECUTABLE)

if(RR_TEST_BASH)
	set(cli_rules_tools
		rrd=$<TARGET_FILE:rrd>
		rr_ctl=${PROJECT_BINARY_DIR}/tools/rr_ctl
		rr_certgen=${PROJECT_BINARY_DIR}/tools/rr_certgen
		ratchetize=${CMAKE_CURRENT_BINARY_DIR}/cli_rules/ratchetize
		rr_topic=$<TARGET_FILE:rr_topic>
		rr_acl=$<TARGET_FILE:rr_acl>
		rr_protobuf=$<TARGET_FILE:rr_protobuf_tool>
		rr_publish=$<TARGET_FILE:rr_publish>
		rr_health=$<TARGET_FILE:rr_health>
		rr_cluster=$<TARGET_FILE:rr_cluster>
		release_rehearsal=${PROJECT_BINARY_DIR}/tools/release_rehearsal)

	if(RR_BENCH)
		list(APPEND cli_rules_tools rr_bench=$<TARGET_FILE:rr_bench>)
	endif()

	add_test(NAME cli_rules
		COMMAND ${RR_TEST_BASH} ${PROJECT_SOURCE_DIR}/tools/test_cli_rules.sh
			${RR_VERSION_TEXT_FILE}
			${CMAKE_CURRENT_BINARY_DIR}/testdata/cli_rules ${PROJECT_SOURCE_DIR}/conf/rr.conf
			${cli_rules_tools})
	set_tests_properties(cli_rules PROPERTIES TIMEOUT 120)

	add_test(NAME man_pages
		COMMAND ${RR_TEST_BASH} ${PROJECT_SOURCE_DIR}/tools/test_man_pages.sh
			${PROJECT_BINARY_DIR}/man ${CMAKE_CURRENT_BINARY_DIR}/testdata/man_pages
			${RR_VERSION_TEXT_FILE}
			rrd.8=$<TARGET_FILE:rrd>
			rr_ctl.1=${PROJECT_BINARY_DIR}/tools/rr_ctl
			rr_certgen.1=${PROJECT_BINARY_DIR}/tools/rr_certgen
			ratchetize.1=${CMAKE_CURRENT_BINARY_DIR}/cli_rules/ratchetize
			rr_topic.1=$<TARGET_FILE:rr_topic>
			rr_acl.1=$<TARGET_FILE:rr_acl>
			rr_protobuf.1=$<TARGET_FILE:rr_protobuf_tool>
			rr_publish.1=$<TARGET_FILE:rr_publish>
			rr_health.1=$<TARGET_FILE:rr_health>
			rr_cluster.1=$<TARGET_FILE:rr_cluster>)
endif()

if(RR_TEST_BASH)
	add_test(NAME release_stage
		COMMAND ${RR_TEST_BASH} ${PROJECT_SOURCE_DIR}/tools/test_release_stage.sh ${CMAKE_COMMAND}
			${PROJECT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/testdata/release_stage)
endif()

find_program(RR_TEST_GIT git)

if(RR_TEST_BASH AND RR_TEST_GIT)
	add_test(NAME release_scripts
		COMMAND ${RR_TEST_BASH} ${PROJECT_SOURCE_DIR}/tools/test_release_scripts.sh
			${PROJECT_SOURCE_DIR}/tools ${CMAKE_CURRENT_BINARY_DIR}/testdata/release_scripts
			${PROJECT_BINARY_DIR}/tools/release_rehearsal)
endif()

rr_apply_quarantine()
