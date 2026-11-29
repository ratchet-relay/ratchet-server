# Checks that the install layout gives clean absolute folders for several prefixes.
# Input: SRC_DIR.

function(expect name actual wanted)
	if(NOT "${actual}" STREQUAL "${wanted}")
		message(FATAL_ERROR "${name}: got '${actual}', wanted '${wanted}'")
	endif()
endfunction()

macro(reset_layout)
	unset(RR_LAYOUT_FLAT CACHE)
	unset(RR_LAYOUT_FLAT)
	foreach(_v SYSCONFDIR DATADIR LOGDIR RUNDIR)
		unset(RR_INSTALL_${_v} CACHE)
		unset(RR_INSTALL_${_v})
	endforeach()
endmacro()

# The prefix "/" and the default prefix keep the system layout.
reset_layout()
set(CMAKE_INSTALL_PREFIX "/")
include(${SRC_DIR}/cmake/layout.cmake)
expect("root sysconfdir" "${RR_SYSCONFDIR}" "/etc/ratchet")
expect("root datadir" "${RR_DATADIR}" "/var/lib/ratchet")
expect("root logdir" "${RR_LOGDIR}" "/var/log/ratchet")
expect("root rundir" "${RR_RUNDIR}" "/var/run/ratchet")
expect("root extdir" "${RR_EXTDIR}" "/lib/extensions")

reset_layout()
set(CMAKE_INSTALL_PREFIX "/usr/local")
set(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT TRUE)
include(${SRC_DIR}/cmake/layout.cmake)
expect("default sysconfdir" "${RR_SYSCONFDIR}" "/usr/local/etc/ratchet")
expect("default datadir" "${RR_DATADIR}" "/usr/local/var/lib/ratchet")

# A later configure of the same build folder keeps the choice, though the prefix no longer looks
# like the default.
foreach(_v SYSCONFDIR DATADIR LOGDIR RUNDIR)
	unset(RR_INSTALL_${_v} CACHE)
	unset(RR_INSTALL_${_v})
endforeach()

set(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT FALSE)
include(${SRC_DIR}/cmake/layout.cmake)
expect("kept sysconfdir" "${RR_SYSCONFDIR}" "/usr/local/etc/ratchet")

# An explicit prefix gets the flat layout.
reset_layout()
set(CMAKE_INSTALL_PREFIX "/opt/rr/")
set(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT FALSE)
include(${SRC_DIR}/cmake/layout.cmake)
expect("flat sysconfdir" "${RR_SYSCONFDIR}" "/opt/rr/etc")
expect("flat datadir" "${RR_DATADIR}" "/opt/rr/var/data")
expect("flat logdir" "${RR_LOGDIR}" "/opt/rr/var")
expect("flat rundir" "${RR_RUNDIR}" "/opt/rr/var")

# An explicit /usr/local is a prefix too.
reset_layout()
set(CMAKE_INSTALL_PREFIX "/usr/local")
include(${SRC_DIR}/cmake/layout.cmake)
expect("explicit usr/local sysconfdir" "${RR_SYSCONFDIR}" "/usr/local/etc")

rr_join_prefix(abs "/opt/rr" "/srv/rr-data")
expect("absolute folder wins" "${abs}" "/srv/rr-data")

# A folder that starts with "~" is refused with a clear message.
execute_process(COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${SRC_DIR} -DRR_INSTALL_DATADIR=~/rr/data
	-DCMAKE_INSTALL_PREFIX=/usr/local -P ${SRC_DIR}/tests/checks/check_layout_tilde.cmake
	RESULT_VARIABLE _rc ERROR_VARIABLE _err)

if(_rc EQUAL 0 OR NOT _err MATCHES "does not expand")
	message(FATAL_ERROR "a '~' folder must be refused (exit ${_rc}): ${_err}")
endif()
