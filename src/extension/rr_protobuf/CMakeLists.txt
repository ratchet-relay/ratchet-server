add_library(rr_protobuf_lib STATIC
	rr_protobuf_lex.c
	rr_protobuf_parse.c
	rr_protobuf_parse_enum.c
	rr_protobuf_parse_msg.c
	rr_protobuf_parse_opt.c)
target_link_libraries(rr_protobuf_lib PRIVATE rr_flags)
target_include_directories(rr_protobuf_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(rr_protobuf_lib PROPERTIES
	POSITION_INDEPENDENT_CODE ON
	C_STANDARD 11
	C_STANDARD_REQUIRED ON
	C_EXTENSIONS OFF
	C_VISIBILITY_PRESET hidden)

rr_add_extension(rr_protobuf SOURCES rr_protobuf.c)
target_link_libraries(rr_protobuf PRIVATE rr_protobuf_lib rr_flags)
