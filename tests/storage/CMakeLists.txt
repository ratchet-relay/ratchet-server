# SPDX-License-Identifier: AGPL-3.0-only

add_executable(test_extblob test_extblob.c)
target_link_libraries(test_extblob PRIVATE rr_storage)
add_test(NAME extblob COMMAND test_extblob)

add_executable(test_extfile test_extfile.c)
target_link_libraries(test_extfile PRIVATE rr_storage)
add_test(NAME extfile COMMAND test_extfile)

add_executable(test_metafile test_metafile.c)
target_link_libraries(test_metafile PRIVATE rr_storage)
add_test(NAME metafile COMMAND test_metafile)

add_executable(test_segment test_segment.c)
target_link_libraries(test_segment PRIVATE rr_storage)
add_test(NAME segment COMMAND test_segment)

add_executable(test_topic_reader test_topic_reader.c)
target_link_libraries(test_topic_reader PRIVATE rr_storage)
add_test(NAME topic_reader COMMAND test_topic_reader)

add_executable(test_txlog test_txlog.c)
target_link_libraries(test_txlog PRIVATE rr_storage)
add_test(NAME txlog COMMAND test_txlog)

add_executable(test_txlog_reader test_txlog_reader.c)
target_link_libraries(test_txlog_reader PRIVATE rr_storage)
add_test(NAME txlog_reader COMMAND test_txlog_reader)

add_executable(test_idindex test_idindex.c)
target_link_libraries(test_idindex PRIVATE rr_storage)
add_test(NAME idindex COMMAND test_idindex)

add_executable(test_votefile test_votefile.c)
target_link_libraries(test_votefile PRIVATE rr_storage)
add_test(NAME votefile COMMAND test_votefile)

add_executable(test_seqindex test_seqindex.c)
target_link_libraries(test_seqindex PRIVATE rr_storage)
add_test(NAME seqindex COMMAND test_seqindex)

rr_apply_quarantine()

add_executable(bench_meta_save bench_meta_save.c)
target_link_libraries(bench_meta_save PRIVATE rr_storage)
add_test(NAME bench_meta_save_smoke COMMAND bench_meta_save --topics=10 --runs=3)
