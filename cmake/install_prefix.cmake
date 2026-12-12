# SPDX-License-Identifier: AGPL-3.0-only

# For install-time code. cmake_install.cmake strips the trailing "/" of CMAKE_INSTALL_PREFIX, so
# the prefix "/" arrives as "", and joining "" with a relative folder would give a relative path.

# rr_install_prefix(<out>): the install prefix, "/" when CMake made it "".
function(rr_install_prefix out)
	set(_prefix "${CMAKE_INSTALL_PREFIX}")

	if(_prefix STREQUAL "")
		set(_prefix "/")
	endif()

	cmake_path(NORMAL_PATH _prefix)
	set(${out} "${_prefix}" PARENT_SCOPE)
endfunction()

# rr_install_path(<out> <dir>): <dir> under the install prefix; an absolute <dir> wins.
function(rr_install_path out dir)
	rr_install_prefix(_path)
	cmake_path(APPEND _path "${dir}")
	cmake_path(NORMAL_PATH _path)
	set(${out} "${_path}" PARENT_SCOPE)
endfunction()
