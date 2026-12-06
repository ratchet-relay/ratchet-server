# SPDX-License-Identifier: AGPL-3.0-only

cmake_policy(VERSION 3.20)

foreach(_name BINDIR SYSCONFDIR)
	set(_value "${RR_CTL_${_name}}")
	set(_base "${CMAKE_INSTALL_PREFIX}")
	cmake_path(APPEND _base "${_value}")
	cmake_path(NORMAL_PATH _base)
	set(RR_CTL_${_name}_ABS "${_base}")
endforeach()

set(RR_SYSCONF_DIR "${RR_CTL_SYSCONFDIR_ABS}")
set(RR_BIN_DIR "${RR_CTL_BINDIR_ABS}")
set(RR_VERSION "${RR_CTL_VERSION}")

configure_file("${RR_CTL_SOURCE}" "$ENV{DESTDIR}${RR_CTL_BINDIR_ABS}/rr_ctl" @ONLY
	FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
		WORLD_READ WORLD_EXECUTE)
