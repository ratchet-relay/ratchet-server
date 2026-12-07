# SPDX-License-Identifier: AGPL-3.0-only

add_test(NAME rr_bench_version COMMAND rr_bench --version)
set_tests_properties(rr_bench_version PROPERTIES
	PASS_REGULAR_EXPRESSION "^rr_bench ${PROJECT_VERSION}\n$")

add_test(NAME rr_bench_usage COMMAND rr_bench)
set_tests_properties(rr_bench_usage PROPERTIES WILL_FAIL TRUE)

add_executable(test_make_fixture test_make_fixture.c)
target_link_libraries(test_make_fixture PRIVATE rr_bench_fixture)
add_test(NAME make_fixture COMMAND test_make_fixture)

add_executable(test_commit_apply test_commit_apply.c)
target_link_libraries(test_commit_apply PRIVATE rr_bench_fixture)
add_test(NAME commit_apply COMMAND test_commit_apply)

add_executable(test_budget test_budget.c ${PROJECT_SOURCE_DIR}/src/bench/rr_bench_cli.c)
target_include_directories(test_budget PRIVATE ${PROJECT_SOURCE_DIR}/src/cli)
target_link_libraries(test_budget PRIVATE rr_bench_fixture rr_cli_common)
add_test(NAME budget COMMAND test_budget)

add_executable(test_compare test_compare.c ${PROJECT_SOURCE_DIR}/src/bench/rr_bench_cli.c)
target_include_directories(test_compare PRIVATE ${PROJECT_SOURCE_DIR}/src/cli)
target_link_libraries(test_compare PRIVATE rr_bench_fixture rr_cli_common)
add_test(NAME compare COMMAND test_compare)

add_executable(test_profile test_profile.c ${PROJECT_SOURCE_DIR}/src/bench/rr_bench_cli.c)
target_include_directories(test_profile PRIVATE ${PROJECT_SOURCE_DIR}/src/cli)
target_link_libraries(test_profile PRIVATE rr_bench_fixture rr_cli_common)
add_test(NAME profile COMMAND test_profile)

rr_apply_quarantine()
