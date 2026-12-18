# SPDX-License-Identifier: AGPL-3.0-only

# Reads the public structs of rr_client.h for the client_abi check (RELEASING.md): every
# "typedef struct name {" at the start of a line, up to "} name_t;" at the start of a line. Sets
# <names_var> to the typedef names, in header order, and <prefix>_<name> to the members of each,
# without comments and with whitespace collapsed. Inside CMake lists ';' is kept as '@' and
# brackets as '<' '>'; rr_client_abi_decode gives the text back.
function(rr_client_abi_read header names_var prefix)
	file(READ "${header}" text)
	rr_client_abi_encode(text "${text}")
	string(REPLACE "\n" ";" lines "${text}")
	set(names "")
	set(open "")

	foreach(line IN LISTS lines)
		if(open STREQUAL "")
			if(line MATCHES "^typedef struct ([a-z0-9_]+) {[ \t]*$")
				set(open "${CMAKE_MATCH_1}")
				set(body "")
			endif()
		elseif(line MATCHES "^} ([a-z0-9_]+)@[ \t]*$")
			set(name "${CMAKE_MATCH_1}")

			if(NOT name STREQUAL "${open}_t")
				message(FATAL_ERROR "rr_client.h: typedef struct ${open} is named ${name}")
			endif()

			string(REGEX REPLACE "/\\*([^*]|\\*+[^*/])*\\*+/" " " body "${body}")
			string(REGEX REPLACE "[ \t]+" " " body "${body}")
			string(STRIP "${body}" body)
			list(APPEND names "${name}")
			set(${prefix}_${name} "${body}" PARENT_SCOPE)
			set(open "")
		else()
			string(REGEX REPLACE "//.*$" "" line "${line}")
			string(APPEND body " ${line}")
		endif()
	endforeach()

	if(NOT open STREQUAL "")
		message(FATAL_ERROR "rr_client.h: typedef struct ${open} has no end")
	endif()

	set(${names_var} "${names}" PARENT_SCOPE)
endfunction()

# Reads the functions of rr_client.h: every declaration of an rrc_ function outside a struct or an
# enum, without comments and preprocessor lines, with whitespace dropped next to ( ) , * and
# collapsed elsewhere, so that a reflow or a comment does not change it. Sets <names_var> to the
# function names, in header order, and <prefix>_<name> to each declaration, encoded as above.
function(rr_client_abi_read_functions header names_var prefix)
	file(READ "${header}" text)
	rr_client_abi_encode(text "${text}")
	string(REGEX REPLACE "/\\*([^*]|\\*+[^*/])*\\*+/" " " text "${text}")
	# A line that ends in a backslash ends in "\\;" here, so a continued macro stays one element.
	string(REPLACE "\n" ";" lines "${text}")
	set(code "")

	foreach(line IN LISTS lines)
		if(NOT line MATCHES "^[ \t]*#")
			string(APPEND code " ${line}")
		endif()
	endforeach()

	string(REGEX REPLACE "[ \t]+" " " code "${code}")
	string(REGEX MATCHALL "[^@{}]*rrc_[a-z0-9_]+ *\\([^@{}]*\\) *@" decls "${code}")
	set(names "")

	foreach(decl IN LISTS decls)
		string(REGEX REPLACE " *([(),*]) *" "\\1" decl "${decl}")
		string(STRIP "${decl}" decl)
		string(REGEX MATCH "rrc_[a-z0-9_]+\\(" name "${decl}")
		string(REPLACE "(" "" name "${name}")
		list(APPEND names "${name}")
		set(${prefix}_${name} "${decl}" PARENT_SCOPE)
	endforeach()

	set(${names_var} "${names}" PARENT_SCOPE)
endfunction()

function(rr_client_abi_encode out text)
	string(REPLACE "[" "<" text "${text}")
	string(REPLACE "]" ">" text "${text}")
	string(REPLACE ";" "@" text "${text}")
	set(${out} "${text}" PARENT_SCOPE)
endfunction()

function(rr_client_abi_decode out text)
	string(REPLACE "<" "[" text "${text}")
	string(REPLACE ">" "]" text "${text}")
	string(REPLACE "@" ";" text "${text}")
	set(${out} "${text}" PARENT_SCOPE)
endfunction()
