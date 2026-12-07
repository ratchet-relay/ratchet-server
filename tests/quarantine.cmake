# SPDX-License-Identifier: AGPL-3.0-only

# Tests that gating CI skips (ctest -LE quarantine) and the nightly flake hunt still runs and
# reports. The owner adds an entry below the functions; each names its bug and goes with the fix.
# Every tests/<dir>/CMakeLists.txt ends with rr_apply_quarantine(); rr_check_quarantine() then
# fails the configure when an entry matched no test.

function(rr_quarantine test bug)
	set_property(GLOBAL APPEND PROPERTY RR_QUARANTINE_WANTED ${test})
	message(STATUS "Quarantined ${test} (${bug})")
endfunction()

# if(TEST) and set_property(TEST) see only the tests of the current directory.
function(rr_apply_quarantine)
	get_property(wanted GLOBAL PROPERTY RR_QUARANTINE_WANTED)

	foreach(test IN LISTS wanted)
		if(TEST ${test})
			set_property(TEST ${test} APPEND PROPERTY LABELS quarantine)
			set_property(GLOBAL APPEND PROPERTY RR_QUARANTINE_DONE ${test})
		endif()
	endforeach()
endfunction()

function(rr_check_quarantine)
	get_property(wanted GLOBAL PROPERTY RR_QUARANTINE_WANTED)
	get_property(done GLOBAL PROPERTY RR_QUARANTINE_DONE)

	foreach(test IN LISTS wanted)
		if(NOT test IN_LIST done)
			message(FATAL_ERROR "quarantine: no test named ${test}, or its directory does not call "
				"rr_apply_quarantine()")
		endif()
	endforeach()
endfunction()

# Entries: rr_quarantine(<test> <bug>), for example rr_quarantine(server_client.seek B99).
