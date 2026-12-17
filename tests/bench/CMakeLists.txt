# SPDX-License-Identifier: AGPL-3.0-only

# The form of the text; cli_rules checks the text itself, which moves with the commit.
add_test(NAME rr_bench_version COMMAND rr_bench --version)
set(rr_bench_version_form "${PROJECT_VERSION_MAJOR}\\.${PROJECT_VERSION_MINOR}(\\.[0-9]+)?(-dev)?")
set_tests_properties(rr_bench_version PROPERTIES PASS_REGULAR_EXPRESSION
	"^rr_bench ${rr_bench_version_form}(\\+[0-9a-f]+)?\n$")

add_test(NAME rr_bench_usage COMMAND rr_bench)
set_tests_properties(rr_bench_usage PROPERTIES WILL_FAIL TRUE)

add_executable(test_make_fixture test_make_fixture.c)
target_link_libraries(test_make_fixture PRIVATE rr_bench_fixture)
add_test(NAME make_fixture COMMAND test_make_fixture)

add_executable(test_commit_apply test_commit_apply.c)
target_link_libraries(test_commit_apply PRIVATE rr_bench_fixture)
add_test(NAME commit_apply COMMAND test_commit_apply)

add_executable(test_hist test_hist.c)
target_link_libraries(test_hist PRIVATE rr_bench_fixture)
add_test(NAME hist COMMAND test_hist)

add_executable(test_merge test_merge.c ${PROJECT_SOURCE_DIR}/src/bench/rr_bench_cli.c)
target_include_directories(test_merge PRIVATE ${PROJECT_SOURCE_DIR}/src/cli)
target_link_libraries(test_merge PRIVATE rr_bench_fixture rr_cli_common)
add_test(NAME merge COMMAND test_merge)

add_executable(test_budget test_budget.c ${PROJECT_SOURCE_DIR}/src/bench/rr_bench_cli.c)
target_include_directories(test_budget PRIVATE ${PROJECT_SOURCE_DIR}/src/cli)
target_link_libraries(test_budget PRIVATE rr_bench_fixture rr_cli_common)
add_test(NAME budget COMMAND test_budget)

add_executable(test_compare test_compare.c ${PROJECT_SOURCE_DIR}/src/bench/rr_bench_cli.c)
target_include_directories(test_compare PRIVATE ${PROJECT_SOURCE_DIR}/src/cli
	${RR_VERSION_STRING_DIR})
target_link_libraries(test_compare PRIVATE rr_bench_fixture rr_cli_common)
add_test(NAME compare COMMAND test_compare)

add_executable(test_profile test_profile.c ${PROJECT_SOURCE_DIR}/src/bench/rr_bench_cli.c)
target_include_directories(test_profile PRIVATE ${PROJECT_SOURCE_DIR}/src/cli)
target_link_libraries(test_profile PRIVATE rr_bench_fixture rr_cli_common)
add_test(NAME profile COMMAND test_profile)

add_executable(test_replicate test_replicate.c ${PROJECT_SOURCE_DIR}/tests/net/testpki.c
	${PROJECT_SOURCE_DIR}/src/bench/rr_bench_cli.c)
target_include_directories(test_replicate PRIVATE ${PROJECT_SOURCE_DIR}/src/cli
	${PROJECT_SOURCE_DIR}/tests/net)
target_link_libraries(test_replicate PRIVATE rr_bench_fixture rr_cli_common rr_testcommon
	OpenSSL::Crypto)
add_test(NAME replicate COMMAND test_replicate)
set_tests_properties(replicate PROPERTIES TIMEOUT 300)

add_executable(test_connect test_connect.c ${PROJECT_SOURCE_DIR}/tests/net/testpki.c
	${PROJECT_SOURCE_DIR}/src/bench/rr_bench_cli.c)
target_include_directories(test_connect PRIVATE ${PROJECT_SOURCE_DIR}/src/cli
	${PROJECT_SOURCE_DIR}/tests/net)
target_link_libraries(test_connect PRIVATE rr_bench_fixture rr_cli_common rr_testcommon
	OpenSSL::Crypto)
add_test(NAME connect COMMAND test_connect)
set_tests_properties(connect PROPERTIES TIMEOUT 300)

add_executable(test_publish test_publish.c ${PROJECT_SOURCE_DIR}/tests/net/testpki.c
	${PROJECT_SOURCE_DIR}/src/bench/rr_bench_cli.c)
target_include_directories(test_publish PRIVATE ${PROJECT_SOURCE_DIR}/src/cli
	${PROJECT_SOURCE_DIR}/tests/net)
target_link_libraries(test_publish PRIVATE rr_bench_fixture rr_cli_common rr_testcommon
	OpenSSL::Crypto)
add_test(NAME publish COMMAND test_publish)
set_tests_properties(publish PROPERTIES TIMEOUT 300)

add_executable(test_consume test_consume.c ${PROJECT_SOURCE_DIR}/tests/net/testpki.c
	${PROJECT_SOURCE_DIR}/src/bench/rr_bench_cli.c)
target_include_directories(test_consume PRIVATE ${PROJECT_SOURCE_DIR}/src/cli
	${PROJECT_SOURCE_DIR}/tests/net)
target_link_libraries(test_consume PRIVATE rr_bench_fixture rr_cli_common rr_testcommon
	OpenSSL::Crypto)
add_test(NAME consume COMMAND test_consume)
set_tests_properties(consume PROPERTIES TIMEOUT 300)

# The script and the tool together. Fixed ports, so it runs alone.
add_test(NAME bench_replicate_script COMMAND bash
	${CMAKE_CURRENT_SOURCE_DIR}/bench_replicate_script.sh ${PROJECT_SOURCE_DIR}/tools/bench_certs.sh
	${PROJECT_BINARY_DIR})
set_tests_properties(bench_replicate_script PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)

rr_apply_quarantine()
