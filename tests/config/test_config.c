/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/config/config.h"
#include "ratchet/config/config_diff.h"
#include "ratchet/config/config_memory.h"
#include "ratchet/platform/file.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define PATH "test_config.tmp"

static rr_config_t cfg;
static char err[256];

static int write_text(const char *text, size_t len)
{
	rr_file_t f;

	rr_file_unlink(PATH);
	CHECK(rr_file_open(PATH, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f) == RR_OK);
	CHECK(rr_file_pwrite(&f, text, len, 0) == RR_OK);
	rr_file_close(&f);
	return 0;
}

static rr_status_t load(const char *text, const char *datadir)
{
	if (write_text(text, strlen(text)) != 0) {
		return RR_ERR_IO;
	}

	rr_config_defaults(&cfg);
	err[0] = '\0';
	return rr_config_load(&cfg, datadir, PATH, err, sizeof(err));
}

static int test_extensions(void)
{
	char text[2048];

	/* A file name goes in extension_path, which starts at the data directory. */
	CHECK(load("[extensions]\nextension = a.so\nextension = /opt/rr/b.so\n", "/d") == RR_OK);
	CHECK(cfg.global.extension_count == 2);
	CHECK(strcmp(cfg.global.extensions[0].path, "/d/lib/extensions/a.so") == 0);
	CHECK(strcmp(cfg.global.extensions[1].path, "/opt/rr/b.so") == 0);

	CHECK(load("[extensions]\nextension_path = /opt/ext\nextension = a.so\n", "/d") == RR_OK);
	CHECK(strcmp(cfg.global.extensions[0].path, "/opt/ext/a.so") == 0);
	CHECK(load("[extensions]\nextension_path = ext\nextension = a.so\n", "/d") == RR_OK);
	CHECK(strcmp(cfg.global.extensions[0].path, "/d/ext/a.so") == 0);

	CHECK(load("[extensions]\n", "/d") == RR_OK);
	CHECK(cfg.global.extension_count == 0);
	CHECK(strcmp(cfg.global.extension_path, "/d/lib/extensions") == 0);

	const char *bad[] = {"", "a/b.so", "../a.so", "..", ".hidden.so", "a b.so", "a..so", "x;y.so"};

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		snprintf(text, sizeof(text), "[extensions]\nextension = %s\n", bad[i]);
		CHECK(load(text, "/d") != RR_OK);
		CHECK(strstr(err, "extension") != NULL);
	}

	CHECK(load("[extensions]\nextension = a.so\nextension = a.so\n", "/d") != RR_OK);

	/* An empty extension_path leaves a bare file name with no folder. An absolute path still works.
	 */
	CHECK(load("[extensions]\nextension_path =\nextension = a.so\n", "/d") != RR_OK);
	CHECK(strstr(err, "extension_path") != NULL);
	CHECK(load("[extensions]\nextension_path =\nextension = /opt/a.so\n", "/d") == RR_OK);

	/* The old key is gone. */
	CHECK(load("[extensions]\nload = x\n", "/d") != RR_OK);
	CHECK(strstr(err, "load") != NULL);

	text[0] = '\0';
	strcat(text, "[extensions]\n");

	for (unsigned i = 0; i <= RR_EXTENSIONS_MAX; i++) {
		char line[64];

		snprintf(line, sizeof(line), "extension = e%u.so\n", i);
		strcat(text, line);
	}

	CHECK(load(text, "/d") != RR_OK);
	return 0;
}

static int test_defaults_and_validate(void)
{
	rr_config_defaults(&cfg);
	CHECK(cfg.global.encryption_enabled && cfg.topic_defaults.encryption_enabled);
	CHECK(cfg.topic_defaults.partitions == 2 && cfg.global.writer_threads == 0);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);

	strcpy(cfg.global.tls_cert_path, "c.pem");
	strcpy(cfg.global.tls_key_path, "k.pem");
	strcpy(cfg.global.tls_ca_path, "ca.pem");
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);

	strcpy(cfg.global.kek_path, "kek.bin");
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	return 0;
}

static int test_example_file(void)
{
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, "/srv/rr", RR_EXAMPLE_CONF, err, sizeof(err)) == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(strcmp(cfg.global.tls_cert_path, RR_EXAMPLE_ETC "/tls/server.pem") == 0);
	CHECK(strcmp(cfg.global.kek_path, RR_EXAMPLE_ETC "/keys/kek.bin") == 0);
	CHECK(cfg.global.listen_port == 7443 && cfg.global.network_threads == 4);
	CHECK(cfg.global.node_connection_threads == 1);
	CHECK(cfg.global.flusher_idle_poll_ms == 100 && cfg.global.log_level == RR_LOG_INFO);
	CHECK(cfg.global.log_format == RR_LOG_FORMAT_TEXT);
	CHECK(cfg.global.flusher_queue_entries == 4096);
	CHECK(cfg.global.txn_timeout_ms == 30000 && cfg.global.txn_max_bytes == (16ull << 20));
	CHECK(cfg.global.txn_max_messages == 1000 && cfg.global.txn_staging_bytes == (256ull << 20));
	CHECK(cfg.global.prepared_txn_max_age_ms == 0 &&
	      cfg.global.decided_txn_retention_ms == 30ull * 86400ull * 1000ull);
	CHECK(cfg.global.prepared_txn_max_count == 10000 &&
	      cfg.global.prepared_txn_max_bytes == (1ull << 30));
	CHECK(cfg.global.ack_flush_interval_ms == 200);
	CHECK(cfg.global.owner_timeout_ms == 5000);
	CHECK(cfg.global.window_messages == 1000 && cfg.global.batch_messages == 100 &&
	      cfg.global.batch_max_messages == 4096);
	CHECK(cfg.global.batch_bytes == (1u << 20) && cfg.global.batch_max_bytes == (8u << 20));
	CHECK(cfg.global.txlog_file_bytes == (256ull << 20));
	CHECK(cfg.global.cluster_txlog_file_bytes == (16ull << 20));
	CHECK(cfg.global.checkpoint_interval_ms == 30000 &&
	      cfg.global.txlog_retain_bytes == (1ull << 30));
	CHECK(cfg.global.retention_check_interval_ms == 60000);
	CHECK(cfg.global.synced_mark_interval_ms == 1000);
	CHECK(cfg.global.segment_writeback_bytes == (8ull << 20) &&
	      cfg.global.segment_writeback_ms == 1000);
	CHECK(cfg.global.server_role == RR_ROLE_STANDALONE && cfg.global.tag_count == 0);
	CHECK(cfg.global.peer_queue_bytes == (64ull << 20));
	CHECK(cfg.global.accept_clients && cfg.global.max_connections == 256);
	CHECK(cfg.global.client_keepalive_ms == 30000);
	CHECK(cfg.global.client_send_buffer_bytes == (1ull << 20) &&
	      cfg.global.client_send_stall_ms == 10000 && cfg.global.client_max_in_flight == 16);
	CHECK(cfg.global.handshake_timeout_ms == 1000);
	CHECK(cfg.global.admin_principal[0] == '\0');
	CHECK(strcmp(cfg.global.peer_tls_ca_path, RR_EXAMPLE_ETC "/tls/nodes-ca.pem") == 0);

	const rr_topic_defaults_t *t = &cfg.topic_defaults;

	CHECK(t->partitions == 4 && t->segment_bytes == (1ull << 30));
	CHECK(t->retention_ms == 7ull * 86400 * 1000 && t->max_message_bytes == (1u << 20));
	return 0;
}

static int test_values(void)
{
	static const char text[] = "# a comment\n"
	                           "; another\n"
	                           "\n"
	                           "[server]\r\n"
	                           "  listen_addr =  127.0.0.1  \r\n"
	                           "listen_port=9000\n"
	                           "tls_cert = /abs/c.pem\n"
	                           "tls_key = rel/k.pem\n"
	                           "tls_ca = ca.pem\n"
	                           "[resources]\n"
	                           "network_threads = 3\n"
	                           "writer_threads = 5\n"
	                           "[storage]\n"
	                           "flusher_idle_poll_ms = 25\n"
	                           "flusher_queue_entries = 128\n"
	                           "[logging]\n"
	                           "level = trace\n"
	                           "format = json\n"
	                           "[security]\n"
	                           "file_encryption_enabled = false\n"
	                           "[security]\n"
	                           "kek_path = keys/kek.bin\n"
	                           "[transactions]\n"
	                           "txn_timeout_ms = 1500\n"
	                           "[topic_defaults]\n"
	                           "retention = 36h\n"
	                           "segment_bytes = 64MB\n"
	                           "max_message_bytes = 8MB\n"
	                           "encryption = true\n";

	CHECK(load(text, "/data") == RR_OK);
	CHECK(strcmp(cfg.global.listen_addr, "127.0.0.1") == 0 && cfg.global.listen_port == 9000);
	CHECK(strcmp(cfg.global.tls_cert_path, "/abs/c.pem") == 0);
	CHECK(strcmp(cfg.global.tls_key_path, "/data/rel/k.pem") == 0);
	CHECK(cfg.global.network_threads == 3 && cfg.global.writer_threads == 5);
	CHECK(!cfg.global.encryption_enabled && cfg.global.txn_timeout_ms == 1500);
	CHECK(cfg.global.flusher_idle_poll_ms == 25 && cfg.global.log_level == RR_LOG_TRACE);
	CHECK(cfg.global.flusher_queue_entries == 128 && cfg.global.log_format == RR_LOG_FORMAT_JSON);
	CHECK(strcmp(cfg.global.kek_path, "/data/keys/kek.bin") == 0);
	CHECK(strcmp(cfg.global.data_dir, "/data/topics") == 0);

	const rr_topic_defaults_t *t = &cfg.topic_defaults;

	CHECK(t->retention_ms == 36ull * 3600 * 1000 && t->segment_bytes == (64ull << 20));
	CHECK(t->max_message_bytes == (8u << 20));
	CHECK(t->partitions == 2 && t->encryption_enabled);
	return 0;
}

