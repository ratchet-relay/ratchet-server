# SPDX-License-Identifier: AGPL-3.0-only

cmake_policy(VERSION 3.20)

foreach(_name BINDIR PKGDIR EXTDIR SYSCONFDIR)
	set(_value "${RR_TOOLS_${_name}}")

	set(_base "${CMAKE_INSTALL_PREFIX}")
	cmake_path(APPEND _base "${_value}")
	cmake_path(NORMAL_PATH _base)
	set(_value "${_base}")

	set(RR_TOOLS_${_name}_ABS "${_value}")
endforeach()

set(RR_EXT_CMAKE_DIR "${RR_TOOLS_PKGDIR_ABS}")
set(RR_EXT_DIR "${RR_TOOLS_EXTDIR_ABS}")
set(RR_SYSCONF_DIR "${RR_TOOLS_SYSCONFDIR_ABS}")
set(RR_BIN_DIR "${RR_TOOLS_BINDIR_ABS}")
set(RR_VERSION "${RR_TOOLS_VERSION}")

configure_file("${RR_TOOLS_SOURCE}" "$ENV{DESTDIR}${RR_TOOLS_BINDIR_ABS}/ratchetize" @ONLY
	FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
		WORLD_READ WORLD_EXECUTE)
