# SPDX-License-Identifier: AGPL-3.0-only

add_executable(test_server test_server.c)
target_link_libraries(test_server PRIVATE rr_server rr_testcommon)
target_compile_definitions(test_server PRIVATE EXT_LEADER="$<TARGET_FILE:ext_test_leader>"
	EXT_SETTINGS="$<TARGET_FILE:ext_test_settings>")
add_dependencies(test_server ext_test_leader ext_test_settings)
add_test(NAME server COMMAND test_server)
# The server runs on this main thread here, as in rrd: 128 KB is musl's default thread stack.
add_test(NAME server_small_stack COMMAND sh -c "ulimit -s 128 && exec \"$0\"" $<TARGET_FILE:test_server>)
set_tests_properties(server server_small_stack PROPERTIES RESOURCE_LOCK test_server)

# These three test files call the test-only switches of the server in most of their cases.
if(RR_TEST_HOOKS)
	add_executable(test_server_cluster test_server_cluster.c ../net/testpki.c ../net/testfound.c
		../net/testclient.c)
	target_include_directories(test_server_cluster PRIVATE ../net)
	target_link_libraries(test_server_cluster PRIVATE rr_server rr_client rr_testcommon)
	target_compile_definitions(test_server_cluster PRIVATE EXT_LEADER="$<TARGET_FILE:ext_test_leader>"
		EXT_COMMANDS="$<TARGET_FILE:ext_test_commands>")
	add_dependencies(test_server_cluster ext_test_leader ext_test_commands)
	rr_add_case_tests(server_cluster test_server_cluster
		${CMAKE_CURRENT_SOURCE_DIR}/test_server_cluster.c)
	# A case waits on cluster timers far more than it computes, so ctest -j counts it as one.
	set_tests_properties(${server_cluster_CASE_TESTS} PROPERTIES TIMEOUT 300 LABELS slow)
	# The cases that hold the server clock. The real clock tests (real-clock.yml) run them unheld.
	set_tests_properties(server_cluster.lease_handoff server_cluster.lease_owner_death
		server_cluster.cursor_flush_in_flight
		server_cluster.lease_self_fence server_cluster.lease_seek_race
		server_cluster.lease_leader_owner_death server_cluster.lease_lone_owner_death
		server_cluster.lease_stall_handoff server_cluster.fragments_hold_election
		server_cluster.stale_cluster server_cluster.stale_cluster_guard
		server_cluster.fence_after_node_changes
		server_cluster.subscribe_lagging_topic
		server_cluster.seek_applied_late server_cluster.set_under_owner
		server_cluster.pipeline_twait_txn
		server_cluster.pipeline_budget
		server_cluster.pipeline_budget_wake
		server_cluster.change_late
		server_cluster.ext_new_leader
		server_cluster.topic_admin_lagging
		server_cluster.late_founder
		server_cluster.checkpoint_writers_held
		server_cluster.checkpoint_keeps_new_term
		server_cluster.vote_kept_over_a_crash
		server_cluster.checkpoint_spread
		server_cluster.checkpoint_spread_writers_3
		server_cluster.recreate_held_on_a_follower
		server_cluster.recreate_held_over_a_restart
		server_cluster.recreate_hold_hands_off
		server_cluster.failed_close_then_group_delete
		server_cluster.cold_leader_change
		PROPERTIES LABELS "slow;real_clock")
endif()

if(RR_TEST_HOOKS)
	add_executable(test_server_probe test_server_probe.c)
	target_link_libraries(test_server_probe PRIVATE rr_server)
	add_test(NAME server_probe COMMAND test_server_probe)
endif()

add_executable(test_server_crash test_server_crash.c)
target_link_libraries(test_server_crash PRIVATE rr_server)
add_test(NAME server_crash COMMAND test_server_crash)
set_tests_properties(server_crash PROPERTIES TIMEOUT 300 LABELS slow)

add_executable(test_server_crash_prepare test_server_crash_prepare.c)
target_link_libraries(test_server_crash_prepare PRIVATE rr_server)
add_test(NAME server_crash_prepare COMMAND test_server_crash_prepare)
set_tests_properties(server_crash_prepare PROPERTIES TIMEOUT 300 LABELS slow)

add_executable(test_server_crash_drop test_server_crash_drop.c)
target_link_libraries(test_server_crash_drop PRIVATE rr_server)
add_test(NAME server_crash_drop COMMAND test_server_crash_drop)
set_tests_properties(server_crash_drop PROPERTIES TIMEOUT 300 LABELS slow)

add_executable(test_server_crash_idindex test_server_crash_idindex.c)
target_link_libraries(test_server_crash_idindex PRIVATE rr_server)
add_test(NAME server_crash_idindex COMMAND test_server_crash_idindex)
set_tests_properties(server_crash_idindex PROPERTIES TIMEOUT 300 LABELS slow)

