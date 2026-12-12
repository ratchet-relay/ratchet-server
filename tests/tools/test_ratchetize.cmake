# SPDX-License-Identifier: AGPL-3.0-only

cmake_minimum_required(VERSION 3.20)

file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}/here")

set(PREFIX "${WORK_DIR}/prefix")

function(run expect_rc dir)
	execute_process(COMMAND ${ARGN} WORKING_DIRECTORY "${dir}"
		RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)

	if(expect_rc STREQUAL "0" AND NOT rc EQUAL 0)
		message(FATAL_ERROR "failed (${rc}): ${ARGN}\n${out}\n${err}")
	elseif(NOT expect_rc STREQUAL "0" AND rc EQUAL 0)
		message(FATAL_ERROR "should have failed: ${ARGN}")
	endif()

	set(RUN_OUT "${out}${err}" PARENT_SCOPE)
endfunction()

run(0 "${WORK_DIR}" ${CMAKE_COMMAND} --install "${BUILD_DIR}" --prefix "${PREFIX}" --component devel)

set(tool "${PREFIX}/bin/ratchetize")

if(NOT EXISTS "${tool}")
	message(FATAL_ERROR "ratchetize was not installed")
endif()

# Bad calls write nothing.
run(2 "${WORK_DIR}/here" ${tool})
run(1 "${WORK_DIR}/here" ${tool} Bad-Name)
run(1 "${WORK_DIR}/here" ${tool} 1abc)
run(1 "${WORK_DIR}/here" ${tool} rr_mine)
run(1 "${WORK_DIR}/here" ${tool} --hooks=bogus my_ext)
run(1 "${WORK_DIR}/here" ${tool} --hooks=commit,after_nothing my_ext)

file(GLOB leftovers "${WORK_DIR}/here/*")

if(leftovers)
	message(FATAL_ERROR "a refused call wrote files: ${leftovers}")
endif()

# The default is the current folder.
run(0 "${WORK_DIR}/here" ${tool} my_ext)

foreach(f CMakeLists.txt my_ext.h my_ext.c README.md .gitignore)
	if(NOT EXISTS "${WORK_DIR}/here/${f}")
		message(FATAL_ERROR "missing ${f}")
	endif()
endforeach()

# A second call refuses and leaves the files alone.
file(READ "${WORK_DIR}/here/my_ext.c" before)
run(1 "${WORK_DIR}/here" ${tool} my_ext)
file(READ "${WORK_DIR}/here/my_ext.c" after)

if(NOT before STREQUAL after)
	message(FATAL_ERROR "an existing file was changed")
endif()

# An explicit path is used, and made when missing.
run(0 "${WORK_DIR}" ${tool} other_ext "${WORK_DIR}/elsewhere/deep")

if(NOT EXISTS "${WORK_DIR}/elsewhere/deep/other_ext.c")
	message(FATAL_ERROR "the path was not used")
endif()

set(configure_args -B build -DCMAKE_C_COMPILER=${C_COMPILER})

if(OSX_SYSROOT)
	list(APPEND configure_args -DCMAKE_OSX_SYSROOT=${OSX_SYSROOT})
endif()

run(0 "${WORK_DIR}/here" ${CMAKE_COMMAND} ${configure_args})
run(0 "${WORK_DIR}/here" ${CMAKE_COMMAND} --build build)
run(0 "${WORK_DIR}/here" ${CMAKE_COMMAND} --install build)

if(NOT RUN_OUT MATCHES "extension = my_ext[.]so")
	message(FATAL_ERROR "the install did not print the load line:\n${RUN_OUT}")
endif()

file(GLOB installed "${PREFIX}/lib/extensions/my_ext.*")
list(LENGTH installed n)

if(NOT n EQUAL 1)
	message(FATAL_ERROR "module not installed: ${installed}")
endif()

run(0 "${WORK_DIR}" ${LOADER} "${installed}")

if(NOT RUN_OUT MATCHES "my_ext successfully loaded" OR NOT RUN_OUT MATCHES "my_ext successfully unloaded")
	message(FATAL_ERROR "the skeleton does not log its load and unload:\n${RUN_OUT}")
