# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

# The client_abi check on main, where no baseline exists: writes one from rr_client.h into WORK,
# compares rr_client.h with it, then copies of it with one change each, so that a header the
# reader cannot follow fails here and not at the cut.
# Input: SRC_DIR, SIZES, HEADER, VERSION, WORK.

set(check ${SRC_DIR}/tests/client/check_client_abi.cmake)
set(baseline ${WORK}/rr_client.abi)
file(REMOVE_RECURSE ${WORK})
file(MAKE_DIRECTORY ${WORK})
set(fails "")

# run(<mode> <header> <out_var>): the check's exit code and output in <out_var>_rc, <out_var>.
function(run mode header out_var)
	execute_process(COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${SRC_DIR} -DSIZES=${SIZES}
		-DHEADER=${header} -DBASELINE=${baseline} -DVERSION=${VERSION} -DMODE=${mode} -P ${check}
		RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
	set(${out_var}_rc ${rc} PARENT_SCOPE)
	set(${out_var} "${out}${err}" PARENT_SCOPE)
endfunction()

run(write ${HEADER} w)

if(NOT w_rc EQUAL 0)
	message(FATAL_ERROR "client_abi_self: the baseline was not written:\n${w}")
endif()

file(READ ${baseline} base)

if(NOT base MATCHES "\nrrc_batch_t [0-9]+ " OR NOT base MATCHES "\nfunction rrc_connect ")
	message(FATAL_ERROR "client_abi_self: the baseline lacks rrc_batch_t or rrc_connect:\n${base}")
endif()

file(READ ${HEADER} header)
set(connect "rrc_status_t rrc_connect(const rrc_options_t *opts, rrc_conn_t **out);")
set(port "uint16_t rrc_peer_port(const rrc_conn_t *conn);")
set(seq "	uint64_t last_sequence;\n} rrc_batch_t;")

# edit(<case> <old> <new> <want: pass|fail> [<text the output holds>])
function(edit name old new want)
	string(FIND "${header}" "${old}" at)

	if(at EQUAL -1)
		set(fails "${fails}\n  ${name}: rr_client.h no longer has '${old}'" PARENT_SCOPE)
		return()
	endif()

	string(REPLACE "${old}" "${new}" text "${header}")
	file(WRITE ${WORK}/${name}.h "${text}")
	run(check ${WORK}/${name}.h c)

	if(want STREQUAL "pass" AND NOT c_rc EQUAL 0)
		set(fails "${fails}\n  ${name}: refused, want accepted:\n${c}" PARENT_SCOPE)
	elseif(want STREQUAL "fail" AND c_rc EQUAL 0)
		set(fails "${fails}\n  ${name}: accepted, want refused:\n${c}" PARENT_SCOPE)
	elseif(ARGC GREATER 4 AND NOT c MATCHES "${ARGV4}")
		set(fails "${fails}\n  ${name}: the output does not name '${ARGV4}':\n${c}" PARENT_SCOPE)
	endif()
endfunction()

edit(same "${connect}" "${connect}" pass "every public struct and function is as in")
edit(reflowed "${connect}"
	"/* a comment */\nrrc_status_t  rrc_connect( const rrc_options_t * opts,\n\t\trrc_conn_t ** out );"
	pass)
edit(added "${port}" "${port}\nrrc_status_t rrc_zz_added(rrc_conn_t *conn);" pass)
edit(changed "${connect}" "rrc_status_t rrc_connect(const rrc_options_t *opts, rrc_conn_t *out);"
	fail "rrc_connect\\(\\): declaration changed")
edit(gone "${port}" "" fail "rrc_peer_port\\(\\): in the")
edit(member "${seq}" "	uint64_t last_seq;\n} rrc_batch_t;" fail "rrc_batch_t: members changed")

# A call in a macro, on its #define line or on a continued line, is not a function of the library.
include(${SRC_DIR}/cmake/rr_client_abi.cmake)
set(macros "#define RRC_ZZ_ONE(c) rrc_zz_one(c);\n#define RRC_ZZ_TWO(c) \\\n\trrc_zz_two(c);")
string(REPLACE "${port}" "${macros}\n${port}" text "${header}")
file(WRITE ${WORK}/macro.h "${text}")
rr_client_abi_read_functions(${WORK}/macro.h macro_names macro)

if("rrc_zz_one" IN_LIST macro_names OR "rrc_zz_two" IN_LIST macro_names
		OR NOT "rrc_peer_port" IN_LIST macro_names)
	set(fails "${fails}\n  macro: read as functions: ${macro_names}")
endif()

if(fails)
	message(FATAL_ERROR "client_abi_self:${fails}")
endif()

message("client_abi_self: the baseline of rr_client.h and each rule as expected")
