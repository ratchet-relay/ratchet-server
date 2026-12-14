# SPDX-License-Identifier: Apache-2.0

add_library(rr_format STATIC
	acl_pattern.c
	acl_payload.c
	alter_payload.c
	block_header.c
	block_seal.c
	config_payload.c
	crc32c.c
	crc32c_hw.c
	crc32c_sw.c
	detach_payload.c
	drop_payload.c
	ext_payload.c
	extfile_payload.c
	cursor_payload.c
	file_header.c
	founding_payload.c
	group_payload.c
	hdrblock.c
	lease_payload.c
	partition.c
	principal_hash.c
	record_decode.c
	record_encode.c
	setting_payload.c
	synced_mark.c
	topic_payload.c
	txlog_entry.c
	txn_payload_decode.c
	txn_payload_encode.c)

target_link_libraries(rr_format PUBLIC rr_core rr_platform rr_crypto)
