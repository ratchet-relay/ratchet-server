# SPDX-License-Identifier: AGPL-3.0-only

# rr_add_case_tests(<prefix> <target> <source>) adds one test <prefix>.<case> for each
# RRT_CASE(<case>) or RRT_HOOK_CASE(<case>) line of <source> (see tests/common/testcase.h). Each
# test runs in its own working folder. <prefix>.case_list fails when the binary lists other cases
# than the source lines, so a table entry this parser misses cannot go unrun. The test names are
# returned in <prefix>_CASE_TESTS.
function(rr_add_case_tests prefix target source)
	set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
	file(STRINGS "${source}" lines REGEX "^[ \t]*RRT_(HOOK_)?CASE\\(")
	set(tests "")
	set(names "")

	foreach(line IN LISTS lines)
		if(NOT line MATCHES "^[ \t]*RRT_(HOOK_)?CASE\\(([a-z_0-9]+)\\),[ \t]*$")
			message(FATAL_ERROR "${source}: a case entry must be one line, RRT_CASE(name): ${line}")
		endif()

		set(name "${CMAKE_MATCH_2}")
		set(dir "${CMAKE_CURRENT_BINARY_DIR}/cases/${prefix}.${name}")
		file(MAKE_DIRECTORY "${dir}")
		add_test(NAME ${prefix}.${name} COMMAND ${target} ${name} WORKING_DIRECTORY "${dir}")
		set_tests_properties(${prefix}.${name} PROPERTIES SKIP_RETURN_CODE 77)
		list(APPEND tests ${prefix}.${name})
		list(APPEND names ${name})
	endforeach()

	if(NOT tests)
		message(FATAL_ERROR "${source} has no RRT_CASE lines")
	endif()

	string(JOIN "," want ${names})
	set(dir "${CMAKE_CURRENT_BINARY_DIR}/cases/${prefix}.case_list")
	file(MAKE_DIRECTORY "${dir}")
	add_test(NAME ${prefix}.case_list
		COMMAND ${CMAKE_COMMAND} -DEXE=$<TARGET_FILE:${target}> -DWANT=${want}
			-P ${PROJECT_SOURCE_DIR}/tests/common/check_case_list.cmake
		WORKING_DIRECTORY "${dir}")
	set(${prefix}_CASE_TESTS ${tests} PARENT_SCOPE)
endfunction()
