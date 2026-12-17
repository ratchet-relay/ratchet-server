# SPDX-License-Identifier: AGPL-3.0-only

# The version of librr_client, from the project VERSION and RR_VERSION_STAGE (RELEASING.md).
#
# rr_client_version.h is written at configure time, so a configured tree has it before anything is
# built: the numbers and the dev flag change only with CMakeLists.txt, which reconfigures. The
# version string has the commit, which moves without a reconfigure, so every build writes it again
# (rr_version_string.cmake writes only when it changed, and nothing recompiles otherwise).

if(NOT RR_VERSION_BRANCH_STAGE MATCHES "^(dev|patch-dev)$")
	message(FATAL_ERROR "RR_VERSION_BRANCH_STAGE is '${RR_VERSION_BRANCH_STAGE}': dev or patch-dev")
endif()

# The release source archive carries cmake/rr_release_stage (release.yml adds it); a git checkout
# never does, so a commit can still not say release.
set(rr_release_marker ${PROJECT_SOURCE_DIR}/cmake/rr_release_stage)

if(EXISTS ${rr_release_marker})
	if(EXISTS ${PROJECT_SOURCE_DIR}/.git)
		message(FATAL_ERROR "${rr_release_marker} is in a git checkout: only the release source "
			"archive has it. Delete it.")
	endif()

	file(STRINGS ${rr_release_marker} rr_release_marker_text LIMIT_COUNT 2)

	if(NOT rr_release_marker_text STREQUAL "release")
		message(FATAL_ERROR "${rr_release_marker} holds '${rr_release_marker_text}': release")
	endif()
endif()

# Only a release build sets RR_VERSION_STAGE, and only to release; any other build takes the stage
# of its branch.
if(DEFINED CACHE{RR_VERSION_STAGE} AND NOT "$CACHE{RR_VERSION_STAGE}" STREQUAL "")
	if(NOT "$CACHE{RR_VERSION_STAGE}" STREQUAL "release")
		message(FATAL_ERROR "-DRR_VERSION_STAGE='$CACHE{RR_VERSION_STAGE}': only release may be "
			"given; the branch's stage is RR_VERSION_BRANCH_STAGE in CMakeLists.txt")
	endif()

	set(RR_VERSION_STAGE release)
elseif(EXISTS ${rr_release_marker})
	set(RR_VERSION_STAGE release)
else()
	set(RR_VERSION_STAGE ${RR_VERSION_BRANCH_STAGE})
endif()

message(STATUS "librr_client version ${PROJECT_VERSION}, stage ${RR_VERSION_STAGE}")

# rrc_version() packs major in bits 16-30, minor in 8-15 and patch in 0-7; bit 31 is the dev flag.
if(PROJECT_VERSION_MAJOR GREATER 32767 OR PROJECT_VERSION_MINOR GREATER 255
		OR PROJECT_VERSION_PATCH GREATER 255)
	message(FATAL_ERROR "VERSION ${PROJECT_VERSION} does not fit rrc_version(): major up to "
		"32767, minor and patch up to 255")
endif()

if(RR_VERSION_STAGE STREQUAL "release")
	set(RRC_VERSION_DEV 0)
else()
	set(RRC_VERSION_DEV 1)
endif()

set(RR_VERSION_INCLUDE_DIR ${PROJECT_BINARY_DIR}/include)
configure_file(${PROJECT_SOURCE_DIR}/cmake/rr_client_version.h.in
	${RR_VERSION_INCLUDE_DIR}/ratchet/client/rr_client_version.h @ONLY)
target_include_directories(rr_flags INTERFACE ${RR_VERSION_INCLUDE_DIR})

set(RR_VERSION_STRING_DIR ${PROJECT_BINARY_DIR}/src/client)
set(RR_VERSION_STRING_FILE ${RR_VERSION_STRING_DIR}/client_version_string.h)
set(RR_VERSION_TEXT_FILE ${PROJECT_BINARY_DIR}/rr_version.txt)
set(RR_VERSION_STRING_ARGS
	-DRR_SRC=${PROJECT_SOURCE_DIR}
	-DRR_OUT=${RR_VERSION_STRING_FILE}
	-DRR_TEXT_OUT=${RR_VERSION_TEXT_FILE}
	-DRR_MAJOR=${PROJECT_VERSION_MAJOR}
	-DRR_MINOR=${PROJECT_VERSION_MINOR}
	-DRR_PATCH=${PROJECT_VERSION_PATCH}
	-DRR_STAGE=${RR_VERSION_STAGE}
	-P ${PROJECT_SOURCE_DIR}/cmake/rr_version_string.cmake)

execute_process(COMMAND ${CMAKE_COMMAND} ${RR_VERSION_STRING_ARGS} RESULT_VARIABLE rr_version_rc)

if(NOT rr_version_rc EQUAL 0)
	message(FATAL_ERROR "rr_version_string.cmake failed")
endif()

add_custom_target(rr_version_string
	COMMAND ${CMAKE_COMMAND} ${RR_VERSION_STRING_ARGS}
	BYPRODUCTS ${RR_VERSION_STRING_FILE} ${RR_VERSION_TEXT_FILE}
	COMMENT "Version string of librr_client"
	VERBATIM)

# The files that show the version but are not compiled: rr_version_configure() stages each one at
# configure time, and rr_version_files puts the text in on every build.
include(${PROJECT_SOURCE_DIR}/cmake/rr_version_fill.cmake)
set(RR_VERSION_FILL_LIST ${PROJECT_BINARY_DIR}/rr_version_fill.txt)
file(WRITE ${RR_VERSION_FILL_LIST} "")

# rr_version_configure(<input> <output> [EXECUTABLE]): configure_file(@ONLY) with @RR_VERSION@ the
# version text of the build, which rr_version_files keeps current.
function(rr_version_configure input output)
	cmake_parse_arguments(arg "EXECUTABLE" "" "" ${ARGN})
	string(MD5 key "${output}")
	set(staged ${PROJECT_BINARY_DIR}/rr_version_fill/${key})
	set(RR_VERSION "@RR_VERSION@")
	configure_file(${input} ${staged} @ONLY)

	set(executable 0)

	if(arg_EXECUTABLE)
		set(executable 1)
	endif()

	file(APPEND ${RR_VERSION_FILL_LIST} "${staged}|${output}|${executable}\n")
	rr_version_text(text ${RR_VERSION_TEXT_FILE})
	rr_version_fill_one(${staged} ${output} ${executable} "${text}")
endfunction()

add_custom_target(rr_version_files ALL
	COMMAND ${CMAKE_COMMAND} -DRR_TEXT_FILE=${RR_VERSION_TEXT_FILE}
		-DRR_LIST=${RR_VERSION_FILL_LIST} -P ${PROJECT_SOURCE_DIR}/cmake/rr_version_fill.cmake
	COMMENT "Version text in man pages, pkg-config files and bash tools"
	VERBATIM)
add_dependencies(rr_version_files rr_version_string)
