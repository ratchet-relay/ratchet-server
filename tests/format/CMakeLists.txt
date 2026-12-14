# SPDX-License-Identifier: AGPL-3.0-only

add_executable(test_acl_payload test_acl_payload.c)
target_link_libraries(test_acl_payload PRIVATE rr_format)
add_test(NAME acl_payload COMMAND test_acl_payload)

add_executable(test_alter_payload test_alter_payload.c)
target_link_libraries(test_alter_payload PRIVATE rr_format)
add_test(NAME alter_payload COMMAND test_alter_payload)

add_executable(test_crc32c test_crc32c.c)
target_link_libraries(test_crc32c PRIVATE rr_format)
add_test(NAME crc32c COMMAND test_crc32c)

add_executable(test_detach_payload test_detach_payload.c)
target_link_libraries(test_detach_payload PRIVATE rr_format)
add_test(NAME detach_payload COMMAND test_detach_payload)

add_executable(test_drop_payload test_drop_payload.c)
target_link_libraries(test_drop_payload PRIVATE rr_format)
add_test(NAME drop_payload COMMAND test_drop_payload)

add_executable(test_ext_payload test_ext_payload.c)
target_link_libraries(test_ext_payload PRIVATE rr_format)
add_test(NAME ext_payload COMMAND test_ext_payload)

add_executable(test_extfile_payload test_extfile_payload.c)
target_link_libraries(test_extfile_payload PRIVATE rr_format)
add_test(NAME extfile_payload COMMAND test_extfile_payload)

add_executable(test_format test_format.c)
target_link_libraries(test_format PRIVATE rr_format)
add_test(NAME format COMMAND test_format)

add_executable(test_partition test_partition.c)
target_link_libraries(test_partition PRIVATE rr_format)
add_test(NAME partition COMMAND test_partition)

add_executable(test_principal_hash test_principal_hash.c)
target_link_libraries(test_principal_hash PRIVATE rr_format)
add_test(NAME principal_hash COMMAND test_principal_hash)

add_executable(test_txn_payload test_txn_payload.c)
target_link_libraries(test_txn_payload PRIVATE rr_format)
add_test(NAME txn_payload COMMAND test_txn_payload)

add_executable(test_config_payload test_config_payload.c)
target_link_libraries(test_config_payload PRIVATE rr_format)
add_test(NAME config_payload COMMAND test_config_payload)

add_executable(test_synced_mark test_synced_mark.c)
target_link_libraries(test_synced_mark PRIVATE rr_format)
add_test(NAME synced_mark COMMAND test_synced_mark)

add_executable(test_topic_payload test_topic_payload.c)
target_link_libraries(test_topic_payload PRIVATE rr_format)
add_test(NAME topic_payload COMMAND test_topic_payload)

add_executable(test_cursor_payload test_cursor_payload.c)
target_link_libraries(test_cursor_payload PRIVATE rr_format)
add_test(NAME cursor_payload COMMAND test_cursor_payload)

add_executable(test_lease_payload test_lease_payload.c)
target_link_libraries(test_lease_payload PRIVATE rr_format)
add_test(NAME lease_payload COMMAND test_lease_payload)

add_executable(test_setting_payload test_setting_payload.c)
target_link_libraries(test_setting_payload PRIVATE rr_format)
add_test(NAME setting_payload COMMAND test_setting_payload)

add_executable(test_group_payload test_group_payload.c)
target_link_libraries(test_group_payload PRIVATE rr_format)
add_test(NAME group_payload COMMAND test_group_payload)

add_executable(test_founding_payload test_founding_payload.c)
target_link_libraries(test_founding_payload PRIVATE rr_format)
add_test(NAME founding_payload COMMAND test_founding_payload)

rr_apply_quarantine()
