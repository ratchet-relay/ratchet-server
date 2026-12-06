# SPDX-License-Identifier: AGPL-3.0-only

# The URI name of a node certificate, spiffe://<domain>/node/<host>:<port>, with the rules of
# rr_certgen node. rr_node_uri sets out to the URI, or err to a message that names the bad value.
function(rr_node_uri host port domain out err)
	set(${out} "" PARENT_SCOPE)
	set(${err} "" PARENT_SCOPE)
	string(LENGTH "${host}" _len)

	if(NOT domain MATCHES "^[A-Za-z0-9._-]+$")
		set(${err} "RR_KEYS_DOMAIN must be letters, digits . - _: '${domain}'" PARENT_SCOPE)
	elseif(NOT port MATCHES "^[1-9][0-9]?[0-9]?[0-9]?[0-9]?$" OR port GREATER 65535)
		set(${err} "RR_KEYS_NODE_PORT must be 1 to 65535: '${port}'" PARENT_SCOPE)
	elseif(_len EQUAL 0 OR _len GREATER 253)
		set(${err} "RR_KEYS_NODE_HOST must be 1 to 253 bytes (the DNS limit): ${_len} bytes"
			PARENT_SCOPE)
	elseif(host MATCHES ":")
		if(NOT host MATCHES "^[0-9A-Fa-f:.]+$" OR host STREQUAL "::")
			set(${err} "RR_KEYS_NODE_HOST is not an IPv6 node address: '${host}'" PARENT_SCOPE)
		else()
			set(${out} "spiffe://${domain}/node/[${host}]:${port}" PARENT_SCOPE)
		endif()
	elseif(NOT host MATCHES "^[A-Za-z0-9._-]+$" OR host STREQUAL "0.0.0.0")
		string(CONCAT _msg "RR_KEYS_NODE_HOST must be letters, digits . - _ or an IPv6 address, "
			"and not 0.0.0.0: '${host}'")
		set(${err} "${_msg}" PARENT_SCOPE)
	else()
		set(${out} "spiffe://${domain}/node/${host}:${port}" PARENT_SCOPE)
	endif()
endfunction()