static int test_unset_defaults_follow_global(void)
{
	CHECK(load("[resources]\nwriter_threads = 7\n[security]\nfile_encryption_enabled = false\n",
	           "/d") == RR_OK);
	CHECK(cfg.topic_defaults.partitions == 2 && !cfg.topic_defaults.encryption_enabled);
	CHECK(cfg.topic_defaults.segment_bytes == (1ull << 30));

	CHECK(load("[topic_defaults]\npartitions = 2\nencryption = false\n[resources]\n"
	           "writer_threads = 7\n",
	           "/d") == RR_OK);
	CHECK(cfg.topic_defaults.partitions == 2 && !cfg.topic_defaults.encryption_enabled);
	CHECK(cfg.global.encryption_enabled);
	return 0;
}

static int test_directory_of_file(void)
{
	char want[RR_PATH_MAX];
	const char *def = rr_config_default_datadir();

	/* No -D: the compiled-in data directory, wherever the config file is. */
	CHECK(def[0] == '/');
	CHECK(rr_config_default_path()[0] == '/');
	CHECK(load("[security]\nkek_path = k.bin\n", NULL) == RR_OK);
	CHECK(strcmp(cfg.global.datadir, def) == 0);
	snprintf(want, sizeof(want), "%s/k.bin", def);
	CHECK(strcmp(cfg.global.kek_path, want) == 0);
	snprintf(want, sizeof(want), "%s/txlog", def);
	CHECK(strcmp(cfg.global.txlog_dir, want) == 0);

	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, NULL, RR_EXAMPLE_CONF, err, sizeof(err)) == RR_OK);
	CHECK(strcmp(cfg.global.datadir, def) == 0);

	/* -D wins. */
	CHECK(load("", "/srv/rr") == RR_OK);
	CHECK(strcmp(cfg.global.datadir, "/srv/rr") == 0);
	CHECK(strcmp(cfg.global.txlog_dir, "/srv/rr/txlog") == 0);
	return 0;
}

static int expect_error(const char *text, const char *needle)
{
	CHECK(load(text, "/d") == RR_ERR_INVALID);
	CHECK(strstr(err, needle) != NULL);
	return 0;
}

