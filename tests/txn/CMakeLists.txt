# SPDX-License-Identifier: AGPL-3.0-only

add_executable(test_acl test_acl.c)
target_link_libraries(test_acl PRIVATE rr_txn)
add_test(NAME acl COMMAND test_acl)

add_executable(test_apply test_apply.c)
target_link_libraries(test_apply PRIVATE rr_txn)
add_test(NAME apply COMMAND test_apply)

add_executable(test_apply_run test_apply_run.c)
target_link_libraries(test_apply_run PRIVATE rr_txn)
add_test(NAME apply_run COMMAND test_apply_run)

add_executable(test_apply_verdict test_apply_verdict.c)
target_link_libraries(test_apply_verdict PRIVATE rr_txn)
add_test(NAME apply_verdict COMMAND test_apply_verdict)

add_executable(test_apply_writers test_apply_writers.c)
target_link_libraries(test_apply_writers PRIVATE rr_txn)
add_test(NAME apply_writers COMMAND test_apply_writers)

add_executable(test_apply_store test_apply_store.c)
target_link_libraries(test_apply_store PRIVATE rr_txn)
target_compile_definitions(test_apply_store PRIVATE EXT_GOOD="$<TARGET_FILE:ext_test_good>")
add_dependencies(test_apply_store ext_test_good)
add_test(NAME apply_store COMMAND test_apply_store)

add_executable(test_flusher test_flusher.c)
target_link_libraries(test_flusher PRIVATE rr_txn)
add_test(NAME flusher COMMAND test_flusher)

add_executable(test_replay test_replay.c)
target_link_libraries(test_replay PRIVATE rr_txn)
add_test(NAME replay COMMAND test_replay)

add_executable(test_stamp test_stamp.c)
target_link_libraries(test_stamp PRIVATE rr_txn)
add_test(NAME stamp COMMAND test_stamp)

add_executable(test_apply_topic test_apply_topic.c)
target_link_libraries(test_apply_topic PRIVATE rr_txn)
target_compile_definitions(test_apply_topic PRIVATE EXT_LEADER="$<TARGET_FILE:ext_test_leader>")
add_dependencies(test_apply_topic ext_test_leader)
add_test(NAME apply_topic COMMAND test_apply_topic)

add_executable(test_apply_prepare test_apply_prepare.c)
target_link_libraries(test_apply_prepare PRIVATE rr_txn)
add_test(NAME apply_prepare COMMAND test_apply_prepare)

add_executable(test_cursor test_cursor.c)
target_link_libraries(test_cursor PRIVATE rr_txn)
add_test(NAME cursor COMMAND test_cursor)

add_executable(test_lease test_lease.c)
target_link_libraries(test_lease PRIVATE rr_txn)
add_test(NAME lease COMMAND test_lease)

add_executable(test_standby test_standby.c)
target_link_libraries(test_standby PRIVATE rr_txn)
add_test(NAME standby COMMAND test_standby)

add_executable(test_idset test_idset.c)
target_link_libraries(test_idset PRIVATE rr_txn)
add_test(NAME idset COMMAND test_idset)

rr_apply_quarantine()
