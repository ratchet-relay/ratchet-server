set(RR_INSTALL_BINDIR bin CACHE STRING "Executables, relative to the install prefix")
set(RR_INSTALL_SBINDIR sbin CACHE STRING "Admin binaries, relative to the install prefix")
set(RR_INSTALL_SYSCONFDIR etc CACHE STRING "Configuration, relative to the install prefix")
set(RR_INSTALL_LIBDIR lib CACHE STRING "Libraries, relative to the install prefix")
set(RR_INSTALL_INCLUDEDIR include CACHE STRING "Headers, relative to the install prefix")
set(RR_INSTALL_DATADIR data CACHE STRING "Default data directory, relative to the install prefix")
set(RR_INSTALL_STATEDIR var CACHE STRING "Runtime state (logs, PIDs), relative to the install prefix")

install(TARGETS rrd RUNTIME DESTINATION ${RR_INSTALL_BINDIR})

install(TARGETS rr_client LIBRARY DESTINATION ${RR_INSTALL_LIBDIR})
install(FILES ${PROJECT_SOURCE_DIR}/include/client/rr_client.h
	DESTINATION ${RR_INSTALL_INCLUDEDIR}/rr_client COMPONENT devel)

install(TARGETS rr_core rr_platform rr_crypto rr_format rr_config rr_storage rr_consensus
	rr_server raft_vendored
	ARCHIVE DESTINATION ${RR_INSTALL_LIBDIR})

set(RR_INSTALL_EXTDIR lib/extensions CACHE STRING
	"Folder of installed extensions, relative to the install prefix")

install(DIRECTORY ${PROJECT_SOURCE_DIR}/include/ DESTINATION ${RR_INSTALL_INCLUDEDIR}
	COMPONENT devel FILES_MATCHING PATTERN "*.h" PATTERN "client" EXCLUDE)

install(DIRECTORY DESTINATION ${RR_INSTALL_EXTDIR})

# The source file is conf/rr.conf. The token @RR_SYSCONFDIR@ stands for the config folder of the
# install, and @RR_EXTDIR@ for its extension folder. The build copy (used by the tests) takes the configure-time prefix. The installed copy
# takes the prefix given to cmake --install.
if(IS_ABSOLUTE "${RR_INSTALL_SYSCONFDIR}")
	set(RR_SYSCONFDIR "${RR_INSTALL_SYSCONFDIR}")
else()
	set(RR_SYSCONFDIR "${CMAKE_INSTALL_PREFIX}/${RR_INSTALL_SYSCONFDIR}")
endif()

if(IS_ABSOLUTE "${RR_INSTALL_EXTDIR}")
	set(RR_EXTDIR "${RR_INSTALL_EXTDIR}")
else()
	set(RR_EXTDIR "${CMAKE_INSTALL_PREFIX}/${RR_INSTALL_EXTDIR}")
endif()

configure_file(${PROJECT_SOURCE_DIR}/conf/rr.conf ${PROJECT_BINARY_DIR}/conf/rr.conf.example @ONLY)
install(CODE "
	if(IS_ABSOLUTE \"${RR_INSTALL_SYSCONFDIR}\")
		set(RR_SYSCONFDIR \"${RR_INSTALL_SYSCONFDIR}\")
	else()
		set(RR_SYSCONFDIR \"\${CMAKE_INSTALL_PREFIX}/${RR_INSTALL_SYSCONFDIR}\")
	endif()

	if(IS_ABSOLUTE \"${RR_INSTALL_EXTDIR}\")
		set(RR_EXTDIR \"${RR_INSTALL_EXTDIR}\")
	else()
		set(RR_EXTDIR \"\${CMAKE_INSTALL_PREFIX}/${RR_INSTALL_EXTDIR}\")
	endif()

	configure_file(\"${PROJECT_SOURCE_DIR}/conf/rr.conf\"
		\"\$ENV{DESTDIR}\${RR_SYSCONFDIR}/rr.conf.example\" @ONLY)
")

install(DIRECTORY DESTINATION ${RR_INSTALL_SBINDIR})
install(DIRECTORY DESTINATION ${RR_INSTALL_DATADIR})
install(DIRECTORY DESTINATION ${RR_INSTALL_STATEDIR})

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
