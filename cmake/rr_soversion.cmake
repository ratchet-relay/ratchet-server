# SPDX-License-Identifier: AGPL-3.0-only

# rr_soversion(<version> <out>): the soname version of a library at <version> X.Y.Z: X.Y while X is
# 0, since a 0.x minor may change public structs, else X (RELEASING.md).
function(rr_soversion version out)
	if(NOT version MATCHES "^([0-9]+)\\.([0-9]+)\\.[0-9]+$")
		message(FATAL_ERROR "rr_soversion: '${version}' is not X.Y.Z")
	endif()

	if(CMAKE_MATCH_1 EQUAL 0)
		set(${out} "${CMAKE_MATCH_1}.${CMAKE_MATCH_2}" PARENT_SCOPE)
	else()
		set(${out} "${CMAKE_MATCH_1}" PARENT_SCOPE)
	endif()
endfunction()
