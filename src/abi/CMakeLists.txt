# SPDX-License-Identifier: AGPL-3.0-only

add_library(rr_abi STATIC
	ext_cell.c
	ext_command.c
	ext_files.c
	ext_gcache.c
	ext_gfiles.c
	ext_group.c
	ext_host.c
	ext_load.c
	ext_memory.c
	ext_sink.c
	hooks_dispatch.c
	ext_settings.c
	ext_thread.c)

target_link_libraries(rr_abi PUBLIC rr_core rr_platform rr_crypto rr_config)
