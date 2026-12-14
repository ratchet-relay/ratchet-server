# SPDX-License-Identifier: AGPL-3.0-only

# The pages name the config folder of the configure-time prefix, as the build copy of rr.conf does.
set(RR_VERSION "${PROJECT_VERSION}")
set(RR_MAN_PAGES rr_acl.1 rr_certgen.1 rr_cluster.1 rr_ctl.1 rr_health.1 rr_protobuf.1
	rr_publish.1 rr_topic.1 rrd.8)

foreach(page ${RR_MAN_PAGES} ratchetize.1)
	configure_file(${page} ${CMAKE_CURRENT_BINARY_DIR}/${page} @ONLY)
endforeach()

foreach(page ${RR_MAN_PAGES})
	string(REGEX REPLACE ".*\\.([0-9])$" "\\1" section "${page}")
	install(FILES ${CMAKE_CURRENT_BINARY_DIR}/${page} DESTINATION ${RR_INSTALL_MANDIR}/man${section})
endforeach()

install(FILES ${CMAKE_CURRENT_BINARY_DIR}/ratchetize.1 DESTINATION ${RR_INSTALL_MANDIR}/man1
	COMPONENT devel)