/* A failure names the setting and shows the value that caused it. */
static int test_error_values(void)
{
	char text[512];
	const char *base =
	    "[server]\ntls_cert = c\ntls_key = k\ntls_ca = a\n[security]\nkek_path = kek\n";

	CHECK(expect_error("[server]\naccept_clients = yes\n", "accept_clients = yes") == 0);
	CHECK(expect_error("[server]\nlisten_port = 70000\n", "listen_port = 70000") == 0);

	snprintf(text, sizeof(text), "%s[storage]\nflusher_idle_poll_ms = 60001\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "flusher_idle_poll_ms = 60001") != NULL);

	snprintf(text, sizeof(text), "%s[storage]\nflusher_queue_entries = 63\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "flusher_queue_entries = 63") != NULL);

	snprintf(text, sizeof(text), "%s[storage]\ntxlog_file_bytes = 127MB\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "txlog_file_bytes") != NULL);

	snprintf(text, sizeof(text), "%s[storage]\ntxlog_file_bytes = 1GB\n", base);
	CHECK(load(text, "/d") == RR_OK && cfg.global.txlog_file_bytes == (1ull << 30));
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text), "%s[storage]\ntxlog_file_bytes = 128MB\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text), "%s[storage]\ncluster_txlog_file_bytes = 1023KB\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "cluster_txlog_file_bytes") != NULL);

	snprintf(text, sizeof(text), "%s[storage]\ncluster_txlog_file_bytes = 1MB\n", base);
	CHECK(load(text, "/d") == RR_OK && cfg.global.cluster_txlog_file_bytes == (1ull << 20));
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text), "%s[storage]\ncheckpoint_interval = 999ms\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "checkpoint_interval") != NULL);

	snprintf(text, sizeof(text), "%s[storage]\nsynced_mark_interval = off\n", base);
	CHECK(load(text, "/d") == RR_OK &&
	      cfg.global.synced_mark_interval_ms == RR_CONFIG_DURATION_OFF);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text), "%s[storage]\nsynced_mark_interval = 0\n", base);
	CHECK(load(text, "/d") == RR_OK && cfg.global.synced_mark_interval_ms == 0);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text), "%s[storage]\nsynced_mark_interval = 1h\n", base);
	CHECK(load(text, "/d") == RR_OK && cfg.global.synced_mark_interval_ms == 3600000);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text), "%s[storage]\nsynced_mark_interval = 61m\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "synced_mark_interval = 3660000 ms") != NULL);

	snprintf(text, sizeof(text), "%s[storage]\nsynced_mark_interval = never\n", base);
	CHECK(load(text, "/d") != RR_OK);

	snprintf(text, sizeof(text), "%s[storage]\nretention_check_interval = 999ms\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "retention_check_interval") != NULL);

	snprintf(text, sizeof(text), "%s[storage]\nretention_check_interval = 1h\n", base);
	CHECK(load(text, "/d") == RR_OK && cfg.global.retention_check_interval_ms == 3600000);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text), "%s[storage]\ncheckpoint_interval = 1h\ntxlog_retain_bytes = 0\n",
	         base);
	CHECK(load(text, "/d") == RR_OK && cfg.global.checkpoint_interval_ms == 3600000);
	CHECK(cfg.global.txlog_retain_bytes == 0);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text), "%s[storage]\ntxlog_retain_bytes = 2TB\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "txlog_retain_bytes") != NULL);

	snprintf(text, sizeof(text),
	         "%s[storage]\nsegment_writeback_bytes = 0\nsegment_writeback_interval = 0\n", base);
	CHECK(load(text, "/d") == RR_OK && cfg.global.segment_writeback_bytes == 0);
	CHECK(cfg.global.segment_writeback_ms == 0);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text),
	         "%s[storage]\nsegment_writeback_bytes = 1MB\nsegment_writeback_interval = 100ms\n",
	         base);
	CHECK(load(text, "/d") == RR_OK && rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text), "%s[storage]\nsegment_writeback_bytes = 1GB\n", base);
	CHECK(load(text, "/d") == RR_OK && rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text), "%s[storage]\nsegment_writeback_bytes = 1023KB\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "segment_writeback_bytes = 1047552") != NULL);

	snprintf(text, sizeof(text), "%s[storage]\nsegment_writeback_bytes = 1025MB\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "segment_writeback_bytes") != NULL);

	snprintf(text, sizeof(text), "%s[storage]\nsegment_writeback_interval = 99ms\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "segment_writeback_interval = 99 ms") != NULL);

	snprintf(text, sizeof(text),
	         "%s[storage]\ncheckpoint_interval = 2s\nsegment_writeback_interval = 2s\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "checkpoint_interval = 2000 ms") != NULL);

	snprintf(text, sizeof(text),
	         "%s[storage]\ncheckpoint_interval = 2s\nsegment_writeback_interval = 1999ms\n", base);
	CHECK(load(text, "/d") == RR_OK && rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text), "%s[topic_defaults]\nmax_message_bytes = 9MB\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "max_message_bytes = 9437184") != NULL);

	CHECK(load("[server]\nlisten_port = 1\n", "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "tls_cert = ''") != NULL);
	return 0;
}

static int test_errors(void)
{
	CHECK(expect_error("[server]\nbogus = 1\n", "line 2: unknown setting: bogus") == 0);
	CHECK(expect_error("[nope]\n", "line 1: unknown section: nope") == 0);
	CHECK(expect_error("listen_port = 1\n", "line 1: setting outside a section") == 0);
	CHECK(expect_error("[server]\nlisten_port = 70000\n", "line 2: invalid value for") == 0);
	CHECK(expect_error("[server]\nlisten_port = -1\n", "line 2: invalid value for") == 0);
	CHECK(expect_error("[server]\nlisten_port = \n", "line 2: invalid value for") == 0);
	CHECK(expect_error("[server]\nlisten_port = 1x\n", "invalid value") == 0);
	CHECK(expect_error("[server]\nlisten_port\n", "line 2: expected name = value") == 0);
	CHECK(expect_error("[server]\n= 5\n", "line 2: setting has no name") == 0);
	CHECK(expect_error("[server\n", "line 1: section header has no closing bracket") == 0);
	CHECK(expect_error("[server]\naccept_clients = yes\n", "invalid value for: accept_clients") ==
	      0);
	CHECK(expect_error("[logging]\nlevel = verbose\n", "invalid value for: level") == 0);
	CHECK(expect_error("[logging]\nlevel = INFO\n", "invalid value for: level") == 0);
	CHECK(expect_error("[logging]\nformat = xml\n", "invalid value for: format") == 0);
	CHECK(expect_error("[logging]\nformat = JSON\n", "invalid value for: format") == 0);
	CHECK(expect_error("[topic_defaults]\nretention = 7\n", "invalid value for: retention") == 0);
	CHECK(expect_error("[topic_defaults]\nretention = 7w\n", "invalid value for: retention") == 0);
	CHECK(expect_error("[topic_defaults]\nsegment_bytes = 99999999999999TB\n", "invalid") == 0);
	CHECK(expect_error("[topic_defaults]\nsegment_bytes = 1gb\n", "invalid value") == 0);
	CHECK(expect_error("[topic_defaults]\nsegment_bytes = 1GiB\n", "invalid value") == 0);
	CHECK(expect_error("[topic_defaults]\nsegment_bytes = 1 GB\n", "invalid value") == 0);
	CHECK(expect_error("[topic_defaults]\nsegment_bytes = GB\n", "invalid value") == 0);
	CHECK(expect_error("[consume]\nbatch_bytes = 8GB\n", "invalid value") == 0);
	CHECK(expect_error("[topic_defaults]\nlisten_port = 1\n", "unknown setting: listen_port") == 0);
	CHECK(expect_error("[server]\npartitions = 1\n", "unknown setting: partitions") == 0);
	CHECK(expect_error("[topic orders]\npartitions = 8\n",
	                   "line 1: unknown section: topic orders") == 0);
	CHECK(expect_error("[resources]\nmax_memory = 4GB\n", "unknown setting: max_memory") == 0);
	CHECK(expect_error("[resources]\nindexer_threads = 1\n", "unknown setting: indexer_threads") ==
	      0);
	CHECK(expect_error("[resources]\npin_threads = true\n", "unknown setting: pin_threads") == 0);
	CHECK(expect_error("[storage]\nfsync_policy = group\n", "unknown setting: fsync_policy") == 0);
	CHECK(expect_error("[resources]\nmax_writer_backlog_memory = 64MB\n",
	                   "unknown setting: max_writer_backlog_memory") == 0);
	CHECK(expect_error("[storage]\ngroup_commit_max_delay_us = 200\n",
	                   "unknown setting: group_commit_max_delay_us") == 0);
	CHECK(expect_error("[topic_defaults]\nretention_bytes = 1GB\n",
	                   "unknown setting: retention_bytes") == 0);
	CHECK(expect_error("[topic_defaults]\nindex_interval_bytes = 4096\n",
	                   "unknown setting: index_interval_bytes") == 0);
	CHECK(expect_error("[topic_defaults]\ntime_index_interval_ms = 1000\n",
	                   "unknown setting: time_index_interval_ms") == 0);

	static char long_line[5000];

	memset(long_line, 'a', sizeof(long_line) - 1);
	long_line[sizeof(long_line) - 1] = '\0';
	CHECK(expect_error(long_line, "line 1: line is too long: at most 2304 bytes") == 0);

	char long_value[600];

	memcpy(long_value, "[server]\ntls_cert = ", 20);
	memset(long_value + 20, 'p', sizeof(long_value) - 21);
	long_value[sizeof(long_value) - 1] = '\0';
	CHECK(expect_error(long_value,
	                   "value is too long: tls_cert (length = 579, at most 511 bytes)") == 0);

	CHECK(write_text("[server]\0\n", 10) == 0);
	rr_config_defaults(&cfg);
	CHECK(rr_config_load(&cfg, "/d", PATH, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "NUL") != NULL);

	CHECK(rr_config_load(&cfg, "/d", "does-not-exist.conf", err, sizeof(err)) == RR_ERR_NOT_FOUND);
	CHECK(rr_config_load(&cfg, "/d", ".", err, sizeof(err)) == RR_ERR_INVALID);

	char deep[RR_PATH_MAX];

	memset(deep, 'x', sizeof(deep) - 1);
	deep[sizeof(deep) - 1] = '\0';
	CHECK(load("[security]\nkek_path = kek\n", deep) == RR_ERR_INVALID);
	CHECK(strstr(err, "too long") != NULL);
	return 0;
}

static int test_validate_topic_defaults(void)
{
	static const char base[] =
	    "[server]\ntls_cert = c\ntls_key = k\ntls_ca = a\n[security]\nkek_path = kek\n";
	char text[512];

	snprintf(text, sizeof(text), "%s[topic_defaults]\npartitions = 3\n", base);
	CHECK(load(text, "/d") == RR_OK && rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	const char *bad[] = {
	    "[topic_defaults]\npartitions = 0\n",
	    "[topic_defaults]\npartitions = 65\n",
	    "[resources]\nwriter_threads = 65\n",
	    "[topic_defaults]\nsegment_bytes = 0\n",
	    "[topic_defaults]\nsegment_bytes = 15MB\n",
	    "[topic_defaults]\nmax_message_bytes = 9MB\n",
	    "[topic_defaults]\nmax_message_bytes = 0\n",
	    "[security]\nfile_encryption_enabled = false\n[topic_defaults]\nencryption = true\n",
	    "[server]\nlisten_port = 0\n",
	    "[storage]\nflusher_idle_poll_ms = 0\n",
	    "[storage]\nflusher_idle_poll_ms = 60001\n",
	    "[storage]\nflusher_queue_entries = 63\n",
	    "[storage]\nflusher_queue_entries = 1048577\n",
	    "[storage]\ntxlog_file_bytes = 127MB\n",
	    "[storage]\ntxlog_file_bytes = 1025MB\n",
	    "[storage]\ncluster_txlog_file_bytes = 1023KB\n",
	    "[storage]\ncluster_txlog_file_bytes = 1025MB\n",
	    "[storage]\ncheckpoint_interval = 999ms\n",
	    "[storage]\ncheckpoint_interval = 2h\n",
	    "[storage]\nsynced_mark_interval = 2h\n",
	    "[storage]\nretention_check_interval = 999ms\n",
	    "[storage]\nretention_check_interval = 2h\n",
	    "[storage]\ntxlog_retain_bytes = 2TB\n",
	    "[transactions]\ntxn_timeout_ms = 0\n",
	    "[transactions]\ntxn_max_bytes = 0\n",
	    "[transactions]\ntxn_max_bytes = 65MB\n",
	    "[transactions]\ntxn_max_bytes = 512KB\n",
	    "[transactions]\ntxn_max_messages = 0\n",
	    "[transactions]\ntxn_max_messages = 10001\n",
	    "[transactions]\ntxn_staging_bytes = 8MB\n",
	    "[transactions]\ntxn_staging_bytes = 2TB\n",
	    "[transactions]\nprepared_txn_max_age = 500ms\n",
	    "[transactions]\nprepared_txn_max_age = 4000d\n",
	    "[transactions]\ndecided_txn_retention = 59m\n",
	    "[transactions]\ndecided_txn_retention = 4000d\n",
	    "[transactions]\nprepared_txn_max_count = 0\n",
	    "[transactions]\nprepared_txn_max_count = 1000001\n",
	    "[transactions]\nprepared_txn_max_bytes = 8MB\n",
	    "[transactions]\nprepared_txn_max_bytes = 2TB\n",
	    "[consume]\nack_flush_interval = 9ms\n",
	    "[consume]\nack_flush_interval = 61s\n",
	    "[consume]\nowner_timeout = 999ms\n",
	    "[consume]\nowner_timeout = 2h\n",
	    "[consume]\nwindow_messages = 0\n",
	    "[consume]\nwindow_messages = 1000001\n",
	    "[consume]\nbatch_messages = 0\n",
	    "[consume]\nbatch_messages = 4097\n",
	    "[consume]\nbatch_max_messages = 0\n",
	    "[consume]\nbatch_max_messages = 4097\n",
	    "[consume]\nbatch_messages = 50\nbatch_max_messages = 49\n",
	    "[consume]\nbatch_bytes = 1KB\n",
	    "[consume]\nbatch_max_bytes = 9MB\n",
	    "[consume]\nbatch_bytes = 2MB\nbatch_max_bytes = 1MB\n"};

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		snprintf(text, sizeof(text), "%s%s", base, bad[i]);
		CHECK(load(text, "/d") == RR_OK);
		CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	}

	snprintf(text, sizeof(text), "%s[topic_defaults]\nsegment_bytes = 0\n", base);
	CHECK(load(text, "/d") == RR_OK);
	cfg.global.segment_bytes_min = 0;
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "segment_bytes must not be 0") != NULL);

	snprintf(text, sizeof(text), "%s[topic_defaults]\nmax_message_bytes = 8MB\n", base);
	CHECK(load(text, "/d") == RR_OK && rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text),
	         "%s[transactions]\ntxn_max_bytes = 64MB\ntxn_max_messages = 10000\n"
	         "txn_staging_bytes = 64MB\n",
	         base);
	CHECK(load(text, "/d") == RR_OK && rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(cfg.global.txn_max_bytes == (64ull << 20) && cfg.global.txn_max_messages == 10000);

	snprintf(text, sizeof(text), "%s[transactions]\ntxn_max_bytes = 512KB\n", base);
	CHECK(load(text, "/d") == RR_OK &&
	      rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "txn_max_bytes = 524288") != NULL);

	snprintf(text, sizeof(text),
	         "%s[transactions]\nprepared_txn_max_age = 7d\ndecided_txn_retention = 1h\n"
	         "prepared_txn_max_count = 5\nprepared_txn_max_bytes = 64MB\n",
	         base);
	CHECK(load(text, "/d") == RR_OK && rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(cfg.global.prepared_txn_max_age_ms == 7ull * 86400ull * 1000ull);
	CHECK(cfg.global.decided_txn_retention_ms == 3600ull * 1000ull);
	CHECK(cfg.global.prepared_txn_max_count == 5);

	snprintf(text, sizeof(text), "%s[consume]\nack_flush_interval = 1s\n", base);
	CHECK(load(text, "/d") == RR_OK && rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(cfg.global.ack_flush_interval_ms == 1000);

	snprintf(text, sizeof(text), "%s[consume]\nack_flush_interval = 5ms\n", base);
	CHECK(load(text, "/d") == RR_OK &&
	      rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "ack_flush_interval = 5 ms") != NULL);

	snprintf(text, sizeof(text), "%s[consume]\nowner_timeout = 30s\n", base);
	CHECK(load(text, "/d") == RR_OK && rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(cfg.global.owner_timeout_ms == 30000);

	snprintf(text, sizeof(text),
	         "%s[consume]\nwindow_messages = 5\nbatch_messages = 2\nbatch_max_messages = 8\n"
	         "batch_bytes = 64KB\nbatch_max_bytes = 2MB\n",
	         base);
	CHECK(load(text, "/d") == RR_OK && rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(cfg.global.window_messages == 5 && cfg.global.batch_messages == 2 &&
	      cfg.global.batch_max_messages == 8);
	CHECK(cfg.global.batch_bytes == (64u << 10) && cfg.global.batch_max_bytes == (2u << 20));

	snprintf(text, sizeof(text), "%s[consume]\nwindow_messages = 0\n", base);
	CHECK(load(text, "/d") == RR_OK &&
	      rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "window_messages = 0") != NULL);

	snprintf(text, sizeof(text), "%s[consume]\nbatch_bytes = 2MB\nbatch_max_bytes = 1MB\n", base);
	CHECK(load(text, "/d") == RR_OK &&
	      rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "batch_bytes = 2097152") != NULL &&
	      strstr(err, "batch_max_bytes = 1048576") != NULL);

	snprintf(text, sizeof(text), "%s[topic_defaults]\npartitions = 64\n", base);
	CHECK(load(text, "/d") == RR_OK && rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	snprintf(text, sizeof(text), "%s[resources]\nwriter_threads = 64\n", base);
	CHECK(load(text, "/d") == RR_OK && rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(cfg.topic_defaults.partitions == 2);

	snprintf(text, sizeof(text), "%s[resources]\nwriter_threads = 0\n", base);
	CHECK(load(text, "/d") == RR_OK && rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(cfg.global.writer_threads == 0);
	return 0;
}

static int test_role_zone_tags(void)
{
	static const char base[] =
	    "[server]\ntls_cert = c\ntls_key = k\ntls_ca = a\n[security]\nkek_path = kek\n";
	char text[1024];

	rr_config_defaults(&cfg);
	CHECK(cfg.global.server_role == RR_ROLE_STANDALONE);
	CHECK(cfg.global.zone[0] == '\0' && cfg.global.tag_count == 0);

	const char *names[] = {"standalone", "clustered", "read_replica"};

	for (size_t i = 0; i < 3; i++) {
		snprintf(text, sizeof(text), "%s[server]\nserver_role = %s\n", base, names[i]);
		CHECK(load(text, "/d") == RR_OK);
		CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
		CHECK((size_t) cfg.global.server_role == i);
	}

	snprintf(text, sizeof(text), "%s[server]\nserver_role = leader\n", base);
	CHECK(load(text, "/d") == RR_ERR_INVALID);
	CHECK(strstr(err, "server_role") != NULL);

	snprintf(text, sizeof(text), "%s[server]\nzone = rack-1.a_b\ntags = ssd, eu ,Fast\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(strcmp(cfg.global.zone, "rack-1.a_b") == 0 && cfg.global.tag_count == 3);
	CHECK(strcmp(cfg.global.tags[0], "ssd") == 0 && strcmp(cfg.global.tags[1], "eu") == 0 &&
	      strcmp(cfg.global.tags[2], "Fast") == 0);

	snprintf(text, sizeof(text), "%s[server]\ntags =\n", base);
	CHECK(load(text, "/d") == RR_OK && cfg.global.tag_count == 0);

	char label[RR_ZONE_MAX + 8];

	memset(label, 'z', RR_ZONE_MAX);
	label[RR_ZONE_MAX] = '\0';
	snprintf(text, sizeof(text), "%s[server]\nzone = %s\n", base, label);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);

	memset(label, 'z', RR_ZONE_MAX + 1u);
	label[RR_ZONE_MAX + 1u] = '\0';
	snprintf(text, sizeof(text), "%s[server]\nzone = %s\n", base, label);
	CHECK(load(text, "/d") == RR_ERR_INVALID);

	snprintf(text, sizeof(text), "%s[server]\nzone = a b\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "zone = 'a b'") != NULL);

	const char *bad_tags[] = {"tags = a,,b", "tags = a,a", "tags = a b", "tags = k=v",
	                          "tags = a,b,c,d,e,f,g,h,i"};

	for (size_t i = 0; i < sizeof(bad_tags) / sizeof(bad_tags[0]); i++) {
		snprintf(text, sizeof(text), "%s[server]\n%s\n", base, bad_tags[i]);
		CHECK(load(text, "/d") == RR_ERR_INVALID);
		CHECK(strstr(err, "tags") != NULL);
	}

	memset(label, 't', RR_TAG_MAX + 1u);
	label[RR_TAG_MAX + 1u] = '\0';
	snprintf(text, sizeof(text), "%s[server]\ntags = %s\n", base, label);
	CHECK(load(text, "/d") == RR_ERR_INVALID);

	memset(label, 't', RR_TAG_MAX);
	label[RR_TAG_MAX] = '\0';
	snprintf(text, sizeof(text), "%s[server]\ntags = %s\n", base, label);
	CHECK(load(text, "/d") == RR_OK && strlen(cfg.global.tags[0]) == RR_TAG_MAX);

	rr_config_defaults(&cfg);
	CHECK(cfg.global.prepare_hold_timeout_ms == 60000);
	snprintf(text, sizeof(text), "%s[cluster]\nprepare_hold_timeout = 5s\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(cfg.global.prepare_hold_timeout_ms == 5000);

	const char *bad_timeout[] = {"prepare_hold_timeout = 999ms", "prepare_hold_timeout = 2h"};

	for (size_t i = 0; i < sizeof(bad_timeout) / sizeof(bad_timeout[0]); i++) {
		snprintf(text, sizeof(text), "%s[cluster]\n%s\n", base, bad_timeout[i]);
		CHECK(load(text, "/d") == RR_OK);
		CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
		CHECK(strstr(err, "prepare_hold_timeout = ") != NULL);
	}

	CHECK(rr_config_reload_class("cluster", "prepare_hold_timeout") == RR_RELOAD_RESTART);
	CHECK(rr_config_reload_class("server", "server_role") == RR_RELOAD_RESTART);
	CHECK(rr_config_reload_class("server", "zone") == RR_RELOAD_RESTART);
	CHECK(rr_config_reload_class("server", "tags") == RR_RELOAD_RESTART);
	return 0;
}

static int test_cluster(void)
{
	static const char base[] =
	    "[server]\ntls_cert = c\ntls_key = k\ntls_ca = a\n[security]\nkek_path = kek\n";
	char text[512];

	rr_config_defaults(&cfg);

	/* The keys of the old founding by file are refused with a pointer to rr_cluster. */
	const char *removed[] = {"peer = a:1", "peers = a:1", "bootstrap = true"};

	for (size_t i = 0; i < sizeof(removed) / sizeof(removed[0]); i++) {
		snprintf(text, sizeof(text), "[cluster]\n%s\n", removed[i]);
		CHECK(load(text, "/d") == RR_ERR_INVALID);
		CHECK(strstr(err, "peer and bootstrap are removed") != NULL);
	}

	CHECK(load("[cluster]\nnode_id = 2\n", "/d") == RR_ERR_INVALID);
	CHECK(strstr(err, "node_id is removed") != NULL);

	CHECK(load("[cluster]\npeer_id_prefix = spiffe://x/n/\n", "/d") == RR_ERR_INVALID);
	CHECK(strstr(err, "peer_id_prefix is removed") != NULL);

	snprintf(text, sizeof(text), "%s[cluster]\npeer_queue_bytes = 8MB\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(cfg.global.peer_queue_bytes == (8ull << 20));

	const char *bad_queue[] = {"peer_queue_bytes = 1023KB", "peer_queue_bytes = 2GB"};

	for (size_t i = 0; i < sizeof(bad_queue) / sizeof(bad_queue[0]); i++) {
		snprintf(text, sizeof(text), "%s[cluster]\n%s\n", base, bad_queue[i]);
		CHECK(load(text, "/d") == RR_OK);
		CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
		CHECK(strstr(err, "peer_queue_bytes = ") != NULL);
	}

	snprintf(text, sizeof(text), "%s[cluster]\nnon_voting = true\n", base);
	CHECK(load(text, "/d") != RR_OK);

	/* The cluster-wide settings are not in rr.conf: the error points to rr_cluster. */
	const char *cluster_wide[] = {"max_frame_bytes = 1MB", "max_inflight_appends = 16",
	                              "min_voters = 2"};

	for (size_t i = 0; i < sizeof(cluster_wide) / sizeof(cluster_wide[0]); i++) {
		snprintf(text, sizeof(text), "%s[cluster]\n%s\n", base, cluster_wide[i]);
		CHECK(load(text, "/d") == RR_ERR_INVALID);
		CHECK(i == 2 || strstr(err, "rr_cluster start-cluster") != NULL);
	}

	rr_config_defaults(&cfg);
	CHECK(cfg.global.extension_count == 0);
	CHECK(cfg.global.peer_queue_bytes == (64ull << 20));
	return 0;
}

static int test_client_settings(void)
{
	static const char base[] =
	    "[server]\ntls_cert = c\ntls_key = k\ntls_ca = a\n[security]\nkek_path = kek\n";
	char text[512];

	rr_config_defaults(&cfg);
	CHECK(cfg.global.accept_clients && cfg.global.max_connections == 256);
	CHECK(cfg.global.reserved_monitor_connections == 1 &&
	      cfg.global.reserved_admin_connections == 4);
	CHECK(cfg.global.admin_principal[0] == '\0' && cfg.global.peer_tls_ca_path[0] == '\0');

	snprintf(text, sizeof(text), "%s[server]\npeer_tls_ca = nodes.pem\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(strcmp(cfg.global.peer_tls_ca_path, "/d/nodes.pem") == 0);

	snprintf(text, sizeof(text),
	         "%s[server]\naccept_clients = false\nmax_connections = 4091\n"
	         "[security]\nadmin_principal = spiffe://example.org/rr/admin\n",
	         base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(!cfg.global.accept_clients && cfg.global.max_connections == 4091);
	CHECK(rr_config_reload_class("server", "accept_clients") == RR_RELOAD_LIVE);
	CHECK(strcmp(cfg.global.admin_principal, "spiffe://example.org/rr/admin") == 0);

	snprintf(text, sizeof(text), "%s[server]\nclient_keepalive_ms = 0\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK &&
	      cfg.global.client_keepalive_ms == 0);
	CHECK(cfg.global.shutdown_drain_ms == 5000);
	snprintf(text, sizeof(text), "%s[server]\nshutdown_drain_ms = 0\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK && cfg.global.shutdown_drain_ms == 0);
	snprintf(text, sizeof(text), "%s[server]\nshutdown_drain_ms = 600000\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK &&
	      cfg.global.shutdown_drain_ms == 600000);
	CHECK(rr_config_reload_class("server", "shutdown_drain_ms") == RR_RELOAD_RESTART);
	snprintf(text, sizeof(text),
	         "%s[server]\nclient_send_buffer_bytes = 64KB\nclient_send_stall_ms = 1000\n"
	         "[resources]\nnetwork_threads = 64\n",
	         base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK &&
	      cfg.global.client_send_buffer_bytes == (64ull << 10) &&
	      cfg.global.client_send_stall_ms == 1000 && cfg.global.network_threads == 64);
	snprintf(text, sizeof(text),
	         "%s[server]\nclient_send_buffer_bytes = 64MB\nclient_send_stall_ms = 600000\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK &&
	      cfg.global.client_send_buffer_bytes == (64ull << 20) &&
	      cfg.global.client_send_stall_ms == 600000);
	CHECK(rr_config_reload_class("server", "client_send_buffer_bytes") == RR_RELOAD_RESTART);
	CHECK(rr_config_reload_class("server", "client_send_stall_ms") == RR_RELOAD_RESTART);
	snprintf(text, sizeof(text), "%s[server]\nclient_max_in_flight = 1\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK &&
	      cfg.global.client_max_in_flight == 1);
	snprintf(text, sizeof(text), "%s[server]\nclient_max_in_flight = 256\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK &&
	      cfg.global.client_max_in_flight == 256);
	snprintf(text, sizeof(text), "%s[server]\nclient_max_in_flight = 257\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "client_max_in_flight = 257") != NULL && strstr(err, "256") != NULL);
	CHECK(cfg.global.client_large_publish_threshold == 4096 &&
	      cfg.global.client_large_publish_memory == 0);
	snprintf(text, sizeof(text),
	         "%s[server]\nclient_large_publish_threshold = 1KB\n"
	         "client_large_publish_memory = 16MB\n",
	         base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK &&
	      cfg.global.client_large_publish_threshold == 1024 &&
	      cfg.global.client_large_publish_memory == (16ull << 20));
	snprintf(text, sizeof(text),
	         "%s[server]\nclient_large_publish_threshold = 64KB\n"
	         "client_large_publish_memory = auto\n",
	         base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK &&
	      cfg.global.client_large_publish_threshold == (64u << 10) &&
	      cfg.global.client_large_publish_memory == 0);
	CHECK(rr_config_reload_class("server", "client_large_publish_threshold") == RR_RELOAD_RESTART);
	CHECK(rr_config_reload_class("server", "client_large_publish_memory") == RR_RELOAD_RESTART);

	static const struct {
		const char *text;
		uint64_t ms;
	} handshake[] = {{"100ms", 100}, {"500ms", 500}, {"5s", 5000}, {"60s", 60000}, {"1m", 60000}};

	for (size_t i = 0; i < sizeof(handshake) / sizeof(handshake[0]); i++) {
		snprintf(text, sizeof(text), "%s[server]\nhandshake_timeout = %s\n", base,
		         handshake[i].text);
		CHECK(load(text, "/d") == RR_OK);
		CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK &&
		      cfg.global.handshake_timeout_ms == handshake[i].ms);
	}

	CHECK(rr_config_reload_class("server", "handshake_timeout") == RR_RELOAD_LIVE);

	const char *bad[] = {"[server]\nmax_connections = 0\n",
	                     "[server]\nmax_connections = 4097\n",
	                     "[server]\nmax_connections = 4096\n",
	                     "[server]\nreserved_admin_connections = 4097\n",
	                     "[server]\nmax_connections = 4000\nreserved_monitor_connections = 97\n",
	                     "[server]\nclient_keepalive_ms = 999\n",
	                     "[server]\nclient_keepalive_ms = 3600001\n",
	                     "[server]\nshutdown_drain_ms = 600001\n",
	                     "[server]\nclient_max_in_flight = 0\n",
	                     "[server]\nclient_large_publish_threshold = 1023\n",
	                     "[server]\nclient_large_publish_threshold = 65537\n",
	                     "[server]\nclient_large_publish_memory = 16777215\n",
	                     "[server]\nclient_send_buffer_bytes = 65535\n",
	                     "[server]\nclient_send_buffer_bytes = 67108865\n",
	                     "[server]\nclient_send_stall_ms = 999\n",
	                     "[server]\nclient_send_stall_ms = 600001\n",
	                     "[resources]\nnetwork_threads = 65\n",
	                     "[resources]\nnetwork_threads = 0\n",
	                     "[server]\nhandshake_timeout = 99ms\n",
	                     "[server]\nhandshake_timeout = 60001ms\n",
	                     "[server]\nhandshake_timeout = 0\n",
	                     "[security]\nadmin_principal = admin\n",
	                     "[security]\nadmin_principal = spiffe://\n",
	                     "[security]\nadmin_principal = spiffe://a b\n"};
	const char *named[] = {"max_connections = ",
	                       "max_connections = ",
	                       "max_connections = ",
	                       "reserved_admin_connections = ",
	                       "reserved_monitor_connections = ",
	                       "client_keepalive_ms = ",
	                       "client_keepalive_ms = ",
	                       "shutdown_drain_ms = 600001",
	                       "client_max_in_flight = 0",
	                       "client_large_publish_threshold = 1023",
	                       "client_large_publish_threshold = 65537",
	                       "client_large_publish_memory = 16777215",
	                       "client_send_buffer_bytes = 65535",
	                       "client_send_buffer_bytes = 67108865",
	                       "client_send_stall_ms = 999",
	                       "client_send_stall_ms = 600001",
	                       "network_threads = 65",
	                       "network_threads = 0",
	                       "handshake_timeout = 99 ms",
	                       "handshake_timeout = 60001 ms",
	                       "handshake_timeout = 0 ms",
	                       "admin_principal = ",
	                       "admin_principal = ",
	                       "admin_principal = "};

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		snprintf(text, sizeof(text), "%s%s", base, bad[i]);
		CHECK(load(text, "/d") == RR_OK);
		CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
		CHECK(strstr(err, named[i]) != NULL);
	}

	return 0;
}

/* client_worker_threads: 2 by default, 1 to RR_CLIENT_WORKER_THREADS_MAX, needs a restart. */
static int test_client_worker_threads(void)
{
	static const char base[] =
	    "[server]\ntls_cert = c\ntls_key = k\ntls_ca = a\n[security]\nkek_path = kek\n";
	char text[512];

	rr_config_defaults(&cfg);
	CHECK(cfg.global.client_worker_threads == 2);

	const unsigned good[] = {1u, 16u, RR_CLIENT_WORKER_THREADS_MAX};

	for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
		snprintf(text, sizeof(text), "%s[resources]\nclient_worker_threads = %u\n", base, good[i]);
		CHECK(load(text, "/d") == RR_OK);
		CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
		CHECK(cfg.global.client_worker_threads == good[i]);
	}

	CHECK(rr_config_reload_class("resources", "client_worker_threads") == RR_RELOAD_RESTART);

	const unsigned bad[] = {0u, RR_CLIENT_WORKER_THREADS_MAX + 1u};

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		char named[128];

		snprintf(text, sizeof(text), "%s[resources]\nclient_worker_threads = %u\n", base, bad[i]);
		snprintf(named, sizeof(named), "must be 1 to %u (client_worker_threads = %u)",
		         (unsigned) RR_CLIENT_WORKER_THREADS_MAX, bad[i]);
		CHECK(load(text, "/d") == RR_OK);
		CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
		CHECK(strstr(err, named) != NULL);
	}

	return 0;
}

/* node_connection_threads: 1 by default, up to one loop per link, needs a restart. */
static int test_node_connection_threads(void)
{
	static const char base[] =
	    "[server]\ntls_cert = c\ntls_key = k\ntls_ca = a\n[security]\nkek_path = kek\n";
	char text[512];

	rr_config_defaults(&cfg);
	CHECK(cfg.global.node_connection_threads == 1);

	const unsigned good[] = {1u, 4u, RR_NET_LINKS_MAX};

	for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
		snprintf(text, sizeof(text), "%s[resources]\nnode_connection_threads = %u\n", base,
		         good[i]);
		CHECK(load(text, "/d") == RR_OK);
		CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
		CHECK(cfg.global.node_connection_threads == good[i]);
	}

	CHECK(rr_config_reload_class("resources", "node_connection_threads") == RR_RELOAD_RESTART);

	const unsigned bad[] = {0u, RR_NET_LINKS_MAX + 1u};

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		char named[160];

		snprintf(text, sizeof(text), "%s[resources]\nnode_connection_threads = %u\n", base, bad[i]);
		snprintf(
		    named, sizeof(named),
		    "must be 1 to %u, one loop per link to another node (node_connection_threads = %u)",
		    (unsigned) RR_NET_LINKS_MAX, bad[i]);
		CHECK(load(text, "/d") == RR_OK);
		CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
		CHECK(strstr(err, named) != NULL);
	}

	return 0;
}

/* admin_principal takes the longest SPIFFE ID, and the error of a longer one names the limit. */
static int test_admin_principal_limit(void)
{
	static const char base[] =
	    "[server]\ntls_cert = c\ntls_key = k\ntls_ca = a\n[security]\nkek_path = kek\n";
	static char text[4096];
	static char who[RR_SPIFFE_ID_MAX + 2];
	int w = snprintf(text, sizeof(text), "%s[security]\nadmin_principal = ", base);
	size_t n = (size_t) w;

	memset(who, 'x', sizeof(who) - 1u);
	memcpy(who, "spiffe://", 9);
	who[RR_SPIFFE_ID_MAX] = '\0';
	snprintf(text + n, sizeof(text) - n, "%s\n", who);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(strlen(cfg.global.admin_principal) == RR_SPIFFE_ID_MAX);

	who[RR_SPIFFE_ID_MAX] = 'x';
	who[RR_SPIFFE_ID_MAX + 1u] = '\0';
	snprintf(text + n, sizeof(text) - n, "%s\n", who);

	/* One byte more is refused, and the error names the limit and the length. */
	CHECK(load(text, "/d") == RR_ERR_INVALID);
	CHECK(strstr(err, "admin_principal") != NULL && strstr(err, "at most 2048 bytes") != NULL);
	CHECK(strstr(err, "length = 2049") != NULL);
	return 0;
}

static int test_listen_addr_limit(void)
{
	static char text[512];
	char host[RR_NODE_HOST_MAX + 2];

	memset(host, 'h', sizeof(host) - 1u);
	host[RR_NODE_HOST_MAX] = '\0';
	snprintf(text, sizeof(text), "[server]\nlisten_addr = %s\n", host);
	CHECK(load(text, "/d") == RR_OK && strlen(cfg.global.listen_addr) == RR_NODE_HOST_MAX);

	host[RR_NODE_HOST_MAX] = 'h';
	host[RR_NODE_HOST_MAX + 1u] = '\0';
	snprintf(text, sizeof(text), "[server]\nlisten_addr = %s\n", host);
	CHECK(expect_error(text, "value is too long: listen_addr (length = 254, at most 253 bytes)") ==
	      0);
	return 0;
}

static int test_memory_settings(void)
{
	static const char base[] =
	    "[server]\ntls_cert = c\ntls_key = k\ntls_ca = a\n[security]\nkek_path = kek\n";
	char text[512];

	rr_config_defaults(&cfg);
	CHECK(cfg.global.max_allocated_memory == 0 && cfg.global.max_extension_memory == 0);

	snprintf(text, sizeof(text),
	         "%s[server]\nmax_allocated_memory = 2GB\n"
	         "max_extension_memory = 100MB\n",
	         base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(cfg.global.max_allocated_memory == (2ull << 30));
	CHECK(cfg.global.max_extension_memory == (100ull << 20));
	CHECK(expect_error("[server]\ntotal_allocated_memory = 2GB\n",
	                   "unknown setting: total_allocated_memory") == 0);
	CHECK(expect_error("[server]\ntotal_extension_memory = 100MB\n",
	                   "unknown setting: total_extension_memory") == 0);

	snprintf(text, sizeof(text),
	         "%s[server]\nmax_allocated_memory = auto\n"
	         "max_extension_memory = auto\n",
	         base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_OK);
	CHECK(cfg.global.max_allocated_memory == 0 && cfg.global.max_extension_memory == 0);

	/* An explicit 0 and a bad word are read errors. */
	snprintf(text, sizeof(text), "%s[server]\nmax_allocated_memory = 0\n", base);
	CHECK(load(text, "/d") == RR_ERR_INVALID && strstr(err, "max_allocated_memory") != NULL);
	snprintf(text, sizeof(text), "%s[server]\nmax_extension_memory = 0\n", base);
	CHECK(load(text, "/d") == RR_ERR_INVALID && strstr(err, "max_extension_memory") != NULL);
	snprintf(text, sizeof(text), "%s[server]\nmax_extension_memory = AUTO\n", base);
	CHECK(load(text, "/d") == RR_ERR_INVALID);

	const char *bad[] = {"[server]\nmax_allocated_memory = 255MB\n",
	                     "[server]\nmax_allocated_memory = 1GB\nmax_extension_memory = 1GB\n",
	                     "[server]\nmax_allocated_memory = 1GB\nmax_extension_memory = 2GB\n"};
	const char *named[] = {"max_allocated_memory", "max_extension_memory", "max_extension_memory"};

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		snprintf(text, sizeof(text), "%s%s", base, bad[i]);
		CHECK(load(text, "/d") == RR_OK);
		CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
		CHECK(strstr(err, named[i]) != NULL);
	}

	/* Both need a restart, and a change shows as old and new text. */
	CHECK(rr_config_reload_class("server", "max_allocated_memory") == RR_RELOAD_RESTART);
	CHECK(rr_config_reload_class("server", "max_extension_memory") == RR_RELOAD_RESTART);

	static rr_config_t other;
	rr_config_change_t chg[8];

	snprintf(text, sizeof(text), "%s[server]\nmax_allocated_memory = 1GB\n", base);
	CHECK(load(text, "/d") == RR_OK);
	other = cfg;
	snprintf(text, sizeof(text), "%s[server]\nmax_allocated_memory = auto\n", base);
	CHECK(load(text, "/d") == RR_OK);
	CHECK(rr_config_diff(&other, &cfg, chg, 8) == 1);
	CHECK(strcmp(chg[0].name, "max_allocated_memory") == 0 && chg[0].cls == RR_RELOAD_RESTART);
	CHECK(strcmp(chg[0].old_value, "1073741824 bytes") == 0 &&
	      strcmp(chg[0].new_value, "auto") == 0);
	return 0;
}

static int test_memory_plan(void)
{
	const uint64_t gb = 1ull << 30;
	const uint64_t mb = 1ull << 20;
	rr_global_config_t g;
	rr_memory_plan_t p;

	rr_config_defaults(&cfg);
	g = cfg.global;

	/* Auto: 75% of the machine, and a tenth of that for extensions. */
	CHECK(rr_config_memory_plan(&g, 16 * gb, 16 * gb, &p, err, sizeof(err)) == RR_OK);
	CHECK(p.total == 12 * gb && p.pool == 12 * gb / 10 && !p.over_available);

	/* The pool floor is 32 MB. */
	CHECK(rr_config_memory_plan(&g, 512 * mb, 512 * mb, &p, err, sizeof(err)) == RR_OK);
	CHECK(p.total == 384 * mb && p.pool == 384 * mb / 10);
	CHECK(rr_config_memory_plan(&g, 400 * mb, 400 * mb, &p, err, sizeof(err)) == RR_OK);
	CHECK(p.total == 300 * mb && p.pool == 32 * mb);

	/* Auto on a machine that is too small. */
	CHECK(rr_config_memory_plan(&g, 300 * mb, 300 * mb, &p, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "max_allocated_memory") != NULL);

	/* An explicit total above the machine is refused, below it is kept. */
	g.max_allocated_memory = 8 * gb;
	CHECK(rr_config_memory_plan(&g, 4 * gb, 4 * gb, &p, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "max_allocated_memory") != NULL && strstr(err, "larger") != NULL);
	CHECK(rr_config_memory_plan(&g, 8 * gb, 8 * gb, &p, err, sizeof(err)) == RR_OK);
	CHECK(p.total == 8 * gb);

	/* Larger than the memory free now is a warning flag, not an error. */
	CHECK(rr_config_memory_plan(&g, 16 * gb, 6 * gb, &p, err, sizeof(err)) == RR_OK);
	CHECK(p.over_available);

	/* The pool must stay below the total, whether explicit or from auto. */
	g.max_extension_memory = 8 * gb;
	CHECK(rr_config_memory_plan(&g, 16 * gb, 16 * gb, &p, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "max_extension_memory") != NULL);
	g.max_extension_memory = 0;
	g.max_allocated_memory = 256 * mb;
	CHECK(rr_config_memory_plan(&g, 16 * gb, 16 * gb, &p, err, sizeof(err)) == RR_OK);
	CHECK(p.pool == 32 * mb);
	g.max_allocated_memory = 0;
	g.max_extension_memory = 12 * gb;
	CHECK(rr_config_memory_plan(&g, 16 * gb, 16 * gb, &p, err, sizeof(err)) == RR_ERR_INVALID);

	/* Unknown machine memory: auto fails, explicit values skip the machine checks. */
	g.max_extension_memory = 0;
	CHECK(rr_config_memory_plan(&g, 0, 0, &p, err, sizeof(err)) == RR_ERR_INVALID);
	g.max_allocated_memory = 2 * gb;
	g.max_extension_memory = 100 * mb;
	CHECK(rr_config_memory_plan(&g, 0, 0, &p, err, sizeof(err)) == RR_OK);
	CHECK(p.total == 2 * gb && p.pool == 100 * mb && !p.over_available);
	return 0;
}

/* [ext.<name>] sections keep their lines as text for the extension loader. */
static int test_ext_sections(void)
{
	static char text[4096];
	char long_value[300];

	CHECK(load("[ext.rr_extended_stats]\nsync_interval = 10s\nfile = stats/x.dat\n\n"
	           "[logging]\nlevel = warn\n\n[ext.other]\na = 1\n\n"
	           "[ext.rr_extended_stats]\nmore = yes\n",
	           "/d") == RR_OK);
	CHECK(cfg.ext_section_count == 2 && cfg.global.log_level == RR_LOG_WARN);
	CHECK(strcmp(cfg.ext_sections[0].name, "rr_extended_stats") == 0 &&
	      cfg.ext_sections[0].line == 1);
	CHECK(cfg.ext_sections[0].count == 3);
	CHECK(strcmp(cfg.ext_sections[0].items[0].key, "sync_interval") == 0);
	CHECK(strcmp(cfg.ext_sections[0].items[0].value, "10s") == 0 &&
	      cfg.ext_sections[0].items[0].line == 2);
	CHECK(strcmp(cfg.ext_sections[0].items[2].key, "more") == 0 &&
	      cfg.ext_sections[0].items[2].line == 12);
	CHECK(strcmp(cfg.ext_sections[1].name, "other") == 0 && cfg.ext_sections[1].count == 1);

	/* A file with no extension section has none. */
	CHECK(load("[logging]\nlevel = info\n", "/d") == RR_OK && cfg.ext_section_count == 0);

	CHECK(expect_error("[ext.Bad]\n", "an extension name") == 0);
	CHECK(expect_error("[ext.]\n", "an extension name") == 0);
	CHECK(expect_error("[ext.a-b]\n", "an extension name") == 0);
	CHECK(expect_error("[ext.a]\nBad = 1\n", "a setting name") == 0);
	CHECK(expect_error("[ext.a]\nk = 1\nk = 2\n", "repeated setting: k") == 0);
	CHECK(expect_error("[extx.a]\n", "unknown section") == 0);

	memset(long_value, 'v', sizeof(long_value) - 1);
	long_value[sizeof(long_value) - 1] = '\0';
	snprintf(text, sizeof(text), "[ext.a]\nk = %s\n", long_value);
	CHECK(expect_error(text, "value is too long") == 0);

	text[0] = '\0';

	for (unsigned i = 0; i <= RR_EXTENSIONS_MAX; i++) {
		size_t n = strlen(text);

		snprintf(text + n, sizeof(text) - n, "[ext.e%u]\n", i);
	}

	CHECK(expect_error(text, "too many extension sections") == 0);
	snprintf(text, sizeof(text), "[ext.a]\n");

	for (unsigned i = 0; i <= RR_EXT_ITEMS_MAX; i++) {
		size_t n = strlen(text);

		snprintf(text + n, sizeof(text) - n, "k%u = 1\n", i);
	}

	CHECK(expect_error(text, "too many settings") == 0);
	return 0;
}

static int test_pid_file(void)
{
	size_t n;

	/* The default is the compiled-in run folder. */
	CHECK(load("", "/srv/rr") == RR_OK);
	n = strlen(cfg.global.pid_file);
	CHECK(cfg.global.pid_file[0] == '/' && n > 8 &&
	      strcmp(cfg.global.pid_file + n - 8, "/rrd.pid") == 0);

	CHECK(load("[server]\npid_file = /run/x/rrd.pid\n", "/srv/rr") == RR_OK);
	CHECK(strcmp(cfg.global.pid_file, "/run/x/rrd.pid") == 0);

	/* A relative path starts at the data directory, and empty means no pid file. */
	CHECK(load("[server]\npid_file = run/rrd.pid\n", "/srv/rr") == RR_OK);
	CHECK(strcmp(cfg.global.pid_file, "/srv/rr/run/rrd.pid") == 0);
	CHECK(load("[server]\npid_file =\n", "/srv/rr") == RR_OK);
	CHECK(cfg.global.pid_file[0] == '\0');
	return 0;
}

static int test_log_file(void)
{
	size_t n;

	/* The default is the compiled-in log folder. */
	CHECK(load("", "/srv/rr") == RR_OK);
	n = strlen(cfg.global.log_file);
	CHECK(cfg.global.log_file[0] == '/' && n > 8 &&
	      strcmp(cfg.global.log_file + n - 8, "/rrd.log") == 0);

	CHECK(load("[logging]\nfile = /var/log/x.log\n", "/srv/rr") == RR_OK);
	CHECK(strcmp(cfg.global.log_file, "/var/log/x.log") == 0);

	/* stderr stays as it is, and any other relative path starts at the data directory. */
	CHECK(load("[logging]\nfile = stderr\n", "/srv/rr") == RR_OK);
	CHECK(strcmp(cfg.global.log_file, "stderr") == 0);
	CHECK(load("[logging]\nfile = logs/rrd.log\n", "/srv/rr") == RR_OK);
	CHECK(strcmp(cfg.global.log_file, "/srv/rr/logs/rrd.log") == 0);

	/* An empty value is refused: stderr is a word, not a blank. */
	CHECK(load("[server]\ntls_cert = c\ntls_key = k\ntls_ca = a\n[security]\nkek_path = kek\n"
	           "[logging]\nfile =\n",
	           "/srv/rr") == RR_OK);
	CHECK(rr_config_validate(&cfg, err, sizeof(err)) == RR_ERR_INVALID);
	CHECK(strstr(err, "stderr") != NULL);
	return 0;
}

static const rr_config_change_t *find_change(const rr_config_change_t *c, size_t n,
                                             const char *section, const char *name)
{
	for (size_t i = 0; i < n && i < 64; i++) {
		if (strcmp(c[i].section, section) == 0 && strcmp(c[i].name, name) == 0) {
			return &c[i];
		}
	}

	return NULL;
}

/* The settings that a reload applies at run time. Every other setting needs a restart. */
static int test_reload_classes(void)
{
	static const char *const live[][2] = {
	    {"logging", "level"},
	    {"logging", "format"},
	    {"logging", "file"},
	    {"storage", "checkpoint_interval"},
	    {"storage", "retention_check_interval"},
	    {"storage", "txlog_retain_bytes"},
	    {"storage", "segment_writeback_bytes"},
	    {"storage", "segment_writeback_interval"},
	    {"transactions", "txn_staging_bytes"},
	    {"transactions", "prepared_txn_max_age"},
	    {"transactions", "decided_txn_retention"},
	    {"transactions", "prepared_txn_max_count"},
	    {"transactions", "prepared_txn_max_bytes"},
	    {"server", "tls_cert"},
	    {"server", "tls_key"},
	    {"server", "tls_ca"},
	    {"server", "peer_tls_ca"},
	    {"security", "admin_principal"},
	    {"topic_defaults", "partitions"},
	    {"topic_defaults", "segment_bytes"},
	    {"topic_defaults", "retention"},
	    {"topic_defaults", "max_message_bytes"},
	    {"topic_defaults", "encryption"},
	    {"server", "max_connections"},
	    {"server", "reserved_monitor_connections"},
	    {"server", "reserved_admin_connections"},
	    {"server", "accept_clients"},
	    {"server", "client_keepalive_ms"},
	    {"server", "handshake_timeout"},
	    {"server", "client_max_in_flight"},
	    {"transactions", "txn_max_bytes"},
	    {"transactions", "txn_max_messages"},
	    {"transactions", "txn_timeout_ms"},
	    {"consume", "ack_flush_interval"},
	    {"consume", "owner_timeout"},
	    {"consume", "window_messages"},
	    {"consume", "batch_messages"},
	    {"consume", "batch_max_messages"},
	    {"consume", "batch_bytes"},
	    {"consume", "batch_max_bytes"},
	    {"extensions", "extension"},
	};
	size_t live_in_table = 0;

	for (size_t i = 0; i < sizeof(live) / sizeof(live[0]); i++) {
		CHECK(rr_config_reload_class(live[i][0], live[i][1]) == RR_RELOAD_LIVE);
	}

	/* A name in the list that the file does not have would make the two counts differ. */
	for (size_t i = 0; i < rr_config_key_count(); i++) {
		const char *section;
		const char *name;

		CHECK(rr_config_key_name(i, &section, &name));

		if (rr_config_reload_class(section, name) == RR_RELOAD_LIVE) {
			live_in_table++;
		}
	}

	CHECK(live_in_table == sizeof(live) / sizeof(live[0]));
	CHECK(rr_config_reload_class("cluster", "peer_queue_bytes") == RR_RELOAD_RESTART);
	CHECK(rr_config_reload_class("server", "listen_port") == RR_RELOAD_RESTART);
	CHECK(rr_config_reload_class("security", "kek_path") == RR_RELOAD_RESTART);
	CHECK(rr_config_reload_class("nope", "nope") == RR_RELOAD_RESTART);
	return 0;
}

static int test_diff(void)
{
	static rr_config_t other;
	rr_config_change_t chg[64];
	const rr_config_change_t *c;
	size_t n;

	CHECK(load("[storage]\ncheckpoint_interval = 30s\n[logging]\nlevel = info\n"
	           "[resources]\nnetwork_threads = 2\n[topic_defaults]\npartitions = 2\n"
	           "[ext.x]\na = 1\nb = 2\n",
	           "/d") == RR_OK);
	other = cfg;
	CHECK(rr_config_diff(&cfg, &other, chg, 64) == 0);

	CHECK(load("[storage]\ncheckpoint_interval = 7s\n[logging]\nlevel = warn\n"
	           "[resources]\nnetwork_threads = 3\n[topic_defaults]\npartitions = 3\n"
	           "[ext.x]\na = 1\nb = 3\nc = 4\n",
	           "/d") == RR_OK);
	n = rr_config_diff(&other, &cfg, chg, 64);
	CHECK(n == 6);

	c = find_change(chg, n, "storage", "checkpoint_interval");
	CHECK(c != NULL && c->cls == RR_RELOAD_LIVE);
	CHECK(strcmp(c->old_value, "30000 ms") == 0 && strcmp(c->new_value, "7000 ms") == 0);
	c = find_change(chg, n, "logging", "level");
	CHECK(c != NULL && c->cls == RR_RELOAD_LIVE);
	CHECK(strcmp(c->old_value, "info") == 0 && strcmp(c->new_value, "warn") == 0);
	c = find_change(chg, n, "topic_defaults", "partitions");
	CHECK(c != NULL && c->cls == RR_RELOAD_LIVE);
	CHECK(strcmp(c->old_value, "2") == 0 && strcmp(c->new_value, "3") == 0);
	c = find_change(chg, n, "resources", "network_threads");
	CHECK(c != NULL && c->cls == RR_RELOAD_RESTART);
	CHECK(strcmp(c->old_value, "2") == 0 && strcmp(c->new_value, "3") == 0);

	/* An [ext.<name>] item that changed or appeared needs a restart. */
	c = find_change(chg, n, "ext.x", "b");
	CHECK(c != NULL && c->cls == RR_RELOAD_RESTART);
	CHECK(strcmp(c->old_value, "2") == 0 && strcmp(c->new_value, "3") == 0);
	c = find_change(chg, n, "ext.x", "c");
	CHECK(c != NULL && c->cls == RR_RELOAD_RESTART);
	CHECK(c->old_value[0] == '\0' && strcmp(c->new_value, "4") == 0);

	/* The count can pass the room: the extra changes are counted, not written. */
	CHECK(rr_config_diff(&other, &cfg, chg, 2) == 6);
	return 0;
}

/* An extension line that is added shows as a change, however long the list already is. */
static int test_diff_long_extension_list(void)
{
	static rr_config_t other;
	rr_config_change_t chg[64];

	/* The list of the node before the change: 1 entry (short), then 5 entries (over 255 bytes). */
	for (int before = 1; before <= 5; before += 4) {
		char text[1024];
		size_t used = (size_t) snprintf(text, sizeof(text), "[extensions]\n");
		size_t listed = 0;

		for (int i = 0; i <= before; i++) {
			if (i == before) {
				CHECK(load(text, "/d") == RR_OK);
				CHECK(cfg.global.extension_count == (uint32_t) before);
				other = cfg;
			}

			int n = snprintf(
			    text + used, sizeof(text) - used,
			    "extension = /usr/local/lib/ratchet-relay/extensions/rr_module_%d.so\n", i);

			CHECK(n > 0 && (size_t) n < sizeof(text) - used);
			used += (size_t) n;
		}

		CHECK(load(text, "/d") == RR_OK);
		CHECK(cfg.global.extension_count == (uint32_t) before + 1u);

		for (int i = 0; i < before; i++) {
			CHECK(strcmp(other.global.extensions[i].path, cfg.global.extensions[i].path) == 0);
			listed += strlen(other.global.extensions[i].path);
		}

		CHECK((before == 1) == (listed < RR_CONFIG_VALUE_TEXT_MAX));

		size_t n = rr_config_diff(&other, &cfg, chg, 64);

		if (n != 1) {
			fprintf(stderr, "%d extensions listed (%zu bytes), one added: %zu changes\n", before,
			        listed, n);
		}

		CHECK(n == 1);
		CHECK(find_change(chg, n, "extensions", "extension") != NULL);
	}

	return 0;
}

/* A change past the end of the log text is a change: a long string, and the last of the tags. */
static int test_diff_long_values(void)
{
	static rr_config_t other;
	rr_config_change_t chg[64];
	const rr_config_change_t *c;
	char mark[RR_CONFIG_VALUE_TEXT_MAX];

	memset(mark, 'a', sizeof(mark));
	memcpy(mark, "spiffe://", 9);
	memcpy(mark + sizeof(mark) - 4, "...", 4);

	CHECK(load("", "/d") == RR_OK);
	memset(cfg.global.admin_principal, 'a', 310);
	memcpy(cfg.global.admin_principal, "spiffe://", 9);
	cfg.global.admin_principal[310] = '\0';
	other = cfg;
	CHECK(rr_config_diff(&other, &cfg, chg, 64) == 0);
	cfg.global.admin_principal[305] = 'b';

	size_t n = rr_config_diff(&other, &cfg, chg, 64);

	CHECK(n == 1);
	c = find_change(chg, n, "security", "admin_principal");
	CHECK(c != NULL && c->cls == RR_RELOAD_LIVE);
	CHECK(strcmp(c->old_value, mark) == 0 && strcmp(c->new_value, mark) == 0);

	/* A value that fits is not marked, to its last byte. */
	cfg = other;
	other.global.admin_principal[RR_CONFIG_VALUE_TEXT_MAX - 1u] = '\0';
	n = rr_config_diff(&other, &cfg, chg, 64);
	CHECK(n == 1 && strcmp(chg[0].old_value, other.global.admin_principal) == 0 &&
	      strcmp(chg[0].new_value, mark) == 0);

	CHECK(load("", "/d") == RR_OK);
	memset(cfg.global.tls_cert_path, 'p', 400);
	cfg.global.tls_cert_path[0] = '/';
	cfg.global.tls_cert_path[400] = '\0';
	other = cfg;
	cfg.global.tls_cert_path[399] = 'q';
	n = rr_config_diff(&other, &cfg, chg, 64);
	CHECK(n == 1 && find_change(chg, n, "server", "tls_cert") != NULL);

	CHECK(load("", "/d") == RR_OK);
	cfg.global.tag_count = RR_TAGS_MAX;

	for (uint32_t i = 0; i < RR_TAGS_MAX; i++) {
		memset(cfg.global.tags[i], 't', RR_TAG_MAX);
		cfg.global.tags[i][0] = (char) ('a' + (int) i);
		cfg.global.tags[i][RR_TAG_MAX] = '\0';
	}

	other = cfg;
	CHECK(rr_config_diff(&other, &cfg, chg, 64) == 0);
	cfg.global.tags[RR_TAGS_MAX - 1u][RR_TAG_MAX - 1u] = 'u';
	n = rr_config_diff(&other, &cfg, chg, 64);
	CHECK(n == 1);
	c = find_change(chg, n, "server", "tags");
	CHECK(c != NULL && strlen(c->old_value) == RR_CONFIG_VALUE_TEXT_MAX - 1u);
	CHECK(strcmp(c->old_value + RR_CONFIG_VALUE_TEXT_MAX - 4u, "...") == 0);

	/* The same number of extensions, with another file as the last one. */
	CHECK(load("", "/d") == RR_OK);
	cfg.global.extension_count = 6;

	for (uint32_t i = 0; i < 6; i++) {
		snprintf(cfg.global.extensions[i].path, sizeof(cfg.global.extensions[i].path),
		         "/usr/local/lib/ratchet-relay/extensions/rr_module_%u.so", (unsigned) i);
	}

	other = cfg;
	CHECK(rr_config_diff(&other, &cfg, chg, 64) == 0);
	cfg.global.extensions[5].path[1] = 'o';
	n = rr_config_diff(&other, &cfg, chg, 64);
	CHECK(n == 1);
	c = find_change(chg, n, "extensions", "extension");
	CHECK(c != NULL && strcmp(c->old_value, c->new_value) == 0);
	CHECK(strcmp(c->old_value + RR_CONFIG_VALUE_TEXT_MAX - 4u, "...") == 0);
	return 0;
}

static rr_status_t load_ext(const char *text, const char *name)
{
	if (write_text(text, strlen(text)) != 0) {
		return RR_ERR_IO;
	}

	rr_config_defaults(&cfg);
	err[0] = '\0';
	return rr_config_load_ext(&cfg, "/d", PATH, name, err, sizeof(err));
}

/* rr_config_load_ext reads [ext.<name>] with the full rules and skips every other line. */
static int test_load_ext(void)
{
	static const char text[] = "junk line\n[nosuch]\nbad = 1\n[ext.a]\nk = 1\n[logging\n"
	                           "level = nope\n[ext.b]\nx = 1\n[ext.a]\nm = 2\n";

	CHECK(load(text, "/d") != RR_OK);
	CHECK(load_ext(text, "a") == RR_OK && cfg.ext_section_count == 1);
	CHECK(strcmp(cfg.ext_sections[0].name, "a") == 0 && cfg.ext_sections[0].count == 2);
	CHECK(strcmp(cfg.ext_sections[0].items[0].key, "k") == 0 &&
	      cfg.ext_sections[0].items[0].line == 5);
	CHECK(strcmp(cfg.ext_sections[0].items[1].key, "m") == 0 &&
	      cfg.ext_sections[0].items[1].line == 11);
	CHECK(cfg.global.log_level != RR_LOG_TRACE);

	/* A file with no such section reads as empty. */
	CHECK(load_ext(text, "c") == RR_OK && cfg.ext_section_count == 0);

	/* Inside the section every rule holds, with the line number. */
	CHECK(load_ext("[ext.a]\nk = 1\nk = 2\n", "a") == RR_ERR_INVALID &&
	      strstr(err, "line 3: repeated setting: k") != NULL);
	CHECK(load_ext("[ext.a]\nno equals\n", "a") == RR_ERR_INVALID &&
	      strstr(err, "line 2: expected name = value") != NULL);
	CHECK(load_ext("[ext.a]\nBad = 1\n", "a") == RR_ERR_INVALID &&
	      strstr(err, "a setting name") != NULL);
	return 0;
}

int main(void)
{
	if (test_defaults_and_validate() != 0 || test_example_file() != 0 || test_values() != 0 ||
	    test_unset_defaults_follow_global() != 0 || test_directory_of_file() != 0 ||
	    test_errors() != 0 || test_error_values() != 0 || test_validate_topic_defaults() != 0 ||
	    test_role_zone_tags() != 0 || test_cluster() != 0 || test_extensions() != 0 ||
	    test_client_settings() != 0 || test_node_connection_threads() != 0 ||
	    test_client_worker_threads() != 0 || test_admin_principal_limit() != 0 ||
	    test_listen_addr_limit() != 0 || test_memory_settings() != 0 || test_memory_plan() != 0 ||
	    test_ext_sections() != 0 || test_pid_file() != 0 || test_log_file() != 0 ||
	    test_reload_classes() != 0 || test_diff() != 0 || test_diff_long_extension_list() != 0 ||
	    test_diff_long_values() != 0 || test_load_ext() != 0) {
		return 1;
	}

	rr_file_unlink(PATH);
	puts("config: ok");
	return 0;
}
