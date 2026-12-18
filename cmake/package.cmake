# SPDX-License-Identifier: AGPL-3.0-only

# Linux packages. Install components: server (rrd, tools, extensions, config, man pages, docs),
# client (librr_client), protobuf (librr_protobuf), devel (headers, pkg-config, the .so links, the
# extension kit). internal (static libraries, server headers) and layout (empty folders) go in no
# package. Presets: cmake/package_deb.cmake, cmake/package_rpm.cmake.
include(${PROJECT_SOURCE_DIR}/cmake/package_check.cmake)

rr_package_check(_rr_package_err)

if(_rr_package_err)
	message(FATAL_ERROR "${_rr_package_err}")
endif()
