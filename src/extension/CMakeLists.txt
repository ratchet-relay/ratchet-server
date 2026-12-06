# SPDX-License-Identifier: AGPL-3.0-only

add_library(RatchetExt::abi INTERFACE IMPORTED)
set_target_properties(RatchetExt::abi PROPERTIES
	INTERFACE_INCLUDE_DIRECTORIES "${PROJECT_SOURCE_DIR}/include")

set(RR_EXT_PREFIX_OVERRIDE "${CMAKE_INSTALL_PREFIX}")
include(${PROJECT_BINARY_DIR}/tools/RatchetExtConfig.cmake)

set(RR_EXT_SYMCHECK "${PROJECT_SOURCE_DIR}/tools/rr_ext_symcheck.cmake")

add_subdirectory(rr_protobuf)
