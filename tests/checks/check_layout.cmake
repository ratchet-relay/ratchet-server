# Checks that the install layout gives clean absolute folders for several prefixes.
# Input: SRC_DIR.

function(expect name actual wanted)
	if(NOT "${actual}" STREQUAL "${wanted}")
		message(FATAL_ERROR "${name}: got '${actual}', wanted '${wanted}'")
	endif()
endfunction()

set(CMAKE_INSTALL_PREFIX "/")
include(${SRC_DIR}/cmake/layout.cmake)
expect("root sysconfdir" "${RR_SYSCONFDIR}" "/etc/ratchet")
expect("root datadir" "${RR_DATADIR}" "/var/lib/ratchet")
expect("root logdir" "${RR_LOGDIR}" "/var/log/ratchet")
expect("root rundir" "${RR_RUNDIR}" "/var/run/ratchet")
expect("root extdir" "${RR_EXTDIR}" "/lib/extensions")

set(CMAKE_INSTALL_PREFIX "/usr/local")
include(${SRC_DIR}/cmake/layout.cmake)
expect("usr/local sysconfdir" "${RR_SYSCONFDIR}" "/usr/local/etc/ratchet")
expect("usr/local datadir" "${RR_DATADIR}" "/usr/local/var/lib/ratchet")

set(CMAKE_INSTALL_PREFIX "/opt/rr/")
include(${SRC_DIR}/cmake/layout.cmake)
expect("trailing slash logdir" "${RR_LOGDIR}" "/opt/rr/var/log/ratchet")

rr_join_prefix(abs "/opt/rr" "/srv/rr-data")
expect("absolute folder wins" "${abs}" "/srv/rr-data")

# A folder that starts with "~" is refused with a clear message.
execute_process(COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${SRC_DIR} -DRR_INSTALL_DATADIR=~/rr/data
	-DCMAKE_INSTALL_PREFIX=/usr/local -P ${SRC_DIR}/tests/checks/check_layout_tilde.cmake
	RESULT_VARIABLE _rc ERROR_VARIABLE _err)

if(_rc EQUAL 0 OR NOT _err MATCHES "does not expand")
	message(FATAL_ERROR "a '~' folder must be refused (exit ${_rc}): ${_err}")
endif()