endif()

# The build refuses a module that calls raw system functions, unless that is allowed.
run(0 "${WORK_DIR}" ${tool} --hooks=none rawcalls "${WORK_DIR}/raw")
file(APPEND "${WORK_DIR}/raw/rawcalls.c"
	"\n#include <stdlib.h>\n#include <stdio.h>\n"
	"void *rawcalls_alloc(size_t n)\n{\n\tFILE *f = fopen(\"x\", \"r\");\n"
	"\tvoid *p = malloc(n);\n\tfree(f);\n\treturn p;\n}\n")
run(0 "${WORK_DIR}/raw" ${CMAKE_COMMAND} ${configure_args})
run(1 "${WORK_DIR}/raw" ${CMAKE_COMMAND} --build build)

foreach(sym malloc free fopen)
	if(NOT RUN_OUT MATCHES "raw system functions:[^\n]*${sym}")
		message(FATAL_ERROR "the symbol check did not name ${sym}:\n${RUN_OUT}")
	endif()
endforeach()

if(RUN_OUT MATCHES "raw system functions:[^\n]*(printf|strlen|memcpy)")
	message(FATAL_ERROR "the symbol check named an allowed function:\n${RUN_OUT}")
endif()

run(0 "${WORK_DIR}/raw" ${CMAKE_COMMAND} ${configure_args} -DRR_EXT_ALLOW_RAW_SYMBOLS=ON)
run(0 "${WORK_DIR}/raw" ${CMAKE_COMMAND} --build build)

# The bare skeleton has no hooks.
file(READ "${WORK_DIR}/here/my_ext.c" bare)

if(bare MATCHES "hook_" OR bare MATCHES "register_hooks")
	message(FATAL_ERROR "the bare skeleton has hooks")
endif()

# Every hook of the API is in the table of ratchetize.
run(0 "${WORK_DIR}" ${tool} --list-hooks)
set(listing "${RUN_OUT}")
file(READ "${SRC_DIR}/include/ratchet/abi/rr_ext_hooks.h" hooks_h)
string(REGEX MATCHALL "rr_ext_[a-z_]+_fn [a-z_]+" fields "${hooks_h}")
list(LENGTH fields field_count)

if(field_count LESS 15)
	message(FATAL_ERROR "found only ${field_count} hook fields in rr_ext_hooks.h")
endif()

foreach(field IN LISTS fields)
	string(REGEX REPLACE "^.* " "" hook "${field}")

	if(NOT listing MATCHES "[ ]${hook}(\n| )")
		message(FATAL_ERROR "ratchetize does not know the hook ${hook}")
	endif()
endforeach()

# A hook list picks the stubs. A category and a single name can be mixed.
set(hooked "${WORK_DIR}/hooked")
run(0 "${WORK_DIR}" ${tool} --hooks=commit,after_flush hooked "${hooked}")
file(READ "${hooked}/hooked.c" src)

foreach(h before_commit after_commit after_flush)
	if(NOT src MATCHES "static [a-z]+ hook_${h}\\(" OR NOT src MATCHES "\\.${h} = hook_${h},")
		message(FATAL_ERROR "missing hook ${h}")
	endif()
endforeach()

foreach(h before_accept on_txn_begin after_detach)
	if(src MATCHES "hook_${h}")
		message(FATAL_ERROR "unexpected hook ${h}")
	endif()
endforeach()

run(0 "${hooked}" ${CMAKE_COMMAND} ${configure_args})
run(0 "${hooked}" ${CMAKE_COMMAND} --build build)
run(0 "${hooked}" ${CMAKE_COMMAND} --install build)
file(GLOB hooked_so "${PREFIX}/lib/extensions/hooked.*")
run(0 "${WORK_DIR}" ${LOADER} "${hooked_so}")

# All hooks compile as made, and with the settings comments removed.
set(everything "${WORK_DIR}/everything")
run(0 "${WORK_DIR}" ${tool} --hooks=all everything "${everything}")

