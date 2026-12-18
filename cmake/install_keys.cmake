# SPDX-License-Identifier: AGPL-3.0-only

cmake_policy(VERSION 3.20)

# Runs at install time (cmake -P semantics inside install(CODE)). Creates a KEK and the mTLS files
# under <sysconfdir>/keys and <sysconfdir>/tls. It never overwrites a file that exists.
# Input: RR_KEYS_ETC (relative to the prefix), RR_KEYS_NODE_HOST, RR_KEYS_NODE_PORT,
# RR_KEYS_DOMAIN, RR_KEYS_DAYS, RR_KEYS_OPENSSL.

include(${CMAKE_CURRENT_LIST_DIR}/node_uri.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/install_prefix.cmake)

rr_install_path(_etc "${RR_KEYS_ETC}")
set(_etc "$ENV{DESTDIR}${_etc}")
set(_keys "${_etc}/keys")
set(_tls "${_etc}/tls")
set(_ca "${_tls}/ca")

function(rr_private_dir dir)
	file(MAKE_DIRECTORY "${dir}")
	file(CHMOD "${dir}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
endfunction()

function(rr_openssl)
	execute_process(COMMAND "${RR_KEYS_OPENSSL}" ${ARGN}
		RESULT_VARIABLE rc ERROR_VARIABLE err OUTPUT_QUIET)

	if(NOT rc EQUAL 0)
		message(FATAL_ERROR "openssl ${ARGN} failed: ${err}")
	endif()
endfunction()

# rr_make_ca(<name> <cn> <intermediates allowed below it>) writes ca/<name>.key and <name>.pem.
function(rr_make_ca name cn pathlen)
	if(EXISTS "${_tls}/${name}.pem" OR EXISTS "${_ca}/${name}.key")
		message(STATUS "Keeping existing CA ${name}")
		rr_check_ca_pathlen("${name}" "${pathlen}")
		return()
	endif()

	# Our own config: OpenSSL 1.1.1 would add its default v3_ca Basic Constraints to ours.
	set(_cnf "${_ca}/ca.cnf")
	file(WRITE "${_cnf}"
		"[req]\ndistinguished_name = dn\nx509_extensions = ca_ext\n[dn]\n"
		"[ca_ext]\nsubjectKeyIdentifier = hash\nauthorityKeyIdentifier = keyid:always\n")
	rr_openssl(req -x509 -config "${_cnf}" -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes
		-keyout "${_ca}/${name}.key" -out "${_tls}/${name}.pem" -subj "/CN=${cn}"
		-days "${RR_KEYS_DAYS}" -addext "basicConstraints=critical,CA:TRUE,pathlen:${pathlen}"
		-addext "keyUsage=critical,keyCertSign,cRLSign")
	file(REMOVE "${_cnf}")
	file(CHMOD "${_ca}/${name}.key" PERMISSIONS OWNER_READ OWNER_WRITE)
	rr_check_ca_one_basic_constraints("${name}")
	message(STATUS "Created CA ${_tls}/${name}.pem")
endfunction()

# Stops the install when a new CA does not have exactly one Basic Constraints extension.
function(rr_check_ca_one_basic_constraints name)
	execute_process(COMMAND "${RR_KEYS_OPENSSL}" x509 -in "${_tls}/${name}.pem" -noout -text
		RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)

	if(NOT rc EQUAL 0)
		message(FATAL_ERROR "openssl x509 -in ${_tls}/${name}.pem failed: ${err}")
	endif()

	string(REGEX MATCHALL "X509v3 Basic Constraints" _found "${out}")
	list(LENGTH _found _count)

	if(NOT _count EQUAL 1)
		message(FATAL_ERROR "The new CA ${_tls}/${name}.pem has ${_count} Basic Constraints "
			"extensions, not 1: OpenSSL 3.5 refuses it (RR_KEYS_OPENSSL = ${RR_KEYS_OPENSSL})")
	endif()
endfunction()

# Warns when a kept CA allows fewer intermediates below it than a new one would.
function(rr_check_ca_pathlen name pathlen)
	if(NOT EXISTS "${_tls}/${name}.pem")
		return()
	endif()

	execute_process(COMMAND "${RR_KEYS_OPENSSL}" x509 -in "${_tls}/${name}.pem" -noout
		-ext basicConstraints RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_QUIET)

	if(NOT rc EQUAL 0 OR NOT out MATCHES "pathlen:([0-9]+)")
		return()
	endif()

	if(CMAKE_MATCH_1 LESS pathlen)
		message(WARNING "The kept CA ${_tls}/${name}.pem has pathlen:${CMAKE_MATCH_1}, and a new "
			"one would have pathlen:${pathlen}: it allows fewer intermediate CAs below it, so "
			"rr_certgen intermediate refuses it. To replace it, see \"Replace a client CA that "
			"allows no intermediate\" in the README.")
	endif()
endfunction()

if(NOT RR_KEYS_OPENSSL)
	message(WARNING "No openssl program found: no keys were created")
	return()
endif()

rr_private_dir("${_keys}")
rr_private_dir("${_tls}")
rr_private_dir("${_ca}")

# The KEK is exactly 32 random bytes with mode 0600.
if(EXISTS "${_keys}/kek.bin")
	message(STATUS "Keeping existing ${_keys}/kek.bin")
else()
	rr_openssl(rand -out "${_keys}/kek.bin" 32)
	file(CHMOD "${_keys}/kek.bin" PERMISSIONS OWNER_READ OWNER_WRITE)
	message(STATUS "Created ${_keys}/kek.bin")
endif()

# The client CA allows one intermediate, for rr_certgen intermediate; the node CA allows none.
rr_make_ca(nodes-ca "rr node ca" 0)
rr_make_ca(clients-ca "rr client ca" 1)

# The certificate of this node, signed by the node CA, named by its address.
rr_node_uri("${RR_KEYS_NODE_HOST}" "${RR_KEYS_NODE_PORT}" "${RR_KEYS_DOMAIN}" _uri _err)

if(_err)
	message(FATAL_ERROR "${_err}")
endif()

if(EXISTS "${_tls}/server.pem" OR EXISTS "${_tls}/server.key")
	message(STATUS "Keeping existing ${_tls}/server.pem")
elseif(NOT EXISTS "${_ca}/nodes-ca.key")
	message(WARNING "No node CA key: no node certificate was created")
else()
	set(_ext "${_ca}/server.ext")
	file(WRITE "${_ext}"
		"basicConstraints=critical,CA:FALSE\n"
		"keyUsage=critical,digitalSignature\n"
		"extendedKeyUsage=serverAuth,clientAuth\n"
		"subjectAltName=URI:${_uri}\n")
	rr_openssl(req -new -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes
		-keyout "${_tls}/server.key" -out "${_ca}/server.csr"
		-subj "/CN=rr node ${RR_KEYS_NODE_HOST}")
	file(CHMOD "${_tls}/server.key" PERMISSIONS OWNER_READ OWNER_WRITE)
	rr_openssl(x509 -req -in "${_ca}/server.csr" -CA "${_tls}/nodes-ca.pem"
		-CAkey "${_ca}/nodes-ca.key" -CAcreateserial -out "${_tls}/server.pem"
		-days "${RR_KEYS_DAYS}" -extfile "${_ext}")
	file(REMOVE "${_ext}" "${_ca}/server.csr")
	message(STATUS "Created ${_tls}/server.pem for ${_uri}; rr_certgen node makes one for "
		"another address")
endif()
