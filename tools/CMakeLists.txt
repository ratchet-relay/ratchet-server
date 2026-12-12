# SPDX-License-Identifier: AGPL-3.0-only

include(CMakePackageConfigHelpers)

set(RR_EXT_PKG_DIR ${RR_INSTALL_LIBDIR}/cmake/RatchetExt)

# Paths in the package file follow the package file, so a moved install still works.
if(IS_ABSOLUTE "${RR_INSTALL_LIBDIR}")
	set(RR_EXT_PREFIX_LINE "set(_rr_prefix \"${CMAKE_INSTALL_PREFIX}\")")
else()
	string(REPLACE "/" ";" _rr_segments "${RR_INSTALL_LIBDIR}")
	list(LENGTH _rr_segments _rr_depth)
	math(EXPR _rr_depth "${_rr_depth} + 2")
	string(REPEAT "../" ${_rr_depth} _rr_up)
	set(RR_EXT_PREFIX_LINE
		"get_filename_component(_rr_prefix \"\${CMAKE_CURRENT_LIST_DIR}/${_rr_up}\" ABSOLUTE)")
endif()

function(rr_dir_expr out dir)
	if(IS_ABSOLUTE "${dir}")
		set(${out} "${dir}" PARENT_SCOPE)
	else()
		set(${out} "\${_rr_prefix}/${dir}" PARENT_SCOPE)
	endif()
endfunction()

rr_dir_expr(RR_EXT_INCLUDE_EXPR "${RR_INSTALL_INCLUDEDIR}")
rr_dir_expr(RR_EXT_DIR_EXPR "${RR_INSTALL_EXTDIR}")
rr_dir_expr(RR_EXT_BIN_EXPR "${RR_INSTALL_BINDIR}")

configure_file(${CMAKE_CURRENT_SOURCE_DIR}/RatchetExtConfig.cmake.in
	${CMAKE_CURRENT_BINARY_DIR}/RatchetExtConfig.cmake @ONLY)

write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/RatchetExtConfigVersion.cmake
	VERSION ${PROJECT_VERSION} COMPATIBILITY SameMinorVersion)

install(FILES
	${CMAKE_CURRENT_BINARY_DIR}/RatchetExtConfig.cmake
	${CMAKE_CURRENT_BINARY_DIR}/RatchetExtConfigVersion.cmake
	${CMAKE_CURRENT_SOURCE_DIR}/rr_ext_symcheck.cmake
	DESTINATION ${RR_EXT_PKG_DIR} COMPONENT devel)

# The script takes the install prefix, so it is made at install time, as rr.conf.example is.
install(CODE "
	cmake_policy(VERSION 3.20)
	set(RR_TOOLS_BINDIR \"${RR_INSTALL_BINDIR}\")
	set(RR_TOOLS_PKGDIR \"${RR_EXT_PKG_DIR}\")
	set(RR_TOOLS_EXTDIR \"${RR_INSTALL_EXTDIR}\")
	set(RR_TOOLS_SYSCONFDIR \"${RR_INSTALL_SYSCONFDIR}\")
	set(RR_TOOLS_VERSION \"${PROJECT_VERSION}\")
	set(RR_TOOLS_SOURCE \"${CMAKE_CURRENT_SOURCE_DIR}/ratchetize.in\")
" COMPONENT devel)
install(SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/install_ratchetize.cmake COMPONENT devel)

# Each bash tool gets the shared option parser pasted in at @RR_CLI_SH@.
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/cli_common.sh RR_CLI_SH)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/cli_common.sh)

# rr_certgen bakes the config folder of the install. The build copy uses the configure-time prefix.
set(RR_SYSCONF_DIR "${RR_SYSCONFDIR}")

set(RR_VERSION "${PROJECT_VERSION}")

# The node host limit of the script is the one constant in core/limits.h.
file(STRINGS ${PROJECT_SOURCE_DIR}/include/ratchet/core/limits.h RR_NODE_HOST_MAX
	REGEX "^#define RR_NODE_HOST_MAX [0-9]+u$")
string(REGEX REPLACE "^#define RR_NODE_HOST_MAX ([0-9]+)u$" "\\1" RR_NODE_HOST_MAX
	"${RR_NODE_HOST_MAX}")

if(NOT RR_NODE_HOST_MAX MATCHES "^[0-9]+$")
	message(FATAL_ERROR "RR_NODE_HOST_MAX not found in include/ratchet/core/limits.h")
endif()

configure_file(${CMAKE_CURRENT_SOURCE_DIR}/rr_certgen.in ${CMAKE_CURRENT_BINARY_DIR}/rr_certgen @ONLY
	FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
		WORLD_READ WORLD_EXECUTE)

install(CODE "
	cmake_policy(VERSION 3.20)
	set(RR_CERTGEN_BINDIR \"${RR_INSTALL_BINDIR}\")
	set(RR_CERTGEN_SYSCONFDIR \"${RR_INSTALL_SYSCONFDIR}\")
	set(RR_CERTGEN_VERSION \"${PROJECT_VERSION}\")
	set(RR_CERTGEN_HOST_MAX \"${RR_NODE_HOST_MAX}\")
	set(RR_CERTGEN_SOURCE \"${CMAKE_CURRENT_SOURCE_DIR}/rr_certgen.in\")
")
install(SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/install_rr_certgen.cmake)

# rr_ctl bakes the config folder and the program folder of the install. The build copy uses the
# configure-time prefix.
set(RR_BIN_DIR "${RR_BINDIR}")
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/rr_ctl.in ${CMAKE_CURRENT_BINARY_DIR}/rr_ctl @ONLY
	FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
		WORLD_READ WORLD_EXECUTE)

install(CODE "
	cmake_policy(VERSION 3.20)
	set(RR_CTL_BINDIR \"${RR_INSTALL_BINDIR}\")
	set(RR_CTL_SYSCONFDIR \"${RR_INSTALL_SYSCONFDIR}\")
	set(RR_CTL_VERSION \"${PROJECT_VERSION}\")
	set(RR_CTL_SOURCE \"${CMAKE_CURRENT_SOURCE_DIR}/rr_ctl.in\")
")
install(SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/install_rr_ctl.cmake)
