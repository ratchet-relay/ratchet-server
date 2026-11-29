set(RR_INSTALL_BINDIR bin CACHE STRING "Executables, relative to the install prefix")
set(RR_INSTALL_SBINDIR sbin CACHE STRING "Admin binaries, relative to the install prefix")
# An explicit prefix other than "/" gets a flat layout (etc, var, var/data). The default prefix and
# "/" get the system layout (etc/ratchet, var/lib/ratchet, var/log/ratchet, var/run/ratchet).
# The choice is made on the first configure and kept: CMake reports "default prefix" only then.
if(NOT DEFINED RR_LAYOUT_FLAT)
	set(_rr_prefix "${CMAKE_INSTALL_PREFIX}")
	cmake_path(NORMAL_PATH _rr_prefix)

	if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT OR _rr_prefix STREQUAL "/")
		set(_rr_flat OFF)
	else()
		set(_rr_flat ON)
	endif()

	set(RR_LAYOUT_FLAT ${_rr_flat} CACHE INTERNAL "Flat install layout, chosen at first configure")
endif()

if(RR_LAYOUT_FLAT)
	set(_rr_etc etc)
	set(_rr_data var/data)
	set(_rr_log var)
	set(_rr_run var)
else()
	set(_rr_etc etc/ratchet)
	set(_rr_data var/lib/ratchet)
	set(_rr_log var/log/ratchet)
	set(_rr_run var/run/ratchet)
endif()

set(RR_INSTALL_SYSCONFDIR ${_rr_etc} CACHE STRING "Configuration, relative to the install prefix")
set(RR_INSTALL_LIBDIR lib CACHE STRING "Libraries, relative to the install prefix")
set(RR_INSTALL_INCLUDEDIR include CACHE STRING "Headers, relative to the install prefix")
set(RR_INSTALL_DATADIR ${_rr_data} CACHE STRING "Data directory, relative to the install prefix")
set(RR_INSTALL_LOGDIR ${_rr_log} CACHE STRING "Log files, relative to the install prefix")
set(RR_INSTALL_RUNDIR ${_rr_run} CACHE STRING "Pid file, relative to the install prefix")
set(RR_INSTALL_EXTDIR lib/extensions CACHE STRING
	"Folder of installed extensions, relative to the install prefix")

# CMake does not expand "~", and it treats a path that starts with "~" as absolute. A folder given as
# -DRR_INSTALL_DATADIR=~/x would then fail at install with a message about a missing folder.
foreach(_var RR_INSTALL_BINDIR RR_INSTALL_SBINDIR RR_INSTALL_SYSCONFDIR RR_INSTALL_LIBDIR
	RR_INSTALL_INCLUDEDIR RR_INSTALL_DATADIR RR_INSTALL_LOGDIR RR_INSTALL_RUNDIR RR_INSTALL_EXTDIR)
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
