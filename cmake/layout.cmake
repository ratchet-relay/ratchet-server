# SPDX-License-Identifier: AGPL-3.0-only

set(RR_INSTALL_BINDIR bin CACHE STRING "Executables, relative to the install prefix")
set(RR_INSTALL_SBINDIR sbin CACHE STRING "Admin binaries, relative to the install prefix")
# An explicit prefix other than "/" gets a flat layout (etc, var, var/data). The default prefix and
# "/" get the system layout (etc/ratchet, var/lib/ratchet, var/log/ratchet, var/run/ratchet).
# CMake reports "default prefix" only on the first configure, so the choice is kept until the
# prefix changes. A later prefix change chooses again: "/" gives the system layout, any other
# prefix the flat one. A folder given with -D keeps its value.
function(rr_layout_dirs flat out_etc out_data out_log out_run)
	if(flat)
		set(${out_etc} etc PARENT_SCOPE)
		set(${out_data} var/data PARENT_SCOPE)
		set(${out_log} var PARENT_SCOPE)
		set(${out_run} var PARENT_SCOPE)
	else()
		set(${out_etc} etc/ratchet PARENT_SCOPE)
		set(${out_data} var/lib/ratchet PARENT_SCOPE)
		set(${out_log} var/log/ratchet PARENT_SCOPE)
		set(${out_run} var/run/ratchet PARENT_SCOPE)
	endif()
endfunction()

set(_rr_prefix "${CMAKE_INSTALL_PREFIX}")
cmake_path(NORMAL_PATH _rr_prefix)

# A cache from before RR_LAYOUT_PREFIX: its system layout went with /usr/local or "/".
if(DEFINED RR_LAYOUT_FLAT AND NOT DEFINED RR_LAYOUT_PREFIX)
	if((RR_LAYOUT_FLAT AND NOT _rr_prefix STREQUAL "/") OR
		(NOT RR_LAYOUT_FLAT AND (_rr_prefix STREQUAL "/usr/local" OR _rr_prefix STREQUAL "/")))
		set(RR_LAYOUT_PREFIX "${_rr_prefix}" CACHE INTERNAL
			"The prefix that RR_LAYOUT_FLAT was chosen for")
	endif()
endif()

if(NOT DEFINED RR_LAYOUT_FLAT OR NOT _rr_prefix STREQUAL "${RR_LAYOUT_PREFIX}")
	if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT OR _rr_prefix STREQUAL "/")
		set(_rr_flat OFF)
	else()
		set(_rr_flat ON)
	endif()

	if(DEFINED RR_LAYOUT_FLAT AND NOT RR_LAYOUT_FLAT STREQUAL _rr_flat)
		rr_layout_dirs(${RR_LAYOUT_FLAT} _rr_old_SYSCONFDIR _rr_old_DATADIR _rr_old_LOGDIR
			_rr_old_RUNDIR)
		rr_layout_dirs(${_rr_flat} _rr_new_SYSCONFDIR _rr_new_DATADIR _rr_new_LOGDIR
			_rr_new_RUNDIR)

		foreach(_v SYSCONFDIR DATADIR LOGDIR RUNDIR)
			if(DEFINED CACHE{RR_INSTALL_${_v}} AND "$CACHE{RR_INSTALL_${_v}}" STREQUAL
				"${_rr_old_${_v}}")
				set_property(CACHE RR_INSTALL_${_v} PROPERTY VALUE "${_rr_new_${_v}}")
				set(RR_INSTALL_${_v} "${_rr_new_${_v}}")
			endif()
		endforeach()

		if(_rr_flat)
			message(STATUS "Install prefix changed to ${_rr_prefix}: flat layout (etc, var/data, "
				"var)")
		else()
			message(STATUS "Install prefix changed to ${_rr_prefix}: system layout (etc/ratchet, "
				"var/lib/ratchet, var/log/ratchet, var/run/ratchet)")
		endif()
	endif()

	set(RR_LAYOUT_FLAT ${_rr_flat} CACHE INTERNAL "Flat install layout")
	set(RR_LAYOUT_PREFIX "${_rr_prefix}" CACHE INTERNAL
		"The prefix that RR_LAYOUT_FLAT was chosen for")
endif()

rr_layout_dirs(${RR_LAYOUT_FLAT} _rr_etc _rr_data _rr_log _rr_run)

set(RR_INSTALL_SYSCONFDIR ${_rr_etc} CACHE STRING "Configuration, relative to the install prefix")
set(RR_INSTALL_LIBDIR lib CACHE STRING "Libraries, relative to the install prefix")
set(RR_INSTALL_INCLUDEDIR include CACHE STRING "Headers, relative to the install prefix")
set(RR_INSTALL_DATADIR ${_rr_data} CACHE STRING "Data directory, relative to the install prefix")
set(RR_INSTALL_LOGDIR ${_rr_log} CACHE STRING "Log files, relative to the install prefix")
set(RR_INSTALL_RUNDIR ${_rr_run} CACHE STRING "Pid file, relative to the install prefix")
set(RR_INSTALL_EXTDIR lib/extensions CACHE STRING
	"Folder of installed extensions, relative to the install prefix")
set(RR_INSTALL_DOCDIR share/doc/ratchet CACHE STRING
	"License and notice files, relative to the install prefix")
set(RR_INSTALL_MANDIR share/man CACHE STRING "Manual pages, relative to the install prefix")

# CMake does not expand "~", and it treats a path that starts with "~" as absolute. A folder given as
# -DRR_INSTALL_DATADIR=~/x would then fail at install with a message about a missing folder.
foreach(_var RR_INSTALL_BINDIR RR_INSTALL_SBINDIR RR_INSTALL_SYSCONFDIR RR_INSTALL_LIBDIR
	RR_INSTALL_INCLUDEDIR RR_INSTALL_DATADIR RR_INSTALL_LOGDIR RR_INSTALL_RUNDIR RR_INSTALL_EXTDIR
	RR_INSTALL_DOCDIR RR_INSTALL_MANDIR)
	if("${${_var}}" MATCHES "^~")
		message(FATAL_ERROR "${_var} is '${${_var}}': CMake does not expand '~'. Give a full "
			"path (for example -D${_var}=$HOME/rr/data) or a path relative to the prefix.")
	endif()
endforeach()

# Joins a prefix and a folder. An absolute folder wins. The prefix "/" gives "/etc", not "//etc".
function(rr_join_prefix out prefix dir)
	set(_path "${prefix}")
	cmake_path(APPEND _path "${dir}")
	cmake_path(NORMAL_PATH _path)
	set(${out} "${_path}" PARENT_SCOPE)
endfunction()

# The build copy of rr.conf and the compiled-in defaults of rrd use the configure-time prefix.
rr_join_prefix(RR_SYSCONFDIR "${CMAKE_INSTALL_PREFIX}" "${RR_INSTALL_SYSCONFDIR}")
rr_join_prefix(RR_BINDIR "${CMAKE_INSTALL_PREFIX}" "${RR_INSTALL_BINDIR}")
rr_join_prefix(RR_DATADIR "${CMAKE_INSTALL_PREFIX}" "${RR_INSTALL_DATADIR}")
rr_join_prefix(RR_LOGDIR "${CMAKE_INSTALL_PREFIX}" "${RR_INSTALL_LOGDIR}")
rr_join_prefix(RR_RUNDIR "${CMAKE_INSTALL_PREFIX}" "${RR_INSTALL_RUNDIR}")
rr_join_prefix(RR_EXTDIR "${CMAKE_INSTALL_PREFIX}" "${RR_INSTALL_EXTDIR}")
