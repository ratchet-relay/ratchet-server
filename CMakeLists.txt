# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)
project(ratchet_relay VERSION 0.1.0 LANGUAGES C)

# The build stage, which the versions report (RELEASING.md): dev on main, patch-dev on a release
# branch. A release build passes -DRR_VERSION_STAGE=release (image.yml, for a version tag); no
# commit says release. release.yml refuses to tag a commit whose VERSION is not the tag.
set(RR_VERSION_BRANCH_STAGE dev)

option(RR_BUILD_TESTS "Build the unit tests" ON)
option(RR_WERROR "Treat warnings as errors" ON)
option(RR_TEST_HOOKS "Compile the test-only switches of the server. Never for production" OFF)
option(RR_BENCH "Build rr_bench and the counters it reads" OFF)
option(RR_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(RR_PACKAGE "Build for a .deb or .rpm (cmake/package.cmake): no rpath in the tools" OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
	set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(CheckCSourceCompiles)

check_c_source_compiles("
#ifdef __STDC_NO_ATOMICS__
#error no atomics
#endif
#include <stdatomic.h>
int main(void) { _Atomic int x = 0; return x; }
" RR_HAVE_ATOMICS)

if(NOT RR_HAVE_ATOMICS)
	message(FATAL_ERROR "The compiler needs C11 atomics")
endif()

find_package(Threads REQUIRED)
if(APPLE AND NOT DEFINED OPENSSL_ROOT_DIR AND NOT DEFINED ENV{OPENSSL_ROOT_DIR})
	# Homebrew's plain "openssl" is 4.x, which the version check below refuses.
	find_program(RR_BREW brew)

	if(RR_BREW)
		execute_process(COMMAND "${RR_BREW}" --prefix openssl@3
			OUTPUT_VARIABLE RR_BREW_OPENSSL3 OUTPUT_STRIP_TRAILING_WHITESPACE
			RESULT_VARIABLE RR_BREW_RESULT ERROR_QUIET)

		if(RR_BREW_RESULT EQUAL 0 AND EXISTS "${RR_BREW_OPENSSL3}/include/openssl/ssl.h")
			set(OPENSSL_ROOT_DIR "${RR_BREW_OPENSSL3}")
		endif()
	endif()
endif()

find_package(OpenSSL 3.5 REQUIRED)

# CI tests 3.5 to 3.x only; 4.x is refused until a CI job builds and tests against it.
if(OPENSSL_VERSION VERSION_GREATER_EQUAL 4.0)
	message(FATAL_ERROR "OpenSSL ${OPENSSL_VERSION} (${OPENSSL_INCLUDE_DIR}) is not supported: "
		"the build needs OpenSSL 3.5 to 3.x, the versions CI tests. Set OPENSSL_ROOT_DIR to an "
		"OpenSSL 3 (on macOS: -DOPENSSL_ROOT_DIR=\"$(brew --prefix openssl@3)\").")
endif()

message(STATUS "OpenSSL ${OPENSSL_VERSION} (${OPENSSL_INCLUDE_DIR})")

set(RR_WARNINGS
	-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wstrict-prototypes
	-Wmissing-prototypes -Wvla -Wcast-qual -Wformat=2)

if(RR_WERROR)
	list(APPEND RR_WARNINGS -Werror)
endif()

set(RR_SANITIZE_FLAGS "")

if(RR_SANITIZE)
	# UBSan goes on after a finding by default, and the test would pass.
	set(RR_SANITIZE_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined
		-fno-omit-frame-pointer)
endif()

add_library(raft_vendored STATIC
	third_party/raft/src/raft_log.c
	third_party/raft/src/raft_node.c
	third_party/raft/src/raft_server.c
	third_party/raft/src/raft_server_properties.c)

target_include_directories(raft_vendored PRIVATE third_party/raft/include)
set_target_properties(raft_vendored PROPERTIES C_EXTENSIONS ON)
target_compile_options(raft_vendored PRIVATE ${RR_SANITIZE_FLAGS})

add_library(rr_flags INTERFACE)
target_include_directories(rr_flags INTERFACE ${PROJECT_SOURCE_DIR}/include)
target_compile_definitions(rr_flags INTERFACE _POSIX_C_SOURCE=200809L)
include(cmake/rr_version.cmake)
include(cmake/rr_soversion.cmake)
rr_soversion(${PROJECT_VERSION} RR_CLIENT_SOVERSION)

if(RR_TEST_HOOKS)
	target_compile_definitions(rr_flags INTERFACE RR_TEST_HOOKS=1)
elseif(RR_BUILD_TESTS)
	message(WARNING
		"RR_TEST_HOOKS is OFF: the tests that need the test-only switches of the server are not "
		"built or are skipped. To run every test, configure a build folder of its own with "
		"-DRR_TEST_HOOKS=ON. Never install a build that has RR_TEST_HOOKS=ON.")
endif()

if(RR_BENCH)
	target_compile_definitions(rr_flags INTERFACE RR_BENCH=1)
endif()

target_compile_options(rr_flags INTERFACE ${RR_WARNINGS} ${RR_SANITIZE_FLAGS})
target_link_options(rr_flags INTERFACE ${RR_SANITIZE_FLAGS})

include(cmake/layout.cmake)
# A rule that names no component belongs to the server package (cmake/package.cmake).
set(CMAKE_INSTALL_DEFAULT_COMPONENT_NAME server)

add_subdirectory(src/core)
add_subdirectory(src/platform)
add_subdirectory(src/crypto)
add_subdirectory(src/format)
add_subdirectory(src/config)
add_subdirectory(src/storage)
add_subdirectory(src/consensus)
add_subdirectory(src/txn)
add_subdirectory(src/net)
add_subdirectory(src/abi)
add_subdirectory(src/server)
add_subdirectory(src/client)

add_library(rrcore INTERFACE)
target_link_libraries(rrcore INTERFACE
	rr_core rr_platform rr_crypto rr_format rr_config rr_storage rr_consensus rr_txn rr_net rr_abi rr_server
	OpenSSL::Crypto OpenSSL::SSL)

add_executable(rrd src/server/main.c src/server/extinfo.c)
target_link_libraries(rrd PRIVATE rrcore rr_cli_args)

include(cmake/install.cmake)
include(cmake/package.cmake)
add_subdirectory(src/cli)

if(RR_BENCH)
	add_subdirectory(src/bench)
endif()

add_subdirectory(tools)
add_subdirectory(man)
add_subdirectory(src/extension)

if(RR_BUILD_TESTS)
	enable_testing()
	add_subdirectory(tests)
endif()

add_custom_target(distclean
	COMMAND ${CMAKE_COMMAND} -E rm -rf
		${PROJECT_SOURCE_DIR}/CMakeFiles
		${PROJECT_SOURCE_DIR}/tests/CMakeFiles
	COMMAND ${CMAKE_COMMAND} -E rm -f
		${PROJECT_SOURCE_DIR}/CMakeCache.txt
		${PROJECT_SOURCE_DIR}/cmake_install.cmake
		${PROJECT_SOURCE_DIR}/CTestTestfile.cmake
		${PROJECT_SOURCE_DIR}/compile_commands.json
		${PROJECT_SOURCE_DIR}/Makefile
		${PROJECT_SOURCE_DIR}/tests/Makefile
		${PROJECT_SOURCE_DIR}/tests/cmake_install.cmake
		${PROJECT_SOURCE_DIR}/tests/CTestTestfile.cmake
	COMMENT "Removing generated CMake files from the source tree"
	VERBATIM)
