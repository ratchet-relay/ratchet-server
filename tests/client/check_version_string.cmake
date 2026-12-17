# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

# The text of rrc_version_string() in each stage (cmake/rr_version_string.cmake), with and without
# a git tree, and the same text in the file for man pages, pkg-config and the bash tools.
# Input: SRC_DIR, WORK_DIR.

function(expect stage src wanted)
	set(out "${WORK_DIR}/version_${stage}.h")
	set(text_out "${WORK_DIR}/version_${stage}.txt")
	file(REMOVE "${out}" "${text_out}")
	execute_process(COMMAND ${CMAKE_COMMAND} -DRR_SRC=${src} -DRR_OUT=${out}
		-DRR_TEXT_OUT=${text_out} -DRR_MAJOR=3
		-DRR_MINOR=4 -DRR_PATCH=5 -DRR_STAGE=${stage} -P ${SRC_DIR}/cmake/rr_version_string.cmake
		RESULT_VARIABLE rc)

	if(NOT rc EQUAL 0)
		message(FATAL_ERROR "${stage}: the script failed")
	endif()

	file(READ "${out}" text)

	if(NOT text MATCHES "#define RRC_BUILD_VERSION_STRING \"${wanted}\"\n")
		message(FATAL_ERROR "${stage} (${src}): wanted \"${wanted}\", got:\n${text}")
	endif()

	string(REGEX MATCH "\"([^\"]*)\"" ignored "${text}")
	set(in_header "${CMAKE_MATCH_1}")
	file(READ "${text_out}" in_text)

	if(NOT in_text STREQUAL "${in_header}\n")
		message(FATAL_ERROR "${stage} (${src}): the text file holds '${in_text}', the header "
			"'${in_header}'")
	endif()
endfunction()

find_program(git_exe git)

if(git_exe AND EXISTS "${SRC_DIR}/.git")
	set(c "\\+[0-9a-f]+")
	expect(dev "${SRC_DIR}" "3\\.4-dev${c}")
	expect(patch-dev "${SRC_DIR}" "3\\.4\\.5-dev${c}")
	expect(release "${SRC_DIR}" "3\\.4\\.5")
endif()

# Not a git tree, as a source archive: no commit.
file(MAKE_DIRECTORY "${WORK_DIR}/no_git")
expect(dev "${WORK_DIR}/no_git" "3\\.4-dev")
expect(patch-dev "${WORK_DIR}/no_git" "3\\.4\\.5-dev")
expect(release "${WORK_DIR}/no_git" "3\\.4\\.5")

execute_process(COMMAND ${CMAKE_COMMAND} -DRR_SRC=${SRC_DIR} -DRR_OUT=${WORK_DIR}/bad.h
	-DRR_TEXT_OUT=${WORK_DIR}/bad.txt -DRR_MAJOR=3 -DRR_MINOR=4 -DRR_PATCH=5 -DRR_STAGE=beta
	-P ${SRC_DIR}/cmake/rr_version_string.cmake RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)

if(rc EQUAL 0)
	message(FATAL_ERROR "stage beta was taken")
endif()

# rr_version_fill.cmake, as the rr_version_files target runs it: the text goes in, an executable
# keeps its mode, and a missing or bad version file stops the build.
set(fill ${SRC_DIR}/cmake/rr_version_fill.cmake)
file(WRITE ${WORK_DIR}/fill_text.txt "3.4-dev+0123abcd\n")
file(WRITE ${WORK_DIR}/fill_staged "v=@RR_VERSION@ @other@\n")
file(REMOVE ${WORK_DIR}/fill_out)
file(WRITE ${WORK_DIR}/fill_list.txt "${WORK_DIR}/fill_staged|${WORK_DIR}/fill_out|1\n")

function(fill text_file wanted_rc)
	execute_process(COMMAND ${CMAKE_COMMAND} -DRR_TEXT_FILE=${text_file}
		-DRR_LIST=${WORK_DIR}/fill_list.txt -P ${fill} RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)

	if(wanted_rc EQUAL 0 AND NOT rc EQUAL 0)
		message(FATAL_ERROR "fill with ${text_file} failed")
	elseif(NOT wanted_rc EQUAL 0 AND rc EQUAL 0)
		message(FATAL_ERROR "fill with ${text_file} was taken")
	endif()
endfunction()

fill(${WORK_DIR}/fill_text.txt 0)
file(READ ${WORK_DIR}/fill_out filled)

if(NOT filled STREQUAL "v=3.4-dev+0123abcd @other@\n")
	message(FATAL_ERROR "fill wrote '${filled}'")
endif()

execute_process(COMMAND test -x ${WORK_DIR}/fill_out RESULT_VARIABLE rc)

if(NOT rc EQUAL 0)
	message(FATAL_ERROR "fill did not make the executable output executable")
endif()

fill(${WORK_DIR}/fill_missing.txt 1)
file(WRITE ${WORK_DIR}/fill_bad.txt "3.4 dev\n")
fill(${WORK_DIR}/fill_bad.txt 1)
