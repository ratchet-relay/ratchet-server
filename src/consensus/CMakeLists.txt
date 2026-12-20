# SPDX-License-Identifier: AGPL-3.0-only

add_library(rr_consensus STATIC
	consensus.c
	consensus_alloc.c
	consensus_cb.c
	consensus_entry.c
	consensus_inflight.c
	consensus_log.c
	consensus_member.c
	consensus_pin.c
	consensus_read.c
	consensus_recv.c
	consensus_reply.c
	consensus_snapshot.c
	consensus_transfer.c
	consensus_window.c)

target_include_directories(rr_consensus SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/third_party/raft/include)
target_link_libraries(rr_consensus PUBLIC rr_core rr_format)
target_link_libraries(rr_consensus PRIVATE raft_vendored)
