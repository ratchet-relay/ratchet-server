# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

# A patch release of librr_client never changes the size or the members of a public struct, and
# never changes or removes a function (RELEASING.md). At the cut, MODE=write (the
# client_abi_baseline target) writes BASELINE on the release branch. MODE=check (ctest client_abi)
# compares this build with it and names every struct that changed, is new or is gone, and every
# function that changed or is gone; a new function is allowed. Without BASELINE (main) the test is
# skipped.
# Input: SRC_DIR, SIZES (the program that prints each sizeof), HEADER, BASELINE, VERSION (X.Y), MODE.

include(${SRC_DIR}/cmake/rr_client_abi.cmake)

execute_process(COMMAND ${SIZES} OUTPUT_VARIABLE out RESULT_VARIABLE rc)

if(NOT rc EQUAL 0)
	message(FATAL_ERROR "client_abi: ${SIZES} failed")
endif()

string(REPLACE "\n" ";" out_lines "${out}")

foreach(line IN LISTS out_lines)
	if(line MATCHES "^([a-z0-9_]+) ([0-9]+)$")
		set(size_${CMAKE_MATCH_1} ${CMAKE_MATCH_2})
	endif()
endforeach()

rr_client_abi_read(${HEADER} names body)
rr_client_abi_read_functions(${HEADER} fnames fn)

foreach(name IN LISTS names)
	if(NOT DEFINED size_${name})
		message(FATAL_ERROR "client_abi: no size for ${name}: build client_abi_sizes again")
	endif()
endforeach()

if(MODE STREQUAL "write")
	set(text "# The public structs of librr_client ${VERSION}: size and members, without comments,\n")
	string(APPEND text "# then its functions.\n")
	string(APPEND text "# Written at the cut by the client_abi_baseline target (RELEASING.md). Do not\n")
	string(APPEND text "# edit: every patch release of ${VERSION} keeps each line as it is.\n")
	string(APPEND text "version ${VERSION}\npointer ${size_pointer}\n")

	foreach(name IN LISTS names)
		rr_client_abi_decode(members "${body_${name}}")
		string(APPEND text "${name} ${size_${name}} ${members}\n")
	endforeach()

	foreach(name IN LISTS fnames)
		rr_client_abi_decode(decl "${fn_${name}}")
		string(APPEND text "function ${name} ${decl}\n")
	endforeach()

	file(WRITE "${BASELINE}" "${text}")
	message(STATUS "client_abi: wrote ${BASELINE}")
	return()
endif()

if(NOT EXISTS "${BASELINE}")
	message("client_abi: skipped: no ${BASELINE}, so not a release branch")
	return()
endif()

file(READ "${BASELINE}" text)
rr_client_abi_encode(text "${text}")
string(REPLACE "\n" ";" lines "${text}")
set(base_names "")
set(base_fnames "")
set(base_version "")
set(base_pointer "")

foreach(line IN LISTS lines)
	if(line MATCHES "^#" OR line STREQUAL "")
		continue()
	elseif(line MATCHES "^version ([0-9]+\\.[0-9]+)$")
		set(base_version ${CMAKE_MATCH_1})
	elseif(line MATCHES "^pointer ([0-9]+)$")
		set(base_pointer ${CMAKE_MATCH_1})
	elseif(line MATCHES "^function (rrc_[a-z0-9_]+) (.*)$")
		list(APPEND base_fnames ${CMAKE_MATCH_1})
		set(base_fn_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
	elseif(line MATCHES "^([a-z0-9_]+) ([0-9]+) (.*)$")
		list(APPEND base_names ${CMAKE_MATCH_1})
		set(base_size_${CMAKE_MATCH_1} ${CMAKE_MATCH_2})
		set(base_body_${CMAKE_MATCH_1} "${CMAKE_MATCH_3}")
	else()
		rr_client_abi_decode(shown "${line}")
		message(FATAL_ERROR "client_abi: ${BASELINE}: a line it does not know: ${shown}")
	endif()
endforeach()

if(NOT base_version STREQUAL VERSION)
	message(FATAL_ERROR "client_abi: the baseline is for ${base_version}, this build is ${VERSION}: "
		"a new release branch writes its own at the cut (RELEASING.md)")
endif()

if(NOT base_pointer STREQUAL size_pointer)
	message("client_abi: skipped: the baseline has ${base_pointer}-byte pointers, this build "
		"${size_pointer}")
	return()
endif()

set(bad "")

foreach(name IN LISTS base_names)
	if(NOT name IN_LIST names)
		list(APPEND bad "${name}: in the ${VERSION} baseline, gone from rr_client.h")
		continue()
	endif()

	if(NOT base_size_${name} STREQUAL size_${name})
		list(APPEND bad "${name}: ${base_size_${name}} bytes in ${VERSION}, ${size_${name}} now")
	endif()

	if(NOT base_body_${name} STREQUAL body_${name})
		rr_client_abi_decode(was "${base_body_${name}}")
		rr_client_abi_decode(now "${body_${name}}")
		string(REPLACE ";" "@" was "${was}")
		string(REPLACE ";" "@" now "${now}")
		list(APPEND bad "${name}: members changed\n    ${VERSION}: ${was}\n    now: ${now}")
	endif()
endforeach()

foreach(name IN LISTS names)
	if(NOT name IN_LIST base_names)
		list(APPEND bad "${name}: new since ${VERSION}")
	endif()
endforeach()

foreach(name IN LISTS base_fnames)
	if(NOT name IN_LIST fnames)
		list(APPEND bad "${name}(): in the ${VERSION} baseline, gone from rr_client.h")
	elseif(NOT base_fn_${name} STREQUAL fn_${name})
		rr_client_abi_decode(was "${base_fn_${name}}")
		rr_client_abi_decode(now "${fn_${name}}")
		string(REPLACE ";" "@" was "${was}")
		string(REPLACE ";" "@" now "${now}")
		list(APPEND bad "${name}(): declaration changed\n    ${VERSION}: ${was}\n    now: ${now}")
	endif()
endforeach()

if(bad)
	list(JOIN bad "\n  " shown)
	string(REPLACE "@" ";" shown "${shown}")
	message(FATAL_ERROR "client_abi: a patch release of ${VERSION} keeps every public struct and "
		"function of rr_client.h as it is, and may add functions (RELEASING.md). A change to one is "
		"the next minor release.\n  ${shown}")
endif()

message("client_abi: every public struct and function is as in ${VERSION}")
