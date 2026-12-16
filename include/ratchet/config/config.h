/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CONFIG_H
#define RR_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/log.h"
#include "ratchet/core/status.h"

#define RR_PATH_MAX 512
#define RR_LOG_FILE_STDERR "stderr"
#define RR_NAME_MAX 128

/*
 * Longest principal (a SPIFFE ID) with its terminating zero: the full SPIFFE length,
 * RR_SPIFFE_ID_MAX, plus one.
 */
#define RR_PRINCIPAL_MAX (RR_SPIFFE_ID_MAX + 1u)

/* Most client connections that max_connections allows. The network_threads loops serve them. */
#define RR_CONNECTIONS_MAX 4096u

/* Most network_threads. A guess: a cap on idle threads from a typo, not a measured need. */
#define RR_NETWORK_THREADS_MAX 64u

/* client_send_buffer_bytes range. A guess, not a measured need: bounds one slow client. */
#define RR_CLIENT_SEND_BUFFER_MIN (64ull << 10)
#define RR_CLIENT_SEND_BUFFER_MAX (64ull << 20)

/* client_send_stall_ms range. A guess: below 1 s a client paused by GC is cut. */
#define RR_CLIENT_SEND_STALL_MS_MIN 1000u
#define RR_CLIENT_SEND_STALL_MS_MAX 600000u

/* client_max_in_flight range. 256: a guess, a cap on a typo; the default comes from EL9 benches. */
#define RR_CLIENT_MAX_IN_FLIGHT_MAX 256u

/*
 * client_large_publish_threshold range: a body over it is large. A guess, EL9 checks it: 1 KB keeps
 * the count limit the bound of small requests, 64 KB stays far below one 8 MB message.
 */
#define RR_CLIENT_LARGE_THRESHOLD_MIN (1ull << 10)
#define RR_CLIENT_LARGE_THRESHOLD_MAX (64ull << 10)

/* Least client_large_publish_memory, set or auto: room for two 8 MB messages. A guess, EL9 checks.
 */
#define RR_CLIENT_LARGE_MEMORY_MIN (16ull << 20)

/* Most client_worker_threads. A guess: a cap on idle threads from a typo, not a measured need. */
#define RR_CLIENT_WORKER_THREADS_MAX 64u

/* Most messages that batch_max_messages allows. The server checks it equals the protocol limit. */
#define RR_CONFIG_BATCH_MESSAGES_MAX 4096u

/* A duration setting that is "off". */
#define RR_CONFIG_DURATION_OFF UINT64_MAX

typedef enum rr_fsync_policy {
	RR_FSYNC_EVERY_COMMIT = 0,
	RR_FSYNC_GROUP = 1,
	RR_FSYNC_INTERVAL = 2
} rr_fsync_policy_t;

typedef enum rr_server_role {
	RR_ROLE_STANDALONE = 0, /* one node, no cluster: [cluster] is ignored */
	RR_ROLE_CLUSTERED = 1,
	RR_ROLE_READ_REPLICA = 2
} rr_server_role_t;

/* "standalone", "clustered" or "read_replica". */
const char *rr_server_role_name(rr_server_role_t role);

#define RR_EXTENSIONS_MAX 8u

/* A shared object to load at startup: an absolute path, or a file name in extension_path. */
typedef struct rr_extension_config {
	char path[RR_PATH_MAX]; /* a file name until rr_config_load makes it absolute */
} rr_extension_config_t;

/* Least total_allocated_memory, and the least extension pool that auto picks. */
#define RR_TOTAL_MEMORY_MIN (256ull << 20)
#define RR_EXT_POOL_FLOOR (32ull << 20)

