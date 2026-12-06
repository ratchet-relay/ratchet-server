# SPDX-License-Identifier: AGPL-3.0-only

cmake_policy(VERSION 3.20)

foreach(_name BINDIR SYSCONFDIR)
	set(_value "${RR_CERTGEN_${_name}}")

	set(_base "${CMAKE_INSTALL_PREFIX}")
	cmake_path(APPEND _base "${_value}")
	cmake_path(NORMAL_PATH _base)
	set(_value "${_base}")

	set(RR_CERTGEN_${_name}_ABS "${_value}")
endforeach()

set(RR_SYSCONF_DIR "${RR_CERTGEN_SYSCONFDIR_ABS}")
set(RR_VERSION "${RR_CERTGEN_VERSION}")
set(RR_NODE_HOST_MAX "${RR_CERTGEN_HOST_MAX}")

configure_file("${RR_CERTGEN_SOURCE}" "$ENV{DESTDIR}${RR_CERTGEN_BINDIR_ABS}/rr_certgen" @ONLY
	FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
		WORLD_READ WORLD_EXECUTE)