execute_process(COMMAND sed -e "/^[/][*]$/d" -e "/^[*][/]$/d" "${everything}/everything.c"
	OUTPUT_FILE "${everything}/live.c" RESULT_VARIABLE sed_rc)

if(NOT sed_rc EQUAL 0)
	message(FATAL_ERROR "sed failed")
endif()

set(syntax_args -std=c11 -Wall -Wextra -Wpedantic -Werror -fsyntax-only -I${PREFIX}/include)

if(OSX_SYSROOT)
	list(APPEND syntax_args -isysroot ${OSX_SYSROOT})
endif()

foreach(file everything.c live.c)
	run(0 "${everything}" ${C_COMPILER} ${syntax_args} ${file})
endforeach()

# --clean removes the cmake files and keeps the sources and the installed module.
file(WRITE "${WORK_DIR}/here/CMakeCache.txt" "stray\n")
file(MAKE_DIRECTORY "${WORK_DIR}/here/CMakeFiles")
file(MAKE_DIRECTORY "${WORK_DIR}/here/cmake-build-debug")
file(WRITE "${WORK_DIR}/here/cmake-build-debug/CMakeCache.txt" "stray\n")

# The find_package line is stale and the file has a line of the developer: --clean writes it again.
file(READ "${WORK_DIR}/here/CMakeLists.txt" cml)
string(REGEX REPLACE "find_package[(]RatchetExt[^\n]*" "find_package(RatchetExt REQUIRED HINTS \"/old/place\")"
	stale "${cml}")
file(WRITE "${WORK_DIR}/here/CMakeLists.txt" "${stale}# my own line\n")
run(0 "${WORK_DIR}/here" ${tool} --clean)

if(NOT RUN_OUT MATCHES "again from the template")
	message(FATAL_ERROR "--clean did not refresh CMakeLists.txt:\n${RUN_OUT}")
endif()

file(READ "${WORK_DIR}/here/CMakeLists.txt" cml_after)

if(NOT cml_after MATCHES "HINTS \"${PREFIX}/lib/cmake/RatchetExt\"" OR cml_after MATCHES "/old/place"
	OR cml_after MATCHES "# my own line")
	message(FATAL_ERROR "--clean changed CMakeLists.txt in a wrong way:\n${cml_after}")
endif()

foreach(f build CMakeCache.txt CMakeFiles cmake-build-debug)
	if(EXISTS "${WORK_DIR}/here/${f}")
		message(FATAL_ERROR "--clean left ${f}")
	endif()
endforeach()

foreach(f CMakeLists.txt my_ext.h my_ext.c README.md .gitignore)
	if(NOT EXISTS "${WORK_DIR}/here/${f}")
		message(FATAL_ERROR "--clean removed ${f}")
	endif()
endforeach()

file(GLOB still "${PREFIX}/lib/extensions/my_ext.*")

if(NOT still)
	message(FATAL_ERROR "--clean removed the installed module")
endif()

# A build folder with no CMakeCache.txt is not ours: keep it. A folder with no CMakeLists.txt fails.
file(MAKE_DIRECTORY "${WORK_DIR}/here/build")
file(WRITE "${WORK_DIR}/here/build/notes.txt" "keep\n")
run(0 "${WORK_DIR}/here" ${tool} --clean)

if(NOT EXISTS "${WORK_DIR}/here/build/notes.txt")
	message(FATAL_ERROR "--clean removed a folder that is not a cmake build")
endif()

if(NOT RUN_OUT MATCHES "is current")
	message(FATAL_ERROR "a second --clean should find CMakeLists.txt current:\n${RUN_OUT}")
endif()

# A CMakeLists.txt that ratchetize did not write is left alone.
file(WRITE "${WORK_DIR}/foreign/CMakeLists.txt" "project(foreign)\n")
run(0 "${WORK_DIR}/foreign" ${tool} --clean)
file(READ "${WORK_DIR}/foreign/CMakeLists.txt" foreign)

if(NOT foreign STREQUAL "project(foreign)\n" OR NOT RUN_OUT MATCHES "left alone")
	message(FATAL_ERROR "--clean touched a foreign CMakeLists.txt:\n${RUN_OUT}")
