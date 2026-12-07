# SPDX-License-Identifier: AGPL-3.0-only

add_executable(test_stats test_stats.c)
target_link_libraries(test_stats PRIVATE rr_core)
add_test(NAME stats COMMAND test_stats)

add_executable(test_log test_log.c)
target_link_libraries(test_log PRIVATE rr_core)
add_test(NAME log COMMAND test_log)

add_executable(test_log_sink test_log_sink.c)
target_link_libraries(test_log_sink PRIVATE rr_core)
add_test(NAME log_sink COMMAND test_log_sink)

add_executable(test_mem test_mem.c)
target_link_libraries(test_mem PRIVATE rr_core)
add_test(NAME mem COMMAND test_mem)

add_executable(test_pool test_pool.c)
target_link_libraries(test_pool PRIVATE rr_core)
add_test(NAME pool COMMAND test_pool)

add_executable(test_arena test_arena.c)
target_link_libraries(test_arena PRIVATE rr_core)
add_test(NAME arena COMMAND test_arena)

add_executable(test_label test_label.c)
target_link_libraries(test_label PRIVATE rr_core)
add_test(NAME label COMMAND test_label)

add_executable(test_topic_name test_topic_name.c)
target_link_libraries(test_topic_name PRIVATE rr_core)
add_test(NAME topic_name COMMAND test_topic_name)

rr_apply_quarantine()
