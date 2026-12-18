# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

# Checks the settings that a .deb or .rpm build (RR_PACKAGE) refuses, and that both package presets
# pass. Input: SRC_DIR.

include(${SRC_DIR}/cmake/package_check.cmake)

macro(good_settings)
	set(RR_PACKAGE ON)
	set(RR_INSTALL_KEYS OFF)
	set(RR_TEST_HOOKS OFF)
	set(CMAKE_INSTALL_PREFIX /usr)
	set(RR_INSTALL_SYSCONFDIR /etc/ratchet)
	set(RR_INSTALL_DATADIR /var/lib/ratchet)
	set(RR_INSTALL_LOGDIR /var/log/ratchet)
	set(RR_INSTALL_RUNDIR /run/ratchet)
endmacro()

macro(expect_ok what)
	rr_package_check(_err)

	if(_err)
		message(FATAL_ERROR "${what}: refused: ${_err}")
	endif()
endmacro()

macro(expect_refused what pattern)
	rr_package_check(_err)

	if(NOT _err MATCHES "${pattern}")
		message(FATAL_ERROR "${what}: must be refused with '${pattern}', got '${_err}'")
	endif()

	good_settings()
endmacro()

good_settings()
expect_ok("good settings")
set(CMAKE_INSTALL_PREFIX /usr/)
expect_ok("prefix /usr/")
good_settings()

set(RR_INSTALL_KEYS ON)
expect_refused("keys" "RR_INSTALL_KEYS=OFF.*RR_INSTALL_KEYS = ON")
set(RR_TEST_HOOKS ON)
expect_refused("test hooks" "RR_TEST_HOOKS=OFF.*RR_TEST_HOOKS = ON")
set(CMAKE_INSTALL_PREFIX /usr/local)
expect_refused("prefix" "prefix /usr.*CMAKE_INSTALL_PREFIX = /usr/local")

foreach(_var RR_INSTALL_SYSCONFDIR RR_INSTALL_DATADIR RR_INSTALL_LOGDIR RR_INSTALL_RUNDIR)
	set(${_var} etc)
	expect_refused("relative ${_var}" "absolute ${_var}.*${_var} = etc")
endforeach()

# Off, nothing is checked.
set(RR_PACKAGE OFF)
set(RR_INSTALL_KEYS ON)
set(CMAKE_INSTALL_PREFIX /opt/rr)
expect_ok("RR_PACKAGE off")

# Each preset passes the check as it stands.
foreach(_preset package_deb package_rpm)
	unset(RR_PACKAGE)
	unset(RR_INSTALL_KEYS)
	unset(RR_TEST_HOOKS)
	unset(CMAKE_INSTALL_PREFIX)
	unset(RR_INSTALL_SYSCONFDIR)
	unset(RR_INSTALL_DATADIR)
	unset(RR_INSTALL_LOGDIR)
	unset(RR_INSTALL_RUNDIR)
	include(${SRC_DIR}/cmake/${_preset}.cmake)
	expect_ok("${_preset}.cmake")
endforeach()
