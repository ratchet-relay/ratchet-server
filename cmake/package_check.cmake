# SPDX-License-Identifier: AGPL-3.0-only

# rr_package_check(<out err>): with RR_PACKAGE on, sets err to a message that names the first
# setting a .deb or .rpm build must not have, else to "". A package installs into /usr, keeps its
# config, data, log and pid folders at absolute paths, and carries no keys and no test-only code.
function(rr_package_check err)
	set(_msg "")
	set(_prefix "${CMAKE_INSTALL_PREFIX}")
	cmake_path(NORMAL_PATH _prefix)
	string(REGEX REPLACE "(.)/+$" "\\1" _prefix "${_prefix}")

	if(NOT RR_PACKAGE)
		# Nothing to check.
	elseif(RR_INSTALL_KEYS)
		string(CONCAT _msg "RR_PACKAGE needs RR_INSTALL_KEYS=OFF: a package carries no keys "
			"(RR_INSTALL_KEYS = ${RR_INSTALL_KEYS})")
	elseif(RR_TEST_HOOKS)
		string(CONCAT _msg "RR_PACKAGE needs RR_TEST_HOOKS=OFF: test-only code is never installed "
			"(RR_TEST_HOOKS = ${RR_TEST_HOOKS})")
	elseif(NOT _prefix STREQUAL "/usr")
		string(CONCAT _msg "RR_PACKAGE needs the install prefix /usr "
			"(CMAKE_INSTALL_PREFIX = ${CMAKE_INSTALL_PREFIX})")
	else()
		foreach(_var RR_INSTALL_SYSCONFDIR RR_INSTALL_DATADIR RR_INSTALL_LOGDIR RR_INSTALL_RUNDIR)
			if(NOT IS_ABSOLUTE "${${_var}}")
				string(CONCAT _msg "RR_PACKAGE needs an absolute ${_var}, as the presets "
					"cmake/package_deb.cmake and package_rpm.cmake set (${_var} = ${${_var}})")
				break()
			endif()
		endforeach()
	endif()

	set(${err} "${_msg}" PARENT_SCOPE)
endfunction()
