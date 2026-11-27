add_library(rr_ext STATIC
	ext_host.c
	ext_load.c
	ext_sink.c)

target_link_libraries(rr_ext PUBLIC rr_core rr_platform rr_crypto)
