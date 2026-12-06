# SPDX-License-Identifier: AGPL-3.0-only

add_library(rr_config STATIC
	config_defaults.c
	config_diff.c
	config_extensions.c
	config_keys.c
	config_load.c
	config_memory.c
	config_parse.c
	config_paths.c
	config_tags.c
	config_validate.c
	config_values.c)

target_link_libraries(rr_config PUBLIC rr_core rr_platform)

set_source_files_properties(config_load.c PROPERTIES COMPILE_DEFINITIONS
	"RR_DEFAULT_DATADIR=\"${RR_DATADIR}\";RR_DEFAULT_CONFIG=\"${RR_SYSCONFDIR}/rr.conf\"")
set_source_files_properties(config_defaults.c PROPERTIES COMPILE_DEFINITIONS
	"RR_DEFAULT_PID_FILE=\"${RR_RUNDIR}/rrd.pid\";RR_DEFAULT_LOG_FILE=\"${RR_LOGDIR}/rrd.log\"")
