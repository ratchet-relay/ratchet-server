# The layout and the built-in paths of rrd come from the configure-time prefix: warn when
# cmake --install --prefix gives another one.
install(CODE "
	set(_rr_install_prefix \"\${CMAKE_INSTALL_PREFIX}\")
	cmake_path(NORMAL_PATH _rr_install_prefix)

	if(NOT _rr_install_prefix STREQUAL \"${RR_LAYOUT_PREFIX}\")
		message(WARNING \"The install prefix \${_rr_install_prefix} is not the configured prefix \"
			\"${RR_LAYOUT_PREFIX}: the folders inside it (${RR_INSTALL_SYSCONFDIR}, \"
			\"${RR_INSTALL_DATADIR}) and the default paths built into rrd come from the configure. \"
			\"Configure with -DCMAKE_INSTALL_PREFIX=\${_rr_install_prefix} instead.\")
	endif()
")

install(TARGETS rrd RUNTIME DESTINATION ${RR_INSTALL_BINDIR})

install(TARGETS rr_client LIBRARY DESTINATION ${RR_INSTALL_LIBDIR})
install(FILES ${PROJECT_SOURCE_DIR}/include/ratchet/client/rr_client.h
	DESTINATION ${RR_INSTALL_INCLUDEDIR}/ratchet/client COMPONENT devel)

install(TARGETS rr_core rr_platform rr_crypto rr_format rr_config rr_storage rr_consensus
	rr_server raft_vendored
	ARCHIVE DESTINATION ${RR_INSTALL_LIBDIR})

install(DIRECTORY ${PROJECT_SOURCE_DIR}/include/ DESTINATION ${RR_INSTALL_INCLUDEDIR}
	COMPONENT devel FILES_MATCHING PATTERN "*.h" PATTERN "client" EXCLUDE)

install(DIRECTORY DESTINATION ${RR_INSTALL_EXTDIR})

# The source file is conf/rr.conf. The token @RR_SYSCONFDIR@ stands for the config folder of the
# install, and @RR_EXTDIR@ for its extension folder. The build copy (used by the tests) takes the configure-time prefix. The installed copy
# takes the prefix given to cmake --install.
configure_file(${PROJECT_SOURCE_DIR}/conf/rr.conf ${PROJECT_BINARY_DIR}/conf/rr.conf.example @ONLY)
install(CODE "
	set(RR_SYSCONFDIR \"\${CMAKE_INSTALL_PREFIX}\")
	cmake_path(APPEND RR_SYSCONFDIR \"${RR_INSTALL_SYSCONFDIR}\")
	cmake_path(NORMAL_PATH RR_SYSCONFDIR)
	set(RR_LOGDIR \"\${CMAKE_INSTALL_PREFIX}\")
	cmake_path(APPEND RR_LOGDIR \"${RR_INSTALL_LOGDIR}\")
	cmake_path(NORMAL_PATH RR_LOGDIR)
	set(RR_RUNDIR \"\${CMAKE_INSTALL_PREFIX}\")
	cmake_path(APPEND RR_RUNDIR \"${RR_INSTALL_RUNDIR}\")
	cmake_path(NORMAL_PATH RR_RUNDIR)
	set(RR_EXTDIR \"\${CMAKE_INSTALL_PREFIX}\")
	cmake_path(APPEND RR_EXTDIR \"${RR_INSTALL_EXTDIR}\")
	cmake_path(NORMAL_PATH RR_EXTDIR)
	configure_file(\"${PROJECT_SOURCE_DIR}/conf/rr.conf\"
		\"\$ENV{DESTDIR}\${RR_SYSCONFDIR}/rr.conf.example\" @ONLY)
")

install(DIRECTORY DESTINATION ${RR_INSTALL_SBINDIR})
install(DIRECTORY DESTINATION ${RR_INSTALL_DATADIR})
install(DIRECTORY DESTINATION ${RR_INSTALL_LOGDIR})
install(DIRECTORY DESTINATION ${RR_INSTALL_RUNDIR})

option(RR_INSTALL_KEYS "Create a KEK and mTLS files in the config folder on install" ON)
set(RR_KEYS_NODE_ID 1 CACHE STRING "Node id in the certificate made on install")
set(RR_KEYS_ID_PREFIX "spiffe://example.org/rr/node/" CACHE STRING
	"peer_id_prefix of the certificate made on install")
set(RR_KEYS_DAYS 365 CACHE STRING "Validity in days of the certificates made on install")

if(RR_INSTALL_KEYS)
	find_program(RR_KEYS_OPENSSL openssl)
	install(CODE "
		set(RR_KEYS_ETC \"${RR_INSTALL_SYSCONFDIR}\")
		set(RR_KEYS_NODE_ID \"${RR_KEYS_NODE_ID}\")
		set(RR_KEYS_ID_PREFIX \"${RR_KEYS_ID_PREFIX}\")
		set(RR_KEYS_DAYS \"${RR_KEYS_DAYS}\")
		set(RR_KEYS_OPENSSL \"${RR_KEYS_OPENSSL}\")
	")
	install(SCRIPT ${PROJECT_SOURCE_DIR}/cmake/install_keys.cmake)
endif()
