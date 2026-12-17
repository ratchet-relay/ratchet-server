# SPDX-License-Identifier: AGPL-3.0-only

cmake_policy(VERSION 3.20)

include(${CMAKE_CURRENT_LIST_DIR}/../cmake/install_prefix.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/../cmake/rr_version_fill.cmake)

foreach(_name BINDIR PKGDIR EXTDIR SYSCONFDIR)
	rr_install_path(RR_TOOLS_${_name}_ABS "${RR_TOOLS_${_name}}")
endforeach()

set(RR_EXT_CMAKE_DIR "${RR_TOOLS_PKGDIR_ABS}")
set(RR_EXT_DIR "${RR_TOOLS_EXTDIR_ABS}")
set(RR_SYSCONF_DIR "${RR_TOOLS_SYSCONFDIR_ABS}")
set(RR_BIN_DIR "${RR_TOOLS_BINDIR_ABS}")
# The text the binaries of this build carry: a commit made after the build is not in it.
rr_version_text(RR_VERSION "${RR_TOOLS_VERSION_FILE}")

file(READ "${CMAKE_CURRENT_LIST_DIR}/cli_common.sh" RR_CLI_SH)

configure_file("${RR_TOOLS_SOURCE}" "$ENV{DESTDIR}${RR_TOOLS_BINDIR_ABS}/ratchetize" @ONLY
	FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
		WORLD_READ WORLD_EXECUTE)
