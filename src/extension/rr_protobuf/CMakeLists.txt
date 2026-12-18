# SPDX-License-Identifier: Apache-2.0

set(RR_PROTOBUF_SOURCES
	rr_protobuf_blob.c
	rr_protobuf_compile.c
	rr_protobuf_compile_build.c
	rr_protobuf_compile_check.c
	rr_protobuf_compile_symbols.c
	rr_protobuf_lex.c
	rr_protobuf_parse.c
	rr_protobuf_parse_enum.c
	rr_protobuf_parse_msg.c
	rr_protobuf_parse_opt.c
	rr_protobuf_ops.c
	rr_protobuf_set.c
	rr_protobuf_text.c
	rr_protobuf_union.c
	rr_protobuf_union_enum.c
	rr_protobuf_union_msg.c
	rr_protobuf_utf8.c
	rr_protobuf_validate.c
	rr_protobuf_verdict.c
	rr_protobuf_vtable.c
	rr_protobuf_wellknown.c)

# The module that rrd loads carries its own copy of this code, with every symbol hidden.
add_library(rr_protobuf_objs OBJECT ${RR_PROTOBUF_SOURCES})
target_link_libraries(rr_protobuf_objs PRIVATE rr_flags)
target_include_directories(rr_protobuf_objs PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(rr_protobuf_objs PROPERTIES
	POSITION_INDEPENDENT_CODE ON
	C_STANDARD 11
	C_STANDARD_REQUIRED ON
	C_EXTENSIONS OFF
	C_VISIBILITY_PRESET hidden)

add_library(rr_protobuf_lib SHARED ${RR_PROTOBUF_SOURCES})
target_link_libraries(rr_protobuf_lib PRIVATE rr_flags)
target_include_directories(rr_protobuf_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(rr_protobuf_lib PROPERTIES
	OUTPUT_NAME rr_protobuf
	VERSION ${PROJECT_VERSION}
	SOVERSION 0
	C_STANDARD 11
	C_STANDARD_REQUIRED ON
	C_EXTENSIONS OFF)

# Only the functions of the public headers leave the library. Its internal helpers stay private.
if(APPLE)
	target_link_options(rr_protobuf_lib PRIVATE
		-Wl,-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/rr_protobuf.exp)
else()
	target_link_options(rr_protobuf_lib PRIVATE
		-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/rr_protobuf.map)
endif()

set_property(TARGET rr_protobuf_lib APPEND PROPERTY LINK_DEPENDS
	${CMAKE_CURRENT_SOURCE_DIR}/rr_protobuf.exp ${CMAKE_CURRENT_SOURCE_DIR}/rr_protobuf.map)

install(TARGETS rr_protobuf_lib LIBRARY DESTINATION ${RR_INSTALL_LIBDIR} COMPONENT protobuf
	NAMELINK_COMPONENT devel)
install(FILES
	rr_protobuf_blob.h
	rr_protobuf_compile.h
	rr_protobuf_lex.h
	rr_protobuf_limits.h
	rr_protobuf_ops.h
	rr_protobuf_parse.h
	rr_protobuf_set.h
	rr_protobuf_text.h
	rr_protobuf_union.h
	rr_protobuf_utf8.h
	rr_protobuf_validate.h
	rr_protobuf_verdict.h
	rr_protobuf_vtable.h
	DESTINATION ${RR_INSTALL_INCLUDEDIR}/ratchet/rr_protobuf COMPONENT devel)

rr_add_extension(rr_protobuf SOURCES rr_protobuf.c rr_protobuf_topics.c)
target_link_libraries(rr_protobuf PRIVATE rr_protobuf_objs rr_flags)