endif()

run(1 "${WORK_DIR}/elsewhere" ${tool} --clean)
run(1 "${WORK_DIR}/here" ${tool} --clean --hooks=all)
run(2 "${WORK_DIR}/here" ${tool} --clean one two)

# An extension installed outside the standard folder is listed by its absolute path.
set(other_args ${configure_args} -DRR_EXTENSION_DIR=${WORK_DIR}/ext_elsewhere)
run(0 "${WORK_DIR}/elsewhere/deep" ${CMAKE_COMMAND} ${other_args})
run(0 "${WORK_DIR}/elsewhere/deep" ${CMAKE_COMMAND} --build build)
run(0 "${WORK_DIR}/elsewhere/deep" ${CMAKE_COMMAND} --install build)

if(NOT RUN_OUT MATCHES "extension = ${WORK_DIR}/ext_elsewhere/other_ext[.]so")
	message(FATAL_ERROR "no absolute extension line:\n${RUN_OUT}")
endif()

# --register: rr.conf follows an extension that is installed in the standard folder.
file(COPY "${RRD}" DESTINATION "${PREFIX}/bin"
	FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
		WORLD_READ WORLD_EXECUTE)
file(MAKE_DIRECTORY "${PREFIX}/${SYSCONFDIR}")
configure_file("${CONF_EXAMPLE}" "${PREFIX}/${SYSCONFDIR}/rr.conf.example" COPYONLY)
set(conf "${PREFIX}/${SYSCONFDIR}/rr.conf.example")

set(confext "${WORK_DIR}/confext")
run(0 "${WORK_DIR}" ${tool} confext "${confext}")
execute_process(COMMAND sed -e "/^[/][*]$/d" -e "/^[*][/]$/d" "${confext}/confext.c"
	OUTPUT_FILE "${confext}/live.c" RESULT_VARIABLE sed_rc)
file(RENAME "${confext}/live.c" "${confext}/confext.c")
run(0 "${confext}" ${CMAKE_COMMAND} ${configure_args})
run(0 "${confext}" ${CMAKE_COMMAND} --build build)

# The first install adds the extension and the settings: a default as a value, none as a comment.
run(0 "${confext}" ${CMAKE_COMMAND} --install build)
file(READ "${conf}" text1)

foreach(pattern "\nextension = confext[.]so\n" "\n[[]ext[.]confext[]]\n" "\nenabled = true\n"
	"\ninterval_ms = 1000\n" "\n# label =\n")
	if(NOT text1 MATCHES "${pattern}")
		message(FATAL_ERROR "rr.conf.example lacks ${pattern}:\n${text1}")
	endif()
endforeach()

if(text1 MATCHES "\nlabel =")
	message(FATAL_ERROR "a setting with no default must be a comment")
endif()

if(EXISTS "${PREFIX}/${SYSCONFDIR}/rr.conf.bak" OR EXISTS "${conf}.bak")
	message(FATAL_ERROR "a copy was made when no line was removed")
endif()

# A second install changes nothing.
run(0 "${confext}" ${CMAKE_COMMAND} --install build)
file(READ "${conf}" text2)

if(NOT text1 STREQUAL text2 OR NOT RUN_OUT MATCHES "up to date")
	message(FATAL_ERROR "a second install changed rr.conf.example:\n${RUN_OUT}")
endif()

# A value that does not fit its type stops the install before the module is copied.
file(REMOVE "${PREFIX}/lib/extensions/confext.so")
string(REPLACE "\ninterval_ms = 1000\n" "\ninterval_ms = abc\n" broken "${text1}")
file(WRITE "${conf}" "${broken}")
run(1 "${confext}" ${CMAKE_COMMAND} --install build)

if(EXISTS "${PREFIX}/lib/extensions/confext.so")
	message(FATAL_ERROR "the module was copied although rr.conf does not fit")
endif()

if(NOT RUN_OUT MATCHES "interval_ms")
	message(FATAL_ERROR "the error does not name the setting:\n${RUN_OUT}")
endif()

