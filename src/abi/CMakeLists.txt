add_library(rr_abi STATIC
	ext_host.c
	ext_load.c
	ext_sink.c
	hooks_dispatch.c)

target_link_libraries(rr_abi PUBLIC rr_core rr_platform rr_crypto)
