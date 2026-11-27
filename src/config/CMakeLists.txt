add_library(rr_config STATIC
	config_defaults.c
	config_extensions.c
	config_keys.c
	config_load.c
	config_parse.c
	config_paths.c
	config_peers.c
	config_validate.c
	config_values.c)

target_link_libraries(rr_config PUBLIC rr_core rr_platform)
