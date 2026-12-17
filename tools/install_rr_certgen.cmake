# SPDX-License-Identifier: AGPL-3.0-only

cmake_policy(VERSION 3.20)

include(${CMAKE_CURRENT_LIST_DIR}/../cmake/install_prefix.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/../cmake/rr_version_fill.cmake)

foreach(_name BINDIR SYSCONFDIR)
	rr_install_path(RR_CERTGEN_${_name}_ABS "${RR_CERTGEN_${_name}}")
endforeach()

set(RR_SYSCONF_DIR "${RR_CERTGEN_SYSCONFDIR_ABS}")
# The text the binaries of this build carry: a commit made after the build is not in it.
rr_version_text(RR_VERSION "${RR_CERTGEN_VERSION_FILE}")
set(RR_NODE_HOST_MAX "${RR_CERTGEN_HOST_MAX}")

file(READ "${CMAKE_CURRENT_LIST_DIR}/cli_common.sh" RR_CLI_SH)

configure_file("${RR_CERTGEN_SOURCE}" "$ENV{DESTDIR}${RR_CERTGEN_BINDIR_ABS}/rr_certgen" @ONLY
	FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
		WORLD_READ WORLD_EXECUTE)
