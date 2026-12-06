# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

# Checks the node certificate name that cmake --install makes, against the rules of rr_certgen node.
# Input: SRC_DIR.

include(${SRC_DIR}/cmake/node_uri.cmake)

function(expect_uri host port domain wanted)
	rr_node_uri("${host}" "${port}" "${domain}" uri err)

	if(NOT uri STREQUAL wanted OR err)
		message(FATAL_ERROR "${host} ${port} ${domain}: got '${uri}' (${err}), wanted '${wanted}'")
	endif()
endfunction()

function(expect_refused host port domain pattern)
	rr_node_uri("${host}" "${port}" "${domain}" uri err)

	if(uri OR NOT err MATCHES "${pattern}")
		message(FATAL_ERROR "'${host}' '${port}' '${domain}' must be refused with '${pattern}': "
			"got '${uri}' (${err})")
	endif()
endfunction()

expect_uri(localhost 7443 example.org "spiffe://example.org/node/localhost:7443")
expect_uri(node-2.rr_test 1 a.b "spiffe://a.b/node/node-2.rr_test:1")
expect_uri(::1 65535 example.org "spiffe://example.org/node/[::1]:65535")
string(REPEAT "a" 253 _long)
expect_uri(${_long} 7443 d "spiffe://d/node/${_long}:7443")

expect_refused("${_long}a" 7443 d "1 to 253 bytes.*254 bytes")
expect_refused("" 7443 d "1 to 253 bytes")
expect_refused(0.0.0.0 7443 d "not 0.0.0.0")
expect_refused(:: 7443 d "not an IPv6")
expect_refused(fe80::1%en0 7443 d "not an IPv6")
expect_refused("bad/host" 7443 d "RR_KEYS_NODE_HOST must be")
expect_refused(localhost 0 d "1 to 65535: '0'")
expect_refused(localhost 65536 d "1 to 65535")
expect_refused(localhost 07443 d "1 to 65535")
expect_refused(localhost 7443 "a/b" "RR_KEYS_DOMAIN")
expect_refused(localhost 7443 "" "RR_KEYS_DOMAIN")
