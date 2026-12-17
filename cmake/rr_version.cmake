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

set(RR_VERSION_STRING_FILE ${PROJECT_BINARY_DIR}/src/client/client_version_string.h)
set(RR_VERSION_STRING_ARGS
	-DRR_SRC=${PROJECT_SOURCE_DIR}
	-DRR_OUT=${RR_VERSION_STRING_FILE}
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
	BYPRODUCTS ${RR_VERSION_STRING_FILE}
	COMMENT "Version string of librr_client"
	VERBATIM)
