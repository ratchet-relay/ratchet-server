# SPDX-License-Identifier: AGPL-3.0-only

add_executable(test_config test_config.c)
target_link_libraries(test_config PRIVATE rr_config)
target_compile_definitions(test_config PRIVATE
	RR_EXAMPLE_CONF="${PROJECT_BINARY_DIR}/conf/rr.conf.example"
	RR_EXAMPLE_ETC="${RR_SYSCONFDIR}")
add_test(NAME config COMMAND test_config)

rr_apply_quarantine()
