# SPDX-License-Identifier: AGPL-3.0-only

# The layout and the built-in paths of rrd come from the configure-time prefix: warn when
# cmake --install --prefix gives another one.
install(CODE "
	cmake_policy(VERSION 3.20)
	include(\"${PROJECT_SOURCE_DIR}/cmake/install_prefix.cmake\")
	rr_install_prefix(_rr_install_prefix)

	if(NOT _rr_install_prefix STREQUAL \"${RR_LAYOUT_PREFIX}\")
		message(WARNING \"The install prefix \${_rr_install_prefix} is not the configured prefix \"
			\"${RR_LAYOUT_PREFIX}: the folders inside it (${RR_INSTALL_SYSCONFDIR}, \"
			\"${RR_INSTALL_DATADIR}), the default paths built into rrd and the paths in the \"
			\"pkg-config files come from the configure. \"
			\"Configure with -DCMAKE_INSTALL_PREFIX=\${_rr_install_prefix} instead.\")
	endif()
")

install(TARGETS rrd RUNTIME DESTINATION ${RR_INSTALL_BINDIR})

# install_name_tool refuses to rewrite the rpath of an up-to-date copy again, so copy it fresh.
function(rr_install_tools)
	if(APPLE)
		foreach(tool ${ARGN})
			install(CODE "
				cmake_policy(VERSION 3.20)
				include(\"${PROJECT_SOURCE_DIR}/cmake/install_prefix.cmake\")
				rr_install_path(_rr_tool \"${RR_INSTALL_BINDIR}\")
				cmake_path(APPEND _rr_tool \"$<TARGET_FILE_NAME:${tool}>\")
				file(REMOVE \"\$ENV{DESTDIR}\${_rr_tool}\")
			")
		endforeach()
	endif()

	install(TARGETS ${ARGN} RUNTIME DESTINATION ${RR_INSTALL_BINDIR})
endfunction()

# The BSD license of the vendored Raft library asks that binaries carry its notice.
install(FILES ${PROJECT_SOURCE_DIR}/LICENSE ${PROJECT_SOURCE_DIR}/NOTICE
	${PROJECT_SOURCE_DIR}/LICENSING.md DESTINATION ${RR_INSTALL_DOCDIR})
install(FILES ${PROJECT_SOURCE_DIR}/LICENSES/Apache-2.0.txt DESTINATION ${RR_INSTALL_DOCDIR}
	RENAME LICENSE.Apache-2.0)
install(FILES ${PROJECT_SOURCE_DIR}/third_party/raft/LICENSE DESTINATION ${RR_INSTALL_DOCDIR}
	RENAME LICENSE.raft)

install(TARGETS rr_client LIBRARY DESTINATION ${RR_INSTALL_LIBDIR} COMPONENT client
	NAMELINK_COMPONENT devel)
install(FILES ${PROJECT_SOURCE_DIR}/include/ratchet/client/rr_client.h
	${RR_VERSION_INCLUDE_DIR}/ratchet/client/rr_client_version.h
	DESTINATION ${RR_INSTALL_INCLUDEDIR}/ratchet/client COMPONENT devel)

# Only shared libraries are installed, and they link OpenSSL themselves: no Requires.private.
function(rr_install_pc name lib description)
	set(RR_PC_PREFIX "${RR_LAYOUT_PREFIX}")
	rr_join_prefix(RR_PC_LIBDIR "${CMAKE_INSTALL_PREFIX}" "${RR_INSTALL_LIBDIR}")
	rr_join_prefix(RR_PC_INCLUDEDIR "${CMAKE_INSTALL_PREFIX}" "${RR_INSTALL_INCLUDEDIR}")
	set(RR_PC_NAME ${name})
	set(RR_PC_LIB ${lib})
	set(RR_PC_DESCRIPTION "${description}")
	rr_version_configure(${PROJECT_SOURCE_DIR}/cmake/rr_lib.pc.in
		${PROJECT_BINARY_DIR}/pkgconfig/${name}.pc)
	install(FILES ${PROJECT_BINARY_DIR}/pkgconfig/${name}.pc
		DESTINATION ${RR_INSTALL_LIBDIR}/pkgconfig COMPONENT devel)
endfunction()

rr_install_pc(librr_client rr_client "Ratchet Relay client library")
rr_install_pc(librr_protobuf rr_protobuf "Ratchet Relay Protobuf schema library")

install(TARGETS rr_core rr_platform rr_crypto rr_format rr_config rr_storage rr_consensus
	rr_server raft_vendored
	ARCHIVE DESTINATION ${RR_INSTALL_LIBDIR} COMPONENT internal)

install(DIRECTORY ${PROJECT_SOURCE_DIR}/include/ DESTINATION ${RR_INSTALL_INCLUDEDIR}
	COMPONENT internal FILES_MATCHING PATTERN "*.h" PATTERN "client" EXCLUDE
	PATTERN "rr_ext.h" EXCLUDE PATTERN "rr_ext_hooks.h" EXCLUDE)
# An extension builds against these two only (LICENSING.md, additional permission).
install(FILES ${PROJECT_SOURCE_DIR}/include/ratchet/abi/rr_ext.h
	${PROJECT_SOURCE_DIR}/include/ratchet/abi/rr_ext_hooks.h
	DESTINATION ${RR_INSTALL_INCLUDEDIR}/ratchet/abi COMPONENT devel)

install(DIRECTORY DESTINATION ${RR_INSTALL_EXTDIR} COMPONENT layout)

# The source file is conf/rr.conf. The token @RR_SYSCONFDIR@ stands for the config folder of the
# install, and @RR_EXTDIR@ for its extension folder. The build copy (used by the tests) takes the configure-time prefix. The installed copy
# takes the prefix given to cmake --install.
configure_file(${PROJECT_SOURCE_DIR}/conf/rr.conf ${PROJECT_BINARY_DIR}/conf/rr.conf.example @ONLY)
install(CODE "
	cmake_policy(VERSION 3.20)
	include(\"${PROJECT_SOURCE_DIR}/cmake/install_prefix.cmake\")
	rr_install_path(RR_SYSCONFDIR \"${RR_INSTALL_SYSCONFDIR}\")
	rr_install_path(RR_LOGDIR \"${RR_INSTALL_LOGDIR}\")
	rr_install_path(RR_RUNDIR \"${RR_INSTALL_RUNDIR}\")
	rr_install_path(RR_EXTDIR \"${RR_INSTALL_EXTDIR}\")
	configure_file(\"${PROJECT_SOURCE_DIR}/conf/rr.conf\"
		\"\$ENV{DESTDIR}\${RR_SYSCONFDIR}/rr.conf.example\" @ONLY)
")

install(DIRECTORY DESTINATION ${RR_INSTALL_SBINDIR} COMPONENT layout)
install(DIRECTORY DESTINATION ${RR_INSTALL_DATADIR} COMPONENT layout)
install(DIRECTORY DESTINATION ${RR_INSTALL_LOGDIR} COMPONENT layout)
install(DIRECTORY DESTINATION ${RR_INSTALL_RUNDIR} COMPONENT layout)

option(RR_INSTALL_KEYS "Create a KEK and mTLS files in the config folder on install" ON)
# The node certificate made on install names the node by its address, as rr_certgen node does:
# spiffe://<domain>/node/<host>:<port>. The defaults fit one node on this host with the default
# listen_port. A host has at most 253 bytes (the DNS limit).
set(RR_KEYS_NODE_HOST localhost CACHE STRING "Host that peers dial, in the node certificate")
set(RR_KEYS_NODE_PORT 7443 CACHE STRING "Node port in the node certificate, 1 to 65535")
set(RR_KEYS_DOMAIN example.org CACHE STRING "Trust domain of the node certificate")
set(RR_KEYS_DAYS 365 CACHE STRING "Validity in days of the certificates made on install")

if(RR_INSTALL_KEYS)
	include(${PROJECT_SOURCE_DIR}/cmake/node_uri.cmake)
	rr_node_uri("${RR_KEYS_NODE_HOST}" "${RR_KEYS_NODE_PORT}" "${RR_KEYS_DOMAIN}" _rr_uri _rr_err)

	if(_rr_err)
		message(FATAL_ERROR "${_rr_err}")
	endif()

	find_program(RR_KEYS_OPENSSL openssl)
	install(CODE "
		cmake_policy(VERSION 3.20)
		set(RR_KEYS_ETC \"${RR_INSTALL_SYSCONFDIR}\")
		set(RR_KEYS_NODE_HOST \"${RR_KEYS_NODE_HOST}\")
		set(RR_KEYS_NODE_PORT \"${RR_KEYS_NODE_PORT}\")
		set(RR_KEYS_DOMAIN \"${RR_KEYS_DOMAIN}\")
		set(RR_KEYS_DAYS \"${RR_KEYS_DAYS}\")
		set(RR_KEYS_OPENSSL \"${RR_KEYS_OPENSSL}\")
	")
	install(SCRIPT ${PROJECT_SOURCE_DIR}/cmake/install_keys.cmake)
endif()