if(NOT RUN_OUT MATCHES "rr\\.conf\\.example line [0-9]+: interval_ms is not a valid")
	message(FATAL_ERROR "the error does not give the file and line:\n${RUN_OUT}")
endif()

file(READ "${conf}" still_broken)

if(NOT still_broken STREQUAL broken)
	message(FATAL_ERROR "a failed install changed rr.conf.example")
endif()

# A fitting value is kept. A key that the extension does not declare is removed, with a copy.
string(REPLACE "\ninterval_ms = abc\n" "\ninterval_ms = 5000\n" fixed "${broken}")
string(REPLACE "[ext.confext]\n" "[ext.confext]\nold_key = 1\n" fixed "${fixed}")
file(WRITE "${conf}" "${fixed}")
run(0 "${confext}" ${CMAKE_COMMAND} --install build)
file(READ "${conf}" text3)
file(READ "${conf}.bak" backup)

if(NOT text3 MATCHES "\ninterval_ms = 5000\n" OR text3 MATCHES "old_key" OR NOT backup MATCHES "old_key")
	message(FATAL_ERROR "the stale key was not removed with a copy:\n${text3}")
endif()

if(NOT RUN_OUT MATCHES "removed from")
	message(FATAL_ERROR "the removal was not reported:\n${RUN_OUT}")
endif()

# A mistake outside [ext.confext] is a warning: the section is still checked and the install goes on.
string(REGEX REPLACE "\ntime_index_interval_ms = [^\n]*\n" "\ntime_index_interval_ms = abc\n"
	outside "${text3}")

if(outside STREQUAL text3)
	message(FATAL_ERROR "the config has no time_index_interval_ms line to break")
endif()

file(REMOVE "${PREFIX}/lib/extensions/confext.so")
file(WRITE "${conf}" "${outside}")
run(0 "${confext}" ${CMAKE_COMMAND} --install build)

if(NOT EXISTS "${PREFIX}/lib/extensions/confext.so")
	message(FATAL_ERROR "a mistake outside the section stopped the install:\n${RUN_OUT}")
endif()

if(NOT RUN_OUT MATCHES "rr\\.conf\\.example line [0-9]+: invalid value for: time_index_interval_ms[^\n]*a warning")
	message(FATAL_ERROR "the mistake outside the section was not shown as a warning:\n${RUN_OUT}")
endif()

# With a mistake outside, a bad value in the section still stops the install.
string(REPLACE "\ninterval_ms = 5000\n" "\ninterval_ms = abc\n" both "${outside}")
file(REMOVE "${PREFIX}/lib/extensions/confext.so")
file(WRITE "${conf}" "${both}")
run(1 "${confext}" ${CMAKE_COMMAND} --install build)

if(EXISTS "${PREFIX}/lib/extensions/confext.so" OR NOT RUN_OUT MATCHES "interval_ms is not a valid")
	message(FATAL_ERROR "a bad value with a mistake outside was installed:\n${RUN_OUT}")
endif()

# A section that breaks a config rule (a repeated setting) stops the install.
string(REPLACE "\ninterval_ms = 5000\n" "\ninterval_ms = 5000\ninterval_ms = 6000\n" repeated "${text3}")
file(WRITE "${conf}" "${repeated}")
run(1 "${confext}" ${CMAKE_COMMAND} --install build)

if(EXISTS "${PREFIX}/lib/extensions/confext.so" OR NOT RUN_OUT MATCHES "repeated setting")
	message(FATAL_ERROR "a section with a repeated setting was installed:\n${RUN_OUT}")
endif()

file(WRITE "${conf}" "${text3}")
run(0 "${confext}" ${CMAKE_COMMAND} --install build)

# A conf that cannot be written gives the changes to make by hand, and the install goes on.
execute_process(COMMAND id -u OUTPUT_VARIABLE uid OUTPUT_STRIP_TRAILING_WHITESPACE)

