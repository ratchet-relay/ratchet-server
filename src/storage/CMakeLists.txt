# SPDX-License-Identifier: AGPL-3.0-only

add_library(rr_storage STATIC
	block_header_load.c
	block_scan.c
	extblob.c
	extfile.c
	idindex.c
	seqindex.c
	index.c
	metafile_load.c
	metafile_path.c
	metafile_save.c
	metafile_topic.c
	segment_append.c
	segment_check.c
	segment_close.c
	segment_create.c
	segment_files.c
	segment_open.c
	segment_reader.c
	segment_seqindex.c
	segment_sync.c
	txlog_append.c
	txlog_close.c
	txlog_compact.c
	txlog_files.c
	txlog_install.c
	txlog_mark.c
	txlog_open.c
	txlog_read.c
	txlog_reader.c
	txlog_sync.c
	topic_reader.c
	txlog_truncate.c
	votefile.c
	zero_range.c)

target_link_libraries(rr_storage PUBLIC rr_core rr_platform rr_crypto rr_format)
