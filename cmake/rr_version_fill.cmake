# SPDX-License-Identifier: AGPL-3.0-only

# Puts the version text (rr_version.txt, from rr_version_string.cmake) into the files that
# rr_version_configure() staged with @RR_VERSION@ left in: man pages, pkg-config files and the
# build copies of the bash tools. Included by rr_version.cmake for the configure, and run with -P
# by the rr_version_files target on every build: the text carries the commit, which moves without
# a reconfigure.
# Input with -P: RR_TEXT_FILE, RR_LIST (one "staged|output|executable" line per file).

# rr_version_text(<out var> <text file>): the version text, or a fatal error when there is none.
function(rr_version_text out file)
	if(NOT EXISTS "${file}")
		message(FATAL_ERROR "${file} is missing: configure the build first")
	endif()

	file(STRINGS "${file}" text LIMIT_COUNT 1)

	if(NOT text MATCHES "^[0-9A-Za-z.+-]+$")
		message(FATAL_ERROR "${file} holds '${text}', not a version")
	endif()

	set(${out} "${text}" PARENT_SCOPE)
endfunction()

# rr_version_fill_one(<staged> <output> <executable 0|1> <text>): writes the output only when its
# content changes, so nothing that depends on it moves while the commit stays.
function(rr_version_fill_one staged output executable text)
	file(READ "${staged}" content)
	string(REPLACE "@RR_VERSION@" "${text}" content "${content}")

	if(EXISTS "${output}")
		file(READ "${output}" old)

		if(old STREQUAL content)
			return()
		endif()
	endif()

	file(WRITE "${output}" "${content}")

	if(executable)
		file(CHMOD "${output}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ
			GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
	endif()
endfunction()

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
	cmake_minimum_required(VERSION 3.20)
	rr_version_text(text "${RR_TEXT_FILE}")
	file(STRINGS "${RR_LIST}" lines)

	foreach(line IN LISTS lines)
		string(REPLACE "|" ";" fields "${line}")
		list(GET fields 0 staged)
		list(GET fields 1 output)
		list(GET fields 2 executable)
		rr_version_fill_one("${staged}" "${output}" ${executable} "${text}")
	endforeach()
endif()
