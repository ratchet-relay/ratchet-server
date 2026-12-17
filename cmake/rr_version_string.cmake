# SPDX-License-Identifier: AGPL-3.0-only

# Writes RR_OUT with RRC_BUILD_VERSION_STRING, the text rrc_version_string() returns:
#   release    "0.1.1"
#   patch-dev  "0.1.0-dev+<commit>"  a release branch after 0.1.0, before the next patch
#   dev        "0.1-dev+<commit>"    main, which grew from the 0.1 line
# Without git, or outside a git tree (a source archive), a dev build has no "+<commit>".
# Writes RR_TEXT_OUT with the same text alone on one line, for the files that are not C (man pages,
# pkg-config, the bash tools: rr_version_fill.cmake).
# Input: RR_SRC, RR_OUT, RR_TEXT_OUT, RR_MAJOR, RR_MINOR, RR_PATCH, RR_STAGE. Writes only when the
# text changed.

cmake_minimum_required(VERSION 3.20)

set(commit "")
find_program(git_exe git)

if(git_exe)
	# Only when RR_SRC is the top of the git tree: a source archive unpacked inside another
	# repository must not report that repository's commit.
	execute_process(COMMAND ${git_exe} -C ${RR_SRC} rev-parse --show-toplevel --short=12 HEAD
		OUTPUT_VARIABLE out RESULT_VARIABLE rc OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
	string(REPLACE "\n" ";" out "${out}")
	list(LENGTH out n)

	if(rc EQUAL 0 AND n EQUAL 2)
		list(GET out 0 top)
		list(GET out 1 hash)
		file(REAL_PATH "${RR_SRC}" src)
		file(REAL_PATH "${top}" top)

		if(top STREQUAL src AND hash MATCHES "^[0-9a-f]+$")
			set(commit "${hash}")
		endif()
	endif()
endif()

if(RR_STAGE STREQUAL "release")
	set(text "${RR_MAJOR}.${RR_MINOR}.${RR_PATCH}")
elseif(RR_STAGE STREQUAL "patch-dev")
	set(text "${RR_MAJOR}.${RR_MINOR}.${RR_PATCH}-dev")
elseif(RR_STAGE STREQUAL "dev")
	set(text "${RR_MAJOR}.${RR_MINOR}-dev")
else()
	message(FATAL_ERROR "RR_STAGE is '${RR_STAGE}': dev, patch-dev or release")
endif()

if(NOT RR_STAGE STREQUAL "release" AND commit)
	string(APPEND text "+${commit}")
endif()

set(content "/* Written by cmake/rr_version_string.cmake on every build: do not edit. */\n"
	"#define RRC_BUILD_VERSION_STRING \"${text}\"\n")
string(CONCAT content ${content})

# write_on_change(<file> <content>): leaves the file and its time alone when it already holds this.
function(write_on_change file content)
	if(EXISTS "${file}")
		file(READ "${file}" old)

		if(old STREQUAL content)
			return()
		endif()
	endif()

	file(WRITE "${file}" "${content}")
endfunction()

write_on_change("${RR_OUT}" "${content}")
write_on_change("${RR_TEXT_OUT}" "${text}\n")
