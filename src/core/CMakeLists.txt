# SPDX-License-Identifier: Apache-2.0

add_library(rr_core STATIC
	arena.c
	assert.c
	label.c
	log.c
	log_json.c
	mem.c
	pool.c
	stats.c
	topic_name.c)

target_link_libraries(rr_core PUBLIC rr_flags Threads::Threads)