typedef struct rr_global_config {
	char datadir[RR_PATH_MAX];     /* base of the relative paths below. Set by rr_config_load */
	char config_path[RR_PATH_MAX]; /* the file that rr_config_load read */
	rr_server_role_t server_role;
	char zone[RR_ZONE_MAX + 1u];             /* empty: the zone of this node is its host */
	char tags[RR_TAGS_MAX][RR_TAG_MAX + 1u]; /* filter labels, no duplicates */
	uint32_t tag_count;                      /* 0 to RR_TAGS_MAX */
	uint32_t node_id; /* not a setting: rr_server_create fills it from the address of this node */
	uint64_t peer_queue_bytes;        /* 1 MB to 1 GB: queued bytes per peer link */
	uint64_t prepare_hold_timeout_ms; /* 1 s to 1 h: how long a forming node holds a member list */
	uint64_t max_frame_bytes;         /* 64 KB to 8 MB: largest chunk of a fragment */
	uint32_t max_inflight_appends;    /* 1 to 1024: unanswered AppendEntries per peer */
	uint32_t min_voters;              /* 2 to 5: fewest voters that drop-node may leave */

	rr_extension_config_t extensions[RR_EXTENSIONS_MAX];
	uint32_t extension_count;         /* 0 to RR_EXTENSIONS_MAX */
	char extension_path[RR_PATH_MAX]; /* folder of the extensions that have a file name only */

	char listen_addr[RR_NODE_HOST_MAX + 1u];
	uint16_t listen_port;
	bool accept_clients; /* false: only admin and monitor principals may connect as clients */
	char tls_cert_path[RR_PATH_MAX];
	char tls_key_path[RR_PATH_MAX];
	char tls_ca_path[RR_PATH_MAX];
	char peer_tls_ca_path[RR_PATH_MAX];      /* CA of node certificates. Empty means tls_ca */
	uint32_t max_connections;                /* 1 to 4096: client connections */
	uint32_t reserved_monitor_connections;   /* 0 to 4096: slots above max for monitor or admin */
	uint32_t reserved_admin_connections;     /* 0 to 4096: slots above that for admin only */
	uint32_t client_keepalive_ms;            /* 0, or 1 s to 1 h: ping a silent client connection */
	uint32_t shutdown_drain_ms;              /* 0 to 600 s: a stop answers waiting requests first */
	uint32_t client_send_stall_ms;           /* 1 s to 600 s: close a client that takes no byte */
	uint64_t client_send_buffer_bytes;       /* 64 KB to 64 MB: a client past it is not read */
	uint32_t client_max_in_flight;           /* 1 to 256: requests a connection may pipeline */
	uint32_t client_large_publish_threshold; /* 1 KB to 64 KB: a body over it draws on the memory */
	uint64_t client_large_publish_memory;    /* 0 is auto (10% of the total, 16 MB or more) */
	uint64_t handshake_timeout_ms;           /* 100 ms to 60 s: TLS handshake and hello in all */
	char admin_principal[RR_PRINCIPAL_MAX];  /* empty or a SPIFFE ID with admin rights */
	char pid_file[RR_PATH_MAX];              /* empty means no pid file */
	uint64_t total_allocated_memory; /* 0 is auto (75% of the machine), else 256 MB or more */
	uint64_t total_extension_memory; /* 0 is auto (10% of the total, 32 MB or more), below total */
	uint64_t extension_pool_bytes;   /* not a setting: rrd sets the resolved pool. 0 means 64 MB */
	uint64_t memory_total_bytes;     /* not a setting: rrd sets the resolved total. 0: unknown */
	bool listener; /* not a setting: rrd and tests that serve clients set it. Off: no listener */

	char data_dir[RR_PATH_MAX];
	char txlog_dir[RR_PATH_MAX];

	uint32_t network_threads;         /* 1 to RR_NETWORK_THREADS_MAX: client connection loops */
	uint32_t node_connection_threads; /* 1 to RR_NET_LINKS_MAX: loops of the node connections */
	uint32_t client_worker_threads;   /* 1 to RR_CLIENT_WORKER_THREADS_MAX */
	uint32_t writer_threads;
	uint32_t indexer_threads;
	bool pin_threads;

	char kek_path[RR_PATH_MAX];
	bool encryption_enabled;

	uint32_t txn_timeout_ms;
	uint64_t txn_max_bytes;     /* at least the topic default message size, at most 64 MB */
	uint32_t txn_max_messages;  /* 1 to 10000 */
	uint64_t txn_staging_bytes; /* txn_max_bytes to 1 TB: staged bytes of all open transactions */
	uint64_t prepared_txn_max_age_ms;  /* 0 (never) or 1 s to 10 years: abort older prepared */
	uint64_t decided_txn_retention_ms; /* 1 h to 10 years: how long a decided id is remembered */
	uint32_t prepared_txn_max_count;   /* 1 to 1000000 */
	uint64_t prepared_txn_max_bytes;   /* txn_max_bytes to 1 TB: payload bytes of prepared ones */
	uint64_t ack_flush_interval_ms;    /* 10 ms to 1 min: how often cursor acks go to the leader */
	uint64_t owner_timeout_ms;         /* 1 s to 1 h: silence before a lease owner is replaced */
	uint32_t window_messages;    /* 1 to 1000000: unacked messages in flight per subscription */
	uint32_t batch_messages;     /* 1 to batch_max_messages: default messages in a BATCH */
	uint32_t batch_max_messages; /* 1 to RR_CONFIG_BATCH_MESSAGES_MAX */
	uint32_t batch_bytes;        /* 4 KB to batch_max_bytes: default bytes in a BATCH */
	uint32_t batch_max_bytes;    /* 4 KB to 8 MB, the hard message maximum */
	uint32_t group_commit_max_delay_us;
	uint32_t flusher_idle_poll_ms;        /* 1 to 60000 */
	uint32_t flusher_queue_entries;       /* 64 to 1048576 */
	uint64_t txlog_file_bytes;            /* 128 MB to 1 GB */
	uint64_t cluster_txlog_file_bytes;    /* 1 MB to 1 GB: the cluster group log */
	uint64_t checkpoint_interval_ms;      /* 1 s to 1 h */
	uint64_t synced_mark_interval_ms;     /* 0 to 1 h, or RR_CONFIG_DURATION_OFF */
	uint64_t retention_check_interval_ms; /* 1 s to 1 h: how often the leader looks for old files */
	uint64_t txlog_retain_bytes;          /* 0 to 1 TB */
	uint64_t segment_writeback_bytes;     /* 0 (off) or 1 MB to 1 GB */
	uint64_t segment_writeback_ms;        /* 0 (off) or 100 ms to below checkpoint_interval_ms */
	rr_fsync_policy_t fsync_policy;
	uint64_t segment_bytes_min; /* not a setting: the floor of segment_bytes, set only by tests */

	rr_log_level_t log_level; /* lines below this level are dropped */
	rr_log_format_t log_format;
	char log_file[RR_PATH_MAX]; /* a path, or RR_LOG_FILE_STDERR for standard error */
} rr_global_config_t;

