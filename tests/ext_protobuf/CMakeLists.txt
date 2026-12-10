# SPDX-License-Identifier: AGPL-3.0-only

add_executable(test_ext_protobuf_load test_load.c)
target_link_libraries(test_ext_protobuf_load PRIVATE rr_abi)
target_compile_definitions(test_ext_protobuf_load PRIVATE
	EXT_PROTOBUF="$<TARGET_FILE:rr_protobuf>")
add_dependencies(test_ext_protobuf_load rr_protobuf)
add_test(NAME ext_protobuf_load COMMAND test_ext_protobuf_load)

add_executable(test_ext_protobuf_lex test_lex.c)
target_link_libraries(test_ext_protobuf_lex PRIVATE rr_protobuf_lib rr_flags)
add_test(NAME ext_protobuf_lex COMMAND test_ext_protobuf_lex)

add_executable(test_ext_protobuf_parse test_parse.c)
target_link_libraries(test_ext_protobuf_parse PRIVATE rr_protobuf_lib rr_flags)
add_test(NAME ext_protobuf_parse COMMAND test_ext_protobuf_parse)

add_executable(test_ext_protobuf_compile test_compile.c)
target_link_libraries(test_ext_protobuf_compile PRIVATE rr_protobuf_lib rr_flags)
add_test(NAME ext_protobuf_compile COMMAND test_ext_protobuf_compile)

add_executable(test_ext_protobuf_validate test_validate.c)
target_link_libraries(test_ext_protobuf_validate PRIVATE rr_protobuf_lib rr_flags)
add_test(NAME ext_protobuf_validate COMMAND test_ext_protobuf_validate)

add_executable(test_ext_protobuf_union test_union.c)
target_link_libraries(test_ext_protobuf_union PRIVATE rr_protobuf_lib rr_flags)
add_test(NAME ext_protobuf_union COMMAND test_ext_protobuf_union)

add_executable(test_ext_protobuf_blob test_blob.c)
target_link_libraries(test_ext_protobuf_blob PRIVATE rr_protobuf_lib rr_flags)
add_test(NAME ext_protobuf_blob COMMAND test_ext_protobuf_blob)

add_executable(test_ext_protobuf_set test_set.c)
target_link_libraries(test_ext_protobuf_set PRIVATE rr_protobuf_lib rr_flags)
add_test(NAME ext_protobuf_set COMMAND test_ext_protobuf_set)

add_executable(test_ext_protobuf_topics test_topics.c)
target_link_libraries(test_ext_protobuf_topics PRIVATE rr_abi rr_protobuf_lib rr_flags)
target_include_directories(test_ext_protobuf_topics PRIVATE
	${PROJECT_SOURCE_DIR}/src/extension/rr_protobuf)
target_compile_definitions(test_ext_protobuf_topics PRIVATE
	EXT_PROTOBUF="$<TARGET_FILE:rr_protobuf>")
add_dependencies(test_ext_protobuf_topics rr_protobuf)
add_test(NAME ext_protobuf_topics COMMAND test_ext_protobuf_topics)

add_executable(test_ext_protobuf_ops test_ops.c)
target_link_libraries(test_ext_protobuf_ops PRIVATE rr_protobuf_lib rr_flags)
add_test(NAME ext_protobuf_ops COMMAND test_ext_protobuf_ops)

add_executable(test_ext_protobuf_golden test_golden.c)
target_link_libraries(test_ext_protobuf_golden PRIVATE rr_protobuf_lib rr_flags)
target_compile_definitions(test_ext_protobuf_golden PRIVATE
	EXT_PB_TESTDATA="${CMAKE_CURRENT_SOURCE_DIR}/testdata")
add_test(NAME ext_protobuf_golden COMMAND test_ext_protobuf_golden)

rr_apply_quarantine()

add_test(NAME ext_protobuf_exports
	COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${PROJECT_SOURCE_DIR} -DNM=${CMAKE_NM}
		-DLIB=$<TARGET_FILE:rr_protobuf_lib>
		-P ${PROJECT_SOURCE_DIR}/tests/checks/check_protobuf_exports.cmake)
