# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

# rr_soversion: the minor is in the soname while the major is 0, only the major from 1.0.
# Input: SRC_DIR.

include(${SRC_DIR}/cmake/rr_soversion.cmake)

set(bad "")

foreach(pair "0.1.0=0.1" "0.1.7=0.1" "0.2.0=0.2" "0.12.3=0.12" "1.0.0=1" "1.4.2=1" "2.5.1=2"
		"10.0.0=10")
	string(REPLACE "=" ";" pair "${pair}")
	list(GET pair 0 version)
	list(GET pair 1 want)
	rr_soversion(${version} got)

	if(NOT got STREQUAL want)
		list(APPEND bad "${version}: '${got}', want '${want}'")
	endif()
endforeach()

if(bad)
	list(JOIN bad "\n  " shown)
	message(FATAL_ERROR "rr_soversion:\n  ${shown}")
endif()

message("rr_soversion: every case as expected")