/*
 * Bootstrap defaults for new topics. Topics are not in this file: they are created at run time and
 * kept in the replicated metadata. A create request that leaves a value out gets the value here.
 */
typedef struct rr_topic_defaults {
	uint32_t partitions;
	uint64_t segment_bytes;
	uint64_t retention_ms; /* 0 means keep for ever */
	uint64_t retention_bytes;
	uint64_t max_message_bytes;
	uint32_t index_interval_bytes;
	uint32_t time_index_interval_ms;
	bool encryption_enabled;
} rr_topic_defaults_t;

/*
 * The settings of an extension are kept as text. The extension declares their types when it loads,
 * and the loader checks them then (see abi/ext.h). A section is [ext.<name>].
 */
#define RR_EXT_ITEMS_MAX 32u
#define RR_EXT_KEY_MAX 48
#define RR_EXT_VALUE_MAX 256
#define RR_EXT_SECTION_NAME_MAX 64

typedef struct rr_ext_item_config {
	char key[RR_EXT_KEY_MAX];
	char value[RR_EXT_VALUE_MAX];
	unsigned line;
} rr_ext_item_config_t;

typedef struct rr_ext_section_config {
	char name[RR_EXT_SECTION_NAME_MAX]; /* the part after "ext." */
	unsigned line;                      /* of the first header */
	uint32_t count;
	rr_ext_item_config_t items[RR_EXT_ITEMS_MAX];
} rr_ext_section_config_t;

typedef struct rr_config {
	rr_global_config_t global;
	rr_topic_defaults_t topic_defaults;
	rr_ext_section_config_t ext_sections[RR_EXTENSIONS_MAX];
	uint32_t ext_section_count;
} rr_config_t;

void rr_config_defaults(rr_config_t *cfg);

/* Absolute paths fixed when the build was configured, from the install prefix and layout. */
const char *rr_config_default_datadir(void);
const char *rr_config_default_path(void);

/*
 * Read an INI file. With path NULL and a datadir, the file is <datadir>/rr.conf. With both NULL it
 * is rr_config_default_path(). Relative paths in the file resolve against datadir. When datadir
 * is NULL or empty it is rr_config_default_datadir(). It is stored in global.datadir. Unset topic
 * defaults take the built-in values. Partitions default to writer_threads and encryption to the
 * global setting. Unknown sections and settings are errors. Comments are whole lines that start
 * with # or ;. Sizes take KB, MB, GB or TB. Durations take ms, s, m, h or d. On an error cfg is
 * unspecified. Call rr_config_defaults first, and rr_config_validate after.
 */
rr_status_t rr_config_load(rr_config_t *cfg, const char *datadir, const char *path, char *err,
                           size_t err_len);

/*
 * Read only the [ext.<name>] section of the file that rr_config_load would read, with the same
 * rules. Every other line is skipped, so a mistake there is not reported. Paths are not resolved.
 * For a tool that checks one extension's settings while the rest of the file may be broken.
 */
rr_status_t rr_config_load_ext(rr_config_t *cfg, const char *datadir, const char *path,
                               const char *name, char *err, size_t err_len);
rr_status_t rr_config_validate(const rr_config_t *cfg, char *err, size_t err_len);

#endif
