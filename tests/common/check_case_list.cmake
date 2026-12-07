# SPDX-License-Identifier: AGPL-3.0-only

# Fails when the case table of EXE (its --list output) differs from WANT, the comma-separated
# names that rr_add_case_tests read from the source.
execute_process(COMMAND "${EXE}" --list RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)

if(NOT rc EQUAL 0)
	message(FATAL_ERROR "${EXE} --list failed (${rc}): ${err}")
endif()

# A case name is one line of [a-z_0-9]; other lines (a closing "ok") are not cases.
string(REPLACE "\n" ";" lines "${out}")
set(names "")

foreach(line IN LISTS lines)
	if(line MATCHES "^[a-z_0-9]+$")
		list(APPEND names "${line}")
	endif()
endforeach()

string(JOIN "," have ${names})

if(NOT have STREQUAL WANT)
	message(FATAL_ERROR "the cases of ${EXE} differ from the registered tests:\n"
		"binary:     ${have}\nregistered: ${WANT}")
endif()
