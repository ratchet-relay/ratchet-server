# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

# The text of rrc_version_string() in each stage (cmake/rr_version_string.cmake), with and without
# a git tree. Input: SRC_DIR, WORK_DIR.

function(expect stage src wanted)
	set(out "${WORK_DIR}/version_${stage}.h")
	file(REMOVE "${out}")
	execute_process(COMMAND ${CMAKE_COMMAND} -DRR_SRC=${src} -DRR_OUT=${out} -DRR_MAJOR=3
		-DRR_MINOR=4 -DRR_PATCH=5 -DRR_STAGE=${stage} -P ${SRC_DIR}/cmake/rr_version_string.cmake
		RESULT_VARIABLE rc)

	if(NOT rc EQUAL 0)
		message(FATAL_ERROR "${stage}: the script failed")
	endif()

	file(READ "${out}" text)

	if(NOT text MATCHES "#define RRC_BUILD_VERSION_STRING \"${wanted}\"\n")
		message(FATAL_ERROR "${stage} (${src}): wanted \"${wanted}\", got:\n${text}")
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
	-DRR_MAJOR=3 -DRR_MINOR=4 -DRR_PATCH=5 -DRR_STAGE=beta
	-P ${SRC_DIR}/cmake/rr_version_string.cmake RESULT_VARIABLE rc OUTPUT_QUIET ERROR_QUIET)

if(rc EQUAL 0)
	message(FATAL_ERROR "stage beta was taken")
endif()
