# SPDX-License-Identifier: AGPL-3.0-only

cmake_policy(VERSION 3.20)

include(${CMAKE_CURRENT_LIST_DIR}/../cmake/install_prefix.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/../cmake/rr_version_fill.cmake)

foreach(_name BINDIR SYSCONFDIR)
	rr_install_path(RR_CTL_${_name}_ABS "${RR_CTL_${_name}}")
endforeach()

set(RR_SYSCONF_DIR "${RR_CTL_SYSCONFDIR_ABS}")
set(RR_BIN_DIR "${RR_CTL_BINDIR_ABS}")
# The text the binaries of this build carry: a commit made after the build is not in it.
rr_version_text(RR_VERSION "${RR_CTL_VERSION_FILE}")

file(READ "${CMAKE_CURRENT_LIST_DIR}/cli_common.sh" RR_CLI_SH)

configure_file("${RR_CTL_SOURCE}" "$ENV{DESTDIR}${RR_CTL_BINDIR_ABS}/rr_ctl" @ONLY
	FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
		WORLD_READ WORLD_EXECUTE)
