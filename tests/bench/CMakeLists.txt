add_test(NAME rr_bench_version COMMAND rr_bench --version)
set_tests_properties(rr_bench_version PROPERTIES
	PASS_REGULAR_EXPRESSION "^rr_bench ${PROJECT_VERSION}\n$")

add_test(NAME rr_bench_usage COMMAND rr_bench)
set_tests_properties(rr_bench_usage PROPERTIES WILL_FAIL TRUE)
