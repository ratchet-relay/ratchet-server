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

# The bare skeleton has no hooks.
file(READ "${WORK_DIR}/here/my_ext.c" bare)

if(bare MATCHES "hook_" OR bare MATCHES "register_hooks")
	message(FATAL_ERROR "the bare skeleton has hooks")
endif()

# Every hook of the API is in the table of ratchetize.
run(0 "${WORK_DIR}" ${tool} --list-hooks)
set(listing "${RUN_OUT}")
file(READ "${SRC_DIR}/include/abi/rr_ext_hooks.h" hooks_h)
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
file(MAKE_DIRECTORY "${PREFIX}/etc")
configure_file("${CONF_EXAMPLE}" "${PREFIX}/etc/rr.conf.example" COPYONLY)
set(conf "${PREFIX}/etc/rr.conf.example")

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

if(EXISTS "${PREFIX}/etc/rr.conf.bak" OR EXISTS "${conf}.bak")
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
string(REPLACE "interval_ms = 1000" "interval_ms = abc" broken "${text1}")
file(WRITE "${conf}" "${broken}")
run(1 "${confext}" ${CMAKE_COMMAND} --install build)

if(EXISTS "${PREFIX}/lib/extensions/confext.so")
	message(FATAL_ERROR "the module was copied although rr.conf does not fit")
endif()

if(NOT RUN_OUT MATCHES "interval_ms")
	message(FATAL_ERROR "the error does not name the setting:\n${RUN_OUT}")
endif()

file(READ "${conf}" still_broken)

if(NOT still_broken STREQUAL broken)
	message(FATAL_ERROR "a failed install changed rr.conf.example")
endif()

# A fitting value is kept. A key that the extension does not declare is removed, with a copy.
string(REPLACE "interval_ms = abc" "interval_ms = 5000" fixed "${broken}")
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
file(WRITE "${PREFIX}/etc/rr.conf" "${text3}")
string(REPLACE "[ext.confext]\n" "[ext.confext]\nold_key = 1\n" with_stale "${text3}")
file(WRITE "${PREFIX}/etc/rr.conf" "${with_stale}")
run(0 "${confext}" ${CMAKE_COMMAND} --install build)
file(READ "${PREFIX}/etc/rr.conf" rr_conf_now)
file(READ "${conf}" example_after)

if(rr_conf_now MATCHES "old_key" OR NOT example_after STREQUAL example_now)
	message(FATAL_ERROR "rr.conf was not preferred to rr.conf.example")
endif()

# An extension in another folder leaves rr.conf alone.
file(READ "${PREFIX}/etc/rr.conf" before_other)
run(0 "${WORK_DIR}/elsewhere/deep" ${CMAKE_COMMAND} --install build)
file(READ "${PREFIX}/etc/rr.conf" after_other)

if(NOT before_other STREQUAL after_other)
	message(FATAL_ERROR "an extension in another folder changed rr.conf")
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
