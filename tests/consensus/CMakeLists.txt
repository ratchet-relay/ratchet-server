# SPDX-License-Identifier: AGPL-3.0-only

add_executable(test_consensus test_consensus.c)
target_link_libraries(test_consensus PRIVATE rr_consensus)
add_test(NAME consensus COMMAND test_consensus)

add_executable(test_cluster test_cluster.c)
target_link_libraries(test_cluster PRIVATE rr_consensus)
add_test(NAME cluster COMMAND test_cluster)

rr_apply_quarantine()