if(NOT uid STREQUAL "0")
	string(REPLACE "[ext.confext]\n" "[ext.confext]\nold_key = 1\n" locked "${text3}")
	file(WRITE "${conf}" "${locked}")
	file(CHMOD "${conf}" PERMISSIONS OWNER_READ GROUP_READ WORLD_READ)
	run(0 "${confext}" ${CMAKE_COMMAND} --install build)
	file(CHMOD "${conf}" PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)

	if(NOT RUN_OUT MATCHES "cannot write")
		message(FATAL_ERROR "a conf that cannot be written was not reported:\n${RUN_OUT}")
	endif()

	file(READ "${conf}" still_locked)

	if(NOT still_locked STREQUAL locked)
		message(FATAL_ERROR "a conf that cannot be written was changed")
	endif()
endif()

# rr.conf is used when it exists, and the example is left alone.
file(READ "${conf}" example_now)
file(WRITE "${PREFIX}/${SYSCONFDIR}/rr.conf" "${text3}")
string(REPLACE "[ext.confext]\n" "[ext.confext]\nold_key = 1\n" with_stale "${text3}")
file(WRITE "${PREFIX}/${SYSCONFDIR}/rr.conf" "${with_stale}")
run(0 "${confext}" ${CMAKE_COMMAND} --install build)
file(READ "${PREFIX}/${SYSCONFDIR}/rr.conf" rr_conf_now)
file(READ "${conf}" example_after)

if(rr_conf_now MATCHES "old_key" OR NOT example_after STREQUAL example_now)
	message(FATAL_ERROR "rr.conf was not preferred to rr.conf.example")
endif()

# An extension in another folder leaves rr.conf alone.
file(READ "${PREFIX}/${SYSCONFDIR}/rr.conf" before_other)
run(0 "${WORK_DIR}/elsewhere/deep" ${CMAKE_COMMAND} --install build)
file(READ "${PREFIX}/${SYSCONFDIR}/rr.conf" after_other)

if(NOT before_other STREQUAL after_other)
	message(FATAL_ERROR "an extension in another folder changed rr.conf")
endif()

# A new skeleton ignores the backups of the update mode.
file(READ "${WORK_DIR}/here/.gitignore" new_ignore)

if(NOT new_ignore MATCHES "[*][.]bak\n" OR NOT new_ignore MATCHES "[*][.]bak[.][*]\n")
	message(FATAL_ERROR ".gitignore does not ignore the backups:\n${new_ignore}")
endif()

# --hooks on an existing extension adds the hooks to the source, never removes a line, keeps a
# backup and writes CMakeLists.txt again.
set(upd "${WORK_DIR}/upd")
run(0 "${WORK_DIR}" ${tool} upd_ext "${upd}")
file(READ "${upd}/upd_ext.c" upd_src)
string(REPLACE "*ctx = self;" "*ctx = self; /* custom line */" upd_src "${upd_src}")
file(WRITE "${upd}/upd_ext.c" "${upd_src}")
file(READ "${upd}/upd_ext.c" upd_before)
file(APPEND "${upd}/CMakeLists.txt" "# my own line\n")

run(0 "${WORK_DIR}" ${tool} --hooks=commit upd_ext "${upd}")

if(NOT RUN_OUT MATCHES "upd_ext.c.bak")
	message(FATAL_ERROR "the update did not name its backup:\n${RUN_OUT}")
endif()

file(READ "${upd}/upd_ext.c" upd_after)

foreach(h before_commit after_commit)
	if(NOT upd_after MATCHES "static [a-z]+ hook_${h}\\(" OR NOT upd_after MATCHES "\\.${h} = hook_${h},")
		message(FATAL_ERROR "the update did not add ${h}")
	endif()
endforeach()

string(FIND "${upd_after}" "/* custom line */" at)

if(at EQUAL -1)
	message(FATAL_ERROR "the update lost a line of the developer")
endif()

file(READ "${upd}/upd_ext.c.bak" upd_bak)

if(NOT upd_bak STREQUAL upd_before)
	message(FATAL_ERROR "the backup is not the old source")
endif()

run(1 "${WORK_DIR}" diff "${upd}/upd_ext.c.bak" "${upd}/upd_ext.c")

if(RUN_OUT MATCHES "(^|\n)<")
	message(FATAL_ERROR "the update removed or changed a line:\n${RUN_OUT}")