add_executable(test_rrd_signal test_rrd_signal.c ../net/testpki.c)
target_include_directories(test_rrd_signal PRIVATE ../net)
target_compile_definitions(test_rrd_signal PRIVATE RRD_PATH="$<TARGET_FILE:rrd>")
target_link_libraries(test_rrd_signal PRIVATE rr_server rr_testcommon)
add_dependencies(test_rrd_signal rrd)
add_test(NAME rrd_signal COMMAND test_rrd_signal)
set_tests_properties(rrd_signal PROPERTIES TIMEOUT 300)

if(RR_TEST_HOOKS)
	add_executable(test_server_client test_server_client.c ../net/testpki.c ../net/testclient.c
		../net/testfound.c)
	target_include_directories(test_server_client PRIVATE ../net)
	target_link_libraries(test_server_client PRIVATE rr_server rr_client rr_testcommon)
	target_compile_definitions(test_server_client PRIVATE EXT_VETO="$<TARGET_FILE:ext_test_veto>"
		EXT_COMMANDS="$<TARGET_FILE:ext_test_commands>"
		EXT_BLOCK="$<TARGET_FILE:ext_test_block>"
		EXT_VALIDATE="$<TARGET_FILE:ext_test_validate>"
		EXT_VALIDATE_B="$<TARGET_FILE:ext_test_validate_b>"
		EXT_PROTOBUF="$<TARGET_FILE:rr_protobuf>")
	add_dependencies(test_server_client ext_test_veto ext_test_commands ext_test_block ext_test_validate
		ext_test_validate_b rr_protobuf)
	rr_add_case_tests(server_client test_server_client
		${CMAKE_CURRENT_SOURCE_DIR}/test_server_client.c)
	set_tests_properties(${server_client_CASE_TESTS} PROPERTIES TIMEOUT 300 LABELS slow)
endif()

add_executable(test_consensus_flusher test_consensus_flusher.c)
target_link_libraries(test_consensus_flusher PRIVATE rr_server)
add_test(NAME consensus_flusher COMMAND test_consensus_flusher)

add_executable(test_server_sweep test_server_sweep.c)
target_link_libraries(test_server_sweep PRIVATE rr_server)
add_test(NAME server_sweep COMMAND test_server_sweep)
set_tests_properties(server_sweep PROPERTIES TIMEOUT 120)

add_executable(test_snapshot_install test_snapshot_install.c)
target_link_libraries(test_snapshot_install PRIVATE rr_server)
add_test(NAME snapshot_install COMMAND test_snapshot_install)

if(RR_TEST_HOOKS)
	add_executable(test_server_clock test_server_clock.c)
	target_link_libraries(test_server_clock PRIVATE rr_server)
	add_test(NAME server_clock COMMAND test_server_clock)
endif()

if(RR_TEST_HOOKS)
	add_executable(test_server_health test_server_health.c)
	target_link_libraries(test_server_health PRIVATE rr_server)
	add_test(NAME server_health COMMAND test_server_health)
endif()

# Group cost measurement (start-cluster.md V4f-4). ctest runs a short smoke; the full run is by hand.
if(RR_TEST_HOOKS)
	add_executable(bench_groups bench_groups.c ../net/testpki.c ../net/testfound.c)
	target_include_directories(bench_groups PRIVATE ../net)
	target_link_libraries(bench_groups PRIVATE rr_server rr_client rr_testcommon)
	add_test(NAME bench_groups_smoke COMMAND bench_groups --groups=2 --idle-ms=1000 --rounds=1)
	set_tests_properties(bench_groups_smoke PROPERTIES TIMEOUT 120)
endif()

# Topic drop and retention detach cost. It runs only without test hooks: with them the ticking
# thread writes the queued runs, so the writer threads are not measured.
add_executable(bench_drop bench_drop.c ../net/testpki.c)
target_include_directories(bench_drop PRIVATE ../net)
target_link_libraries(bench_drop PRIVATE rr_server rr_client rr_testcommon)
if(NOT RR_TEST_HOOKS)
	add_test(NAME bench_drop_smoke COMMAND bench_drop --sizes=2M --partitions=4 --files=4
		--rate=100 --base-ms=500 --tail-ms=200)
	add_test(NAME bench_drop_busy_smoke COMMAND bench_drop --sizes=2M --partitions=4 --files=4
		--rate=100 --base-ms=500 --tail-ms=200 --busy)
	# Both use the folder bench_drop.data in the same working folder.
	set_tests_properties(bench_drop_smoke bench_drop_busy_smoke PROPERTIES TIMEOUT 180
		RESOURCE_LOCK bench_drop)
endif()

rr_apply_quarantine()
