# SPDX-License-Identifier: AGPL-3.0-only

add_library(rr_protobuf_lib STATIC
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
target_link_libraries(rr_protobuf_lib PRIVATE rr_flags)
target_include_directories(rr_protobuf_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(rr_protobuf_lib PROPERTIES
	POSITION_INDEPENDENT_CODE ON
	C_STANDARD 11
	C_STANDARD_REQUIRED ON
	C_EXTENSIONS OFF
	C_VISIBILITY_PRESET hidden)

rr_add_extension(rr_protobuf SOURCES rr_protobuf.c rr_protobuf_topics.c)
target_link_libraries(rr_protobuf PRIVATE rr_protobuf_lib rr_flags)