endif()

file(READ "${upd}/CMakeLists.txt" upd_cml)

if(upd_cml MATCHES "my own line")
	message(FATAL_ERROR "the update did not write CMakeLists.txt again")
endif()

run(0 "${upd}" ${C_COMPILER} ${syntax_args} upd_ext.c)

# A second update adds to the table that exists, and the backup gets a number.
run(0 "${WORK_DIR}" ${tool} --hooks=after_flush upd_ext "${upd}")

if(NOT EXISTS "${upd}/upd_ext.c.bak.1")
	message(FATAL_ERROR "the second backup has no number")
endif()

file(READ "${upd}/upd_ext.c.bak" upd_bak_again)

if(NOT upd_bak_again STREQUAL upd_before)
	message(FATAL_ERROR "the first backup was overwritten")
endif()

file(READ "${upd}/upd_ext.c" upd_second)
string(REGEX MATCHALL "rr_ext_hooks_t hooks = [{]" tables "${upd_second}")
string(REGEX MATCHALL "host->register_hooks[(]" registers "${upd_second}")
list(LENGTH tables table_count)
list(LENGTH registers register_count)

if(NOT table_count EQUAL 1 OR NOT register_count EQUAL 1)
	message(FATAL_ERROR "the second update made ${table_count} tables and ${register_count} calls")
endif()

if(NOT upd_second MATCHES "\\.after_flush = hook_after_flush,"
	OR NOT upd_second MATCHES "\\.before_commit = hook_before_commit,")
	message(FATAL_ERROR "the second update lost or missed a table entry")
endif()

run(0 "${upd}" ${C_COMPILER} ${syntax_args} upd_ext.c)

# A hook that the source has stops the update. Nothing changes, even for the hooks that are new.
file(APPEND "${upd}/CMakeLists.txt" "# stay\n")
run(1 "${WORK_DIR}" ${tool} --hooks=before_commit,on_disconnect upd_ext "${upd}")

if(NOT RUN_OUT MATCHES "already has: before_commit")
	message(FATAL_ERROR "the duplicate was not named:\n${RUN_OUT}")
endif()

file(READ "${upd}/upd_ext.c" upd_third)
file(READ "${upd}/CMakeLists.txt" upd_cml_third)

if(NOT upd_third STREQUAL upd_second OR NOT upd_cml_third MATCHES "# stay" OR EXISTS "${upd}/upd_ext.c.bak.2")
	message(FATAL_ERROR "a refused update wrote something")
endif()

# A source with none of the expected places is not changed, and the hooks are printed.
file(WRITE "${WORK_DIR}/odd/odd_ext.c" "int not_a_skeleton;\n")
run(1 "${WORK_DIR}" ${tool} --hooks=after_flush odd_ext "${WORK_DIR}/odd")

if(NOT RUN_OUT MATCHES "by hand" OR NOT RUN_OUT MATCHES "hook_after_flush")
	message(FATAL_ERROR "no instructions for a source that does not fit:\n${RUN_OUT}")
endif()

file(READ "${WORK_DIR}/odd/odd_ext.c" odd_src)
file(GLOB odd_files "${WORK_DIR}/odd/*")

if(NOT odd_src STREQUAL "int not_a_skeleton;\n")
	message(FATAL_ERROR "a source that does not fit was changed")
endif()

if(NOT odd_files STREQUAL "${WORK_DIR}/odd/odd_ext.c")
	message(FATAL_ERROR "a refused update left files: ${odd_files}")
endif()

# A compiler that cannot link makes ratchetize print the SDK note, and still succeed.
if(CMAKE_HOST_APPLE)
	run(0 "${WORK_DIR}" ${CMAKE_COMMAND} -E env --unset=SDKROOT CC=false ${tool} sdk_ext
		"${WORK_DIR}/sdk")

	if(NOT RUN_OUT MATCHES "default macOS SDK")
		message(FATAL_ERROR "no SDK note:\n${RUN_OUT}")
	endif()
endif()

message(STATUS "ratchetize: ok")
