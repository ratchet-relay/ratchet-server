/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SERVER_STATE_INTERNAL_H
#define RR_SERVER_STATE_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "ratchet/abi/ext.h"
#include "ratchet/abi/hooks.h"
#include "ratchet/config/config.h"
#include "ratchet/consensus/consensus.h"
#include "ratchet/core/pool.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/topic_payload.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/node_address.h"
#include "ratchet/net/peers.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/segment.h"
#include "ratchet/storage/txlog.h"
#include "ratchet/storage/txlog_reader.h"
#include "ratchet/storage/votefile.h"
#include "ratchet/txn/cursor.h"
#include "ratchet/txn/flusher.h"
#include "ratchet/txn/replay.h"
#include "ratchet/txn/stamp.h"
#include "ratchet/txn/standby.h"
#include "server_deliver_internal.h"

/* Longest sleep of the Raft loop. A timer or a lost wake-up waits at most this long. */
#define RR_SERVER_TICK_MAX_MS 10u

/* Buckets of the table of open client transactions. */
#define RR_SERVER_TXN_BUCKETS 256u

/* Most subscriptions open on one node. A guess until the benchmark. */
#define RR_SERVER_SUBS_MAX 4096u

/* One open subscription of a client connection. The Raft thread owns the list (server_sub.c). */
typedef struct rr_sub {
	struct rr_sub *next;           /* oldest first: the oldest standby takes over */
	struct rr_server_group *group; /* the group of the topic */
	uint32_t id;
	uint64_t session_id;
	uint32_t topic_id;
	char topic[RR_TOPIC_NAME_MAX];
	char name[RR_TOPIC_NAME_MAX];
	rr_delivery_t *delivery; /* shared with the client loop. One of its references is ours */
	char *principal;         /* of the session, checked again when the ACL table changes */
} rr_sub_t;

/* A release that a follower has told the leader about, and tells it again until sends_left is 0. */
typedef struct rr_lease_rel {
	uint32_t topic_id;
	uint64_t session;
	uint32_t sends_left;
	bool fresh; /* not sent yet */
	char name[RR_TOPIC_NAME_MAX];
} rr_lease_rel_t;

/* The monotonic time of the last message from a peer. */
typedef struct rr_heard {
	int32_t id;
	uint64_t us;
} rr_heard_t;

/* The placement part of a peer's NODE_HEALTH. led has room for led_cap entries. */
typedef struct rr_health_place {
	uint16_t hosted;
	uint16_t led_count;
	uint16_t led_cap;
	uint8_t tag_count;
	char zone[RR_NET_ZONE_MAX + 1];
	char tags[RR_NET_TAGS_MAX][RR_NET_TAG_MAX + 1];
	rr_net_node_led_t led[];
} rr_health_place_t;

/* The health report a peer last sent, and when. place is NULL until the first one is stored. */
typedef struct rr_health_peer {
	int32_t id;
	uint32_t reasons;
	uint64_t us;
	rr_health_place_t *place; /* RR_MEM_NET */
	uint32_t *affected;       /* RR_MEM_NET, ascending; NULL until a report lists a group */
	uint16_t affected_count;
	uint16_t affected_cap;
	uint8_t state;
	bool nomem_warned; /* the last report did not fit and was logged */
	bool bad_warned;   /* the last frame broke the NODE_HEALTH rules and was logged */
} rr_health_peer_t;

/* The extension names that a node last reported to the leader, and when. */
typedef struct rr_extl_peer {
	int32_t id;
	uint64_t us;
	rr_net_ext_names_t names;
} rr_extl_peer_t;

/* The most changes of different replicated files that one node proposes and waits for at once. */
#define RR_SERVER_EXTFILE_PENDING_MAX 16u

/* A change of one replicated file that waits for its entry. index 0 means the slot is free. */
typedef struct rr_srv_extfile_slot {
	char ext[64];
	char name[65];
	uint64_t index;
} rr_srv_extfile_slot_t;

/* A node that waits for a read index of the group that this node leads. */
typedef struct rr_srvread_peer {
	int32_t node;   /* 0: a free slot */
	uint64_t want;  /* its newest token */
	uint64_t asked; /* its token in the confirmation that runs, 0 for none */
} rr_srvread_peer_t;

/* The state of one consensus group. The Raft thread owns the replay result. */
#define RR_SRVTOMB_PREFIX ".dropped-"

/* A dropped topic whose files are not deleted yet, 280 bytes. Raft thread. */
typedef struct rr_srvtomb {
	uint64_t index; /* the drop entry */
	uint32_t topic_id;
	uint32_t partitions;
	uint32_t ext_mask; /* rr_apply_ext_mask of the topic, for after_drop */
	bool moved;        /* its folder is the tombstone folder */
	bool move_failed;  /* the move aside failed: a held or skipped attach tries it again */
	char name[RR_TOPIC_NAME_MAX];
} rr_srvtomb_t;

typedef struct rr_server_group {
	struct rr_server *srv;        /* the server that owns this group */
	struct rr_server_group *next; /* the next data group of srv->groups */
	uint32_t id;
	char dir[RR_PATH_MAX + 16]; /* <txlog_dir>/<group id>: the log, meta.mta and vote.mta */
	/* Extension blobs and files: <datadir>/groups/<group id> or <datadir>/cluster. */
	char files_dir[RR_PATH_MAX + 24];
	char topics_dir[RR_PATH_MAX + 16]; /* <data_dir>/<group id>. Empty for the cluster group */
	uint64_t stage_index; /* the checkpoint index of the newest staged extension files */
	/* A checkpoint whose writers have not synced yet. Raft thread. */
	uint64_t ckpt_index;    /* its applied index */
	uint64_t ckpt_term;     /* the term of that entry when the snapshot follows it, else 0 */
	uint64_t ckpt_start_us; /* for the after_checkpoint hook, 0 when no hook runs */
	bool ckpt_pending;
	bool ckpt_now;       /* a tombstone waits: begin a checkpoint at the next tick. Raft thread */
	bool deleting;       /* the group is deleted: a dropped topic's files go at once. Raft thread */
	bool attach_hold;    /* the next entry is an attach that a tombstone holds. Raft thread */
	bool attach_stuck;   /* attach_hold for 1 s or more: not electable. Raft thread */
	bool attach_skip;    /* leader: an attach is not proposed while a tombstone has its name */
	bool closing;        /* on srv->closing: failed CORRUPT, waits for its checkpoint */
	rr_srvtomb_t *tombs; /* drops whose files are not deleted yet, oldest first. Raft thread */
	size_t tomb_count;
	size_t tomb_cap;
	rr_txlog_t *log;
	rr_txlog_reader_t *cold_reader; /* the store's: the entries that skipped its ring. NULL: none */
	rr_replay_result_t replay;      /* the apply step and the saved state */
	rr_vote_t vote;                 /* as in vote.mta: term, vote and join floor. Raft thread */
	rr_flusher_t *flusher;
	rr_consensus_t *consensus;
	uint64_t members_index;   /* cluster log index of the member list. Raft thread */
	int32_t reconcile_warned; /* the last listed node skipped with a WARN. Raft thread */
	int32_t stranger_warned;  /* the last sender unknown to the copy, dropped with a WARN */
	bool unlist_warned;       /* kept while unlisted, with a WARN. Raft thread */
	bool tail_votes;          /* the log above tail_from makes this node a voter. Raft thread */
	bool held_mark;           /* the held mark of this copy is on disk. Raft thread */
	bool held_out;            /* cluster group only: this node lost the copy. Set at start */
	bool log_full;            /* the log waits for disk space. Raft thread */
	bool seg_full;            /* a writer of the segments waits for space or memory. Raft thread */
	rr_status_t failed;       /* data group: the failure of its consensus while it ran, or RR_OK */
	uint64_t tail_from;       /* the applied index + 1 when the log scan started, 0 for none */
	uint64_t tail_next;       /* the next log index to scan */
	uint64_t full_since_us;   /* when log_full was set. Raft thread */
	uint64_t full_warn_us;    /* when the last ERROR about the full log was written */
	uint64_t attach_hold_since_us; /* when attach_hold was set. Raft thread */
	uint64_t attach_hold_warn_us;  /* when the last ERROR about it was written */
	uint64_t attach_skip_since_us; /* when attach_skip was set. Raft thread */
	uint64_t attach_skip_warn_us;  /* when the last ERROR about it was written */
	uint64_t close_since_us;       /* when the group moved to srv->closing. Raft thread */
	uint64_t close_warn_us;        /* when the last ERROR about its wait was written */
	uint32_t attach_hold_tomb;     /* the dropped topic_id whose tombstone holds the attach */
	uint32_t attach_skip_tomb;     /* the dropped topic_id whose tombstone the leader waits on */
	uint64_t seg_full_since_us;    /* when the stalled writer stalled. Raft thread */
	uint64_t seg_full_warn_us;     /* when the last ERROR about it was written */
	uint64_t writes_sent;          /* appends given to the flusher. Raft thread */
	/* Written by the flusher thread in on_flushed; writes_answered last, with release. */
	_Atomic uint64_t give_from;       /* the lowest index given back unwritten, 0 for none */
	_Atomic uint64_t give_term;       /* the term of the entry at give_from */
	_Atomic uint64_t writes_answered; /* appends the flusher answered */

	/* The Raft thread sets these. compact_req is the one compaction request, owned by the flusher
	 * while compact_busy is set. */
	uint64_t last_compact_floor;
	rr_flush_req_t compact_req;
	_Atomic bool compact_busy;
	/* The flusher stores the first index on disk after a delete. */
	_Atomic uint64_t log_first_index;
	uint64_t log_floor_set;    /* the floor last given to consensus */
	bool compact_pinned;       /* a peer holds the delete floor below the checkpoint */
	uint64_t compact_start_us; /* when the compaction was queued, 0 with no extension hooks */
	int32_t compact_slowest;
	uint32_t compact_role; /* RR_EXT_ROLE_* of this node when the compaction was queued */
	uint64_t compact_lag;  /* entries between that peer and the checkpoint */

	struct rr_snapshot *snap; /* the held snapshot manifest, NULL when none. Raft thread */
	uint64_t snap_retry_us;   /* no snapshot chunk is tried before this time, after a failure */
	uint64_t snap_used_us;    /* when a chunk of the held manifest last went out */
	struct rr_snapshot_recv *snap_recv; /* joiner: the stream being received. Raft thread */
	uint64_t snap_refuse_us;            /* joiner: when a refusal was last logged */

	rr_segment_t **segs; /* every open topic segment. Raft thread. Closed at destroy */
	size_t seg_count;
	size_t seg_cap;
	/* Data leader: how far the data group follows the topic table (server_topic_follow.c). */
	uint64_t follow_term;
	uint64_t follow_index;    /* log index of the last ATTACH or DETACH proposed, 0 for none */
	uint64_t follow_retry_us; /* no follow step before this time, 0 for none */
	uint64_t follow_epoch;  /* 1 + the epoch of the table that the data group equals, 0 for none */
	uint64_t detach_index;  /* log index of the last DETACH proposed here, 0 for none */
	uint64_t drop_index;    /* log index of the last TOPIC_DETACH proposed here, 0 for none */
	uint32_t drop_topic_id; /* the topic of that detach */
	uint64_t retention_last_us; /* monotonic time of the last retention check, 0 for none */

	/* Cursors (server_cursor.c). The Raft thread owns all of these. */
	rr_cursor_table_t *cur_local;   /* the latest cursor of the consumers of this node */
	rr_cursor_table_t *cur_pending; /* leader: cursors received, not yet proposed */
	rr_cursor_table_t *sub_hw; /* the last sequence sent to each closed subscription of this node */
	uint64_t cur_flush_us;     /* monotonic time of the last flush, 0 until the first */
	uint64_t cursor_index;     /* log index of the last CURSOR entry proposed here, 0 for none */
	int32_t cur_target;        /* the node that the batch being built goes to */
	bool cur_dirty;            /* an ack changed cur_local since the last checkpoint save */

	/* Leases (server_lease.c). The Raft thread owns all of these. */
	rr_standby_list_t *lease_local;    /* the consumers of this node that want the active role */
	rr_standby_list_t *lease_registry; /* leader: the consumers of every node, in arrival order */
	rr_lease_rel_t *lease_rel;         /* follower: releases that are sent again */
	size_t lease_rel_count;
	size_t lease_rel_cap;
	uint64_t lease_flush_us;  /* monotonic time of the last refresh, 0 until the first */
	uint64_t lease_index;     /* log index of the last LEASE entry proposed here, 0 for none */
	uint64_t lease_leader_us; /* monotonic time this node became leader, 0 when it is not */
	bool lease_dirty;         /* the leader should look at the leases at the next tick */
	rr_standby_list_t
	    *lease_released;      /* leader: owners that sent a release, until the lease moves */
	bool lease_fenced;        /* owner timeout: this node delivers for no subscription */
	int32_t leader_seen;      /* the leader at the last tick, 0 for none */
	uint64_t leader_heard_us; /* last message from the leader, 0 until the first tick */
	uint64_t term_seen;       /* the term at the last tick */
	uint64_t feed_epoch;      /* visible epoch at the last wake of this group's feeds */
	uint64_t sub_lease_epoch; /* lease epoch at the last reconcile of the subscriptions */
	uint64_t sub_set_index;   /* log index of the last cursor SET at that reconcile */
	bool sub_reconcile;       /* a subscription was added since the last reconcile */

	/* Read index (server_read.c) and the SUBSCRIBE requests that wait for it. Raft thread. */
	uint64_t rd_token;   /* the last token this node made: a random upper half, then a count */
	uint64_t rd_done;    /* the highest token that a leader answered */
	uint64_t rd_index;   /* the highest index of the answers */
	uint64_t rd_sent_us; /* monotonic time of the last ask */
	rr_srvread_peer_t
	    rd_peers[RR_CONSENSUS_MEMBERS_MAX]; /* leader: nodes that wait, 24 bytes each */
	uint8_t rd_state;                       /* leader: the confirmation that runs */
	struct client_req *sub_wait_head;       /* SUBSCRIBE requests, oldest first */
	struct client_req *sub_wait_tail;

	/* Transactions (server_txn.c, server_txn_decide.c). The Raft thread owns all of these. */
	struct client_req *cl_wait_head; /* commits that wait for their entry to be applied */
	struct client_req *cl_wait_tail;
	uint64_t prepare_pending_count; /* PREPARE entries proposed and not yet applied */
	uint64_t prepare_pending_bytes;
	uint64_t prepared_scan_us; /* monotonic time of the last age scan */
	uint64_t prepared_warn_us; /* monotonic time of the last warning about the oldest one */
	uint64_t age_abort_index;  /* log index of the last abort that the age limit proposed */
	rr_txn_stamp_t stamp;

	/* The extensions that the topics of this group enable (server_extstate.c). Raft thread. */
	rr_apply_ext_state_t ext_state; /* the result of the last check */
	char ext_bad[65];               /* the first missing extension, for the log */
	uint32_t ext_bad_topic;
} rr_server_group_t;

struct rr_server {
	rr_config_t cfg;
	uint8_t kek[RR_KEY_BYTES];
	bool has_kek;
	rr_server_group_t *groups; /* the open data groups in id order, or NULL. Raft thread */
	/* Failed with RR_ERR_CORRUPT: refused, closed once their checkpoint ends. Raft thread */
	rr_server_group_t *closing;
	rr_server_group_t cluster; /* the cluster group. Raft thread */
	/* Cluster log indexes of the last topic changes proposed here, 0 for none. */
	uint64_t topic_create_index;
	uint64_t topic_drop_index;
	uint32_t topic_drop_id; /* the topic of that drop */
	uint64_t alter_index;
	uint32_t alter_topic_id; /* the topic of that alter */
	uint64_t ext_index;      /* log index of the last TOPIC_EXT proposed here, 0 for none */
	uint32_t ext_topic_id;   /* the topic of that change */
	rr_srv_extfile_slot_t extfile_pending[RR_SERVER_EXTFILE_PENDING_MAX];
	uint64_t acl_change_index; /* log index of the last ACL change proposed here, 0 for none */

	rr_extl_peer_t extl[RR_CONSENSUS_MEMBERS_MAX]; /* leader: loaded extensions of each peer */
	size_t extl_count;
	rr_mutex_t extl_mu; /* guards extl and extl_count: a client thread may read them */
	bool extl_mu_ready;
	rr_health_peer_t hnodes[RR_CONSENSUS_MEMBERS_MAX]; /* health of each peer, guarded by extl_mu */
	size_t hnode_count;
	uint8_t *hbody;   /* the last NODE_HEALTH body sent, RR_NET_NODE_HEALTH_MAX bytes; NULL alone */
	size_t hbody_len; /* its length */
	/* Raft thread: the data groups that list this node and are not open on it, ascending. */
	uint32_t haffected[RR_META_GROUPS_MAX];
	uint16_t haffected_count;
	uint64_t hsent_us;   /* monotonic time of the last NODE_HEALTH broadcast, 0 for none */
	uint64_t hperiod_us; /* resend time of an unchanged report, 0 for RR_SRVHEALTH_SEND_US */
	/* The last EXT_LOADED to the leader of the cluster group. */
	uint64_t extl_sent_us;                      /* monotonic time, 0 for none */
	uint64_t extl_led_us;                       /* Raft thread: when this node began leading, 0 */
	int32_t extl_sent_to;                       /* the leader that frame went to */
	uint8_t extl_sent_n;                        /* the number of names in it */
	rr_heard_t heard[RR_CONSENSUS_MEMBERS_MAX]; /* last message from each peer */
	size_t heard_count;
	char self_host[RR_NODE_HOST_MAX + 1]; /* this node address from tls_cert, "" without a cert */
	uint16_t self_port;                   /* 0 without a cert */
	int32_t promoting_id; /* Raft thread: a node whose promotion is proposed, 0 for none */
	bool joiner_mode;     /* started with no saved member list and bootstrap = false */
	bool fresh_sent;      /* the HELLO of this node says it has applied nothing */
#ifdef RR_TEST_HOOKS
	_Atomic uint32_t test_cut;   /* group id + 1 whose consensus frames are dropped, 0 for none */
	_Atomic uint32_t test_close; /* the data group to close at the next tick, 0 for none */
	_Atomic uint32_t test_hold;  /* the data group not to open, 0 for none */
	_Atomic uint32_t test_fail;  /* the data group whose next consensus tick fails, 0 for none */
	_Atomic int test_fail_st;    /* the status of that failure */
	_Atomic uint64_t test_checkpoint_budget; /* checkpoint budget in us + 1, 0 for the default */
	_Atomic bool test_writer_hold;           /* the tick writes no queued run in manual mode */
	uint32_t test_store_ring; /* the ring of each store opened from now on, 0: default */
	uint64_t test_pin_bytes;  /* the pin budget of each consensus started from now on, 0: default */
	bool test_real_threads;   /* groups start a store thread and writer threads */
	_Atomic uint32_t test_writer_fail; /* runs that fail with test_writer_st before a write */
	_Atomic int test_writer_st;
	_Atomic uint32_t test_table_fail; /* table additions that fail with test_table_st */
	_Atomic int test_table_st;
	_Atomic uint32_t test_compact_delay_ms; /* the flusher waits this long to report a compaction */
	_Atomic uint32_t test_drop_halt;        /* the drop step that stops, 0 for none */
	rr_server_test_topic_gap_fn test_topic_gap; /* the ticking thread only */
	void *test_topic_gap_ctx;
	_Atomic uint32_t test_probe_req; /* group id + 1 that a test thread asks about, 0 for none */
	_Atomic uint64_t test_probe_seq; /* Raft thread: raised with release once the answer is set */
	rr_status_t test_probe_st;       /* the answer: written only between a request and its seq */
	rr_server_test_group_t test_probe_out;
	/* A status that replaces each applied-index read at a group start, RR_OK for none. */
	_Atomic int test_applied_read;
	uint64_t test_cluster_stop; /* Raft thread: the cluster applies no entry above it, 0 for none */
	rr_status_t test_install_fail; /* Raft thread: each cluster install fails with it, or RR_OK */
#endif
	bool forming; /* Raft thread: clustered with no member list, waits for FOUND_COMMIT */
	rr_net_found_prepare_t *found_hold; /* Raft thread: the list of FOUND_PREPARE, or NULL */
	uint32_t found_digest;              /* digest of found_hold */
	uint64_t found_deadline_us;         /* monotonic time at which found_hold is dropped */
	uint64_t found_exit_us;             /* after FOUND_COMMIT: when rr_server_run returns, else 0 */
	struct {
		int32_t id;
		bool erred;        /* the ERROR was logged at us */
		uint64_t first_us; /* the first refusal, logged as a WARN */
		uint64_t us;
	} fresh_warn[RR_CONSENSUS_MEMBERS_MAX]; /* Raft thread: when each fresh voter was logged */
	rr_net_peers_t *net; /* NULL for a single voting node. Started after consensus */

	/*
	 * Client requests. Client threads queue them under cl_mu. The Raft thread answers
	 * them in rr_server_clients_pump and owns cl_pending.
	 */
	rr_mutex_t cl_mu;
	bool cl_ready;
	bool cl_closing;
	struct client_req *cl_head;
	struct client_req *cl_tail;
	size_t cl_queued;
	_Atomic uint32_t cl_max; /* queued requests allowed: rr_srvcl_queue_max, which can change */
	uint32_t cl_cap;         /* max_connections at start */
	uint32_t cl_cap_monitor; /* reserved_monitor_connections at start */
	uint32_t cl_cap_admin;   /* reserved_admin_connections at start */
	struct client_req *cl_pending;
	struct rr_srvwork *work;       /* runs the requests that may block (server_work.c) */
	struct rr_srvidx *idx;         /* writes the indexes of sealed files (server_index.c) */
	struct client_req *twait_head; /* requests for a topic not known here, oldest first */
	struct client_req *twait_tail;

	rr_sub_t *subs; /* open subscriptions. The Raft thread changes the list under sub_mu */
	rr_mutex_t
	    sub_mu; /* a client thread looks a subscription up while the Raft thread changes it */
	bool sub_mu_ready;
	size_t sub_count;
	uint32_t sub_next_id;
	/* The ACL table version that the open subscriptions were last checked at. */
	uint64_t sub_acl_version;

	/* Open client transactions, keyed by session. The Raft thread owns them (server_txn.c). */
	struct txn_session *txn_sessions[RR_SERVER_TXN_BUCKETS];
	uint64_t txn_staged_bytes; /* staged bytes of all open transactions */
	uint64_t txn_seq;          /* the last transaction sequence issued */
	uint64_t none_rejects; /* publishes with no reply that were refused since the last warning */
	uint64_t none_warn_us;
	rr_pool_t *reqs; /* flush requests: the Raft thread gets, the flusher thread puts back */
	uint64_t req_capacity;
	uint8_t *read_buf; /* the Raft thread reads old log entries into it */
	/* Scratch of the Raft thread, shared by every group. RR_NET_AUX_BODY_MAX bytes each. */
	uint8_t *cur_buf;   /* one batch of cursor rows */
	uint8_t *lease_buf; /* one lease frame or entry */
	uint32_t read_cap;
	uint8_t *segment_buf; /* RR_SEGMENT_BUF_BYTES. Raft thread, for every group */

	uint64_t last_checkpoint_us; /* Raft thread: start of the last round. 0 until the first tick */
	uint64_t checkpoint_pos;     /* Raft thread: 0 between rounds, else 1 + the next group id */
	uint64_t last_writeback_us;  /* Raft thread: the last segment writeback pass */
	uint64_t group_retry_us;     /* Raft thread: no group is opened before this time */
	uint64_t founding_proposed; /* Raft thread: the FOUNDING_LIST index proposed here, 0 for none */
	uint64_t unlist_seen; /* Raft thread: the cluster applied index of the last unlisted check */
	/* Raft thread: data groups whose open failed for good, not tried again until a restart. */
	uint32_t open_held[RR_META_GROUPS_MAX];
	uint32_t open_held_count;

	/* The Raft loop sleeps on wake_cv. The flusher done callback and stop signal it. */
	rr_mutex_t wake_mu;
	rr_cond_t wake_cv;
	_Atomic bool sleeping;
	_Atomic bool stopping;
	_Atomic bool reload_requested;
	int reload_tls;         /* in one reload: 0 not tried, 1 loaded, 2 failed */
	rr_ext_manager_t **ext; /* owned by the caller. NULL means a reload cannot load extensions */
	const rr_ext_seal_t *ext_seal; /* owned by the caller. NULL: plain local files */
	rr_hooks_file_ops_t file_ops;  /* what file_*_global of the extensions reaches */
	_Atomic int ext_health;        /* the worst ext_state of the data groups */
	uint64_t ext_warn_us;          /* when the unhealthy WARN was last logged */
	_Atomic uint64_t tick_us;      /* when the Raft thread last ticked, 0 before the first tick */
	bool wake_ready;
	bool unlist_held; /* Raft thread: a copy that its row does not list was kept */
	/* Raft thread: the member list ask of a cluster group with no leader (server_members_ask.c). */
	uint64_t mask_token;   /* the token of the ask that is not answered yet, 0 for none */
	uint64_t mask_sent_us; /* the last ask, or when the leader was lost. 0 while there is one */
	int32_t mask_to;       /* the node asked last */
	uint32_t mask_next;    /* the next member to ask, round robin */
};

/* Set the id and the folders of a zeroed data group. Opens nothing. */
void rr_server_group_init(struct rr_server *srv, rr_server_group_t *g, uint32_t id);

/* Add a data group to srv->groups, in id order. It stays at its address until it is closed. */
void rr_server_group_link(struct rr_server *srv, rr_server_group_t *g);

/*
 * Close one running data group and free it. Its files stay. Requests that wait for an entry of it
 * are answered BUSY, its transactions are aborted and its subscriptions end with TOPIC_DELETED.
 * RR_ERR_INVALID for the default group and the cluster group. Raft thread, not from inside
 * consensus or a walk of srv->groups.
 */
rr_status_t rr_server_group_close(rr_server_group_t *g);

/*
 * A CORRUPT or IO failure of the consensus of a running data group marks it failed and gives RR_OK:
 * it is held out, not the node. Any other status, and every status of the cluster group, is given
 * back. log: write the ERROR here. Raft thread.
 */
rr_status_t rr_server_group_fail(rr_server_group_t *g, rr_status_t st, bool log);

/*
 * Close the failed data groups and hold them out until rrd restarts. A CORRUPT copy saves its
 * checkpoint first, so the next start finds the same conflict. Raft thread, as for close.
 */
void rr_server_group_close_failed(struct rr_server *srv);

/*
 * Delete the open groups that the cluster group has deleted, with their files. The cluster
 * checkpoint is saved first: when that fails nothing is deleted. Raft thread, as for close.
 */
rr_status_t rr_server_group_delete_dead(struct rr_server *srv);

/*
 * Delete the open data groups whose row no longer lists this node, with their files, as for
 * delete_dead. A group that this node leads, or holds as a voter in its own Raft view, is kept with
 * a WARN and checked again each tick. Otherwise it runs only when the cluster group applied more.
 * Nothing before FOUNDING_LIST is applied. Raft thread.
 */
rr_status_t rr_server_group_delete_unlisted(struct rr_server *srv);

/* At start: delete what is left of deleted groups, and finish a marked delete. */
rr_status_t rr_server_group_sweep(struct rr_server *srv);

/* True when this node has the log folder of the group and no delete marker for it. */
bool rr_server_group_has_copy(const struct rr_server *srv, uint32_t id);

/*
 * The lowest id of a data group copy that this node holds or lost (any: a saved member list in its
 * log folder, or its held mark) and of one with a saved member list (listed). 0 for none. Before
 * the server runs.
 */
rr_status_t rr_server_group_first_copy(const struct rr_server *srv, uint32_t *any,
                                       uint32_t *listed);

#define RR_SERVER_HELD_SUFFIX ".held"

/*
 * The held mark <txlog_dir>/<group id>.held says that this node saved a member list of the group.
 * It outlives the group's folders, and goes only when the copy is deleted on purpose or when a
 * snapshot install that was cut short is wiped. Raft thread.
 */

/* Write the mark once the saved state of the group has members. A failure is tried again. */
void rr_srvheld_note(rr_server_group_t *g);

bool rr_srvheld_present(const struct rr_server *srv, uint32_t id);

/*
 * True when the mark is there and the saved state of the group has no member list. Not while a
 * snapshot install that was cut short waits for its recovery.
 */
bool rr_srvheld_lost(const struct rr_server *srv, uint32_t id);

/* Durable when this returns RR_OK. A mark that is not there is RR_OK. */
rr_status_t rr_srvheld_remove(const struct rr_server *srv, uint32_t id);

/* Free every data group. Call when everything in them is closed. */
void rr_server_group_free_all(struct rr_server *srv);

/*
 * The entry at index of the cluster log has made a data group. Save the members of its row at that
 * entry as its first members, so every listed node starts it with the same voters. A node that is
 * not listed, or that joined after the entry, saves nothing. Raft thread.
 */
rr_status_t rr_server_group_found(struct rr_server *srv, uint32_t id, uint64_t index);

/*
 * Open and start every group of the group table that lists this node, or of which it has a copy,
 * and is not open. A group that fails to open stays closed and the others are tried. A failure that
 * can clear is tried again after a wait. A failure that cannot clear while the node runs (damaged
 * or missing saved data, a setting that does not fit the saved files) holds the group out until a
 * restart. A group whose copy is lost (rr_srvheld_lost) is not opened: it is logged, the others
 * open, and the next try waits. Raft thread, or before the server runs.
 */
void rr_server_group_open_all(struct rr_server *srv);

/* The same each tick, after the deletes of groups this node no longer holds. */
rr_status_t rr_server_group_tick(struct rr_server *srv);

/* The group of an id, the cluster group included, or NULL. */
rr_server_group_t *rr_server_group_find(struct rr_server *srv, uint32_t id);

/* The data group of an id, or NULL. */
rr_server_group_t *rr_server_group_find_data(struct rr_server *srv, uint32_t id);

/* rr_server_group_find and rr_server_group_find_data for a caller that only reads. */
const rr_server_group_t *rr_server_group_find_const(const struct rr_server *srv, uint32_t id);
const rr_server_group_t *rr_server_group_find_data_const(const struct rr_server *srv, uint32_t id);

/* The name of a group id, the cluster group included, or "" for an unknown id. */
const char *rr_server_group_name(const struct rr_server *srv, uint32_t id);

/*
 * Open the log and the saved state, and create the apply step at the checkpoint. It applies
 * nothing: consensus does that. Needs srv->cfg and srv->kek. On an error the caller destroys the
 * server, which releases whatever was opened. RR_ERR_CORRUPT means lost data: the node must refuse
 * to start.
 */
rr_status_t rr_server_recover(rr_server_group_t *g);

/* The checkpoint's applied index in g->dir, 0 when there is none: every entry up to it is synced.
 */
rr_status_t rr_server_recover_synced_index(const rr_server_group_t *g, uint64_t *index);

/* The index of the synced mark in g->dir, for an error line: 0 when there is none or it is bad. */
uint64_t rr_server_recover_marked_index(const rr_server_group_t *g);

/* [storage] synced_mark_interval for rr_flusher_config_t. */
uint64_t rr_server_mark_interval_ms(const struct rr_server *srv);

/*
 * Check server_role against the saved state. Standalone drops every [cluster] value. A clustered
 * node needs a node certificate with the node SAN. Each problem logs one ERROR line. Call after
 * rr_server_recover.
 */
rr_status_t rr_server_check_role(struct rr_server *srv);

/* Raft thread, each tick: drops a held list at its deadline. */
void rr_srvfound_tick(struct rr_server *srv);

/* Free a held list. */
void rr_srvfound_drop(struct rr_server *srv);

/*
 * The apply step's way to open the segments of a topic (rr_apply_topic_ops_t). Creates
 * <topics_dir>/<name> and one file per partition when they are missing, opens them when they exist,
 * and keeps every writer in srv->segs. ctx is the server.
 */
rr_status_t rr_server_open_topic(void *ctx, const rr_topic_def_t *def, const uint64_t *synced_next,
                                 rr_segment_t **segments);

/*
 * Remove the segment files of dead topics from one topic folder. A file is dead when its header
 * topic id is at or below the id high-water mark, belongs to no live topic and is not keep_id (0
 * for none). A file with any other id, an unreadable header or a name that is not a segment name is
 * left alone. The folder goes too when it ends up empty. *removed counts the files. Failures only
 * log. Raft thread, or before the server runs.
 */
rr_status_t rr_server_sweep_folder(rr_server_group_t *g, const char *dir, uint32_t keep_id,
                                   uint32_t *removed);

/* rr_server_sweep_folder for every folder of topics_dir. Returns the number of files removed. */
uint32_t rr_server_sweep_dead_topics(rr_server_group_t *g);

/* Close every open segment of the group. Call after the apply step is destroyed. */
void rr_server_close_segments(rr_server_group_t *g);

/*
 * Start the cluster group, then the default group: create consensus at the checkpoint, load the
 * log entries after it and start the flusher. A log belongs to its flusher until it stops.
 */
rr_status_t rr_server_start_consensus(struct rr_server *srv);

/* Start consensus and the flusher of one data group after rr_server_recover. Needs the pool. */
rr_status_t rr_server_start_group(rr_server_group_t *g);

/* Start the links to the other members. Does nothing for a group of one. Needs consensus. */
rr_status_t rr_server_start_net(struct rr_server *srv);

/* Start the network with no links, when it is not running yet. Links come from member events. */
rr_status_t rr_server_net_ensure(struct rr_server *srv);

/* Copy the members of the group, as of the applied index, into the state that is saved. */
void rr_server_capture_members(struct rr_server *srv);

/* The same for one group. Does nothing without consensus or while the node is forming. */
void rr_server_capture_group(rr_server_group_t *g);

void rr_server_member_to_meta(const rr_consensus_member_t *in, rr_meta_member_t *out);

/*
 * The cluster-wide settings (server_settings.c). Load sets srv->cfg.global from the saved settings
 * (the defaults when none are saved) and refuses a saved value that is out of range. Get reads the
 * saved values. Store copies s into the metadata for the next save.
 * Apply runs a SETTING entry on the Raft thread: it saves the value in the metadata file and
 * uses it at once, except max_frame_bytes, which the network reads at start. Live pushes the
 * values in use to a running consensus. Set proposes one change on the leader: *restart is true
 * when the value takes effect after a restart.
 */
rr_status_t rr_server_settings_load(struct rr_server *srv);
void rr_server_settings_get(const struct rr_server *srv, rr_net_settings_t *out);
rr_status_t rr_server_settings_store(struct rr_server *srv, const rr_net_settings_t *s);
rr_status_t rr_server_settings_apply(struct rr_server *srv, const uint8_t *payload, size_t len);
void rr_server_settings_live(struct rr_server *srv);
rr_status_t rr_server_settings_set(struct rr_server *srv, uint16_t key, uint64_t value,
                                   uint64_t *index, bool *restart);

/* The voting rows of a member table. */
size_t rr_server_voter_count(const rr_consensus_member_t *table, size_t count);

/*
 * RR_ERR_LIMIT when the open file limit cannot hold every connection, the node links and the open
 * log and segment files. Readers of consumers and topics made later are not counted.
 */
rr_status_t rr_server_files_check(const struct rr_server *srv, uint64_t limit);

/* Warns when the voters are at or below min_voters: the failures the cluster tolerates. */
void rr_server_floor_warn(uint32_t min_voters, size_t voters);

/* Hand the messages that arrived from peers to consensus. Raft thread. */
rr_status_t rr_server_net_pump(struct rr_server *srv);

/* True when received messages wait. Safe from any thread. */
int rr_server_net_pending(struct rr_server *srv);

/* The consensus ops over the flusher, the apply step and meta.mta. ctx is the server. */
void rr_server_make_ops(rr_server_group_t *g, rr_consensus_ops_t *ops);

/* Open the log and saved state of the cluster group. Call after rr_server_recover. */
rr_status_t rr_server_cluster_open(struct rr_server *srv);

/* rr_server_snapshot_install for the cluster group: only its log and meta.mta are replaced. */
rr_status_t rr_server_cluster_install(struct rr_server *srv, const char *staging, uint64_t index,
                                      uint64_t term, rr_consensus_member_t *members, size_t max,
                                      size_t *count);

/* Save the cluster group at its applied index, offer it as snapshot; a forming node saves none. */
rr_status_t rr_server_cluster_checkpoint(struct rr_server *srv);

/* Stop the flusher and consensus of the cluster group. Call before the request pool goes. */
void rr_server_cluster_stop(struct rr_server *srv);

/* Save a checkpoint when asked, free the saved state and close the log of the cluster group. */
void rr_server_cluster_close(struct rr_server *srv, bool checkpoint);

/* How many more commits the flusher queue takes before it rejects them. */
uint64_t rr_server_queue_room(const struct rr_server *srv);

/*
 * The final save, at a shutdown: settle the store, sync the segments and save the checkpoint
 * (meta.mta), waiting for the writers; a pending one is taken first if its store saved it, else
 * freed. A store that left decided entries gets no checkpoint: RR_OK, and the next start replays
 * the log from the last one saved. Raft thread. Logs a failure and returns it.
 */
rr_status_t rr_server_save_checkpoint(rr_server_group_t *g);

/*
 * Forget the pending checkpoint of g: its state would name files that are about to change. Its
 * local cursors count as not saved.
 */
void rr_server_checkpoint_abandon(rr_server_group_t *g);

/*
 * Captures the members and the local cursors into the group's state and copies what the apply does
 * not hold into image. The checkpoint_fill op of a data group (rr_apply_topic_ops_t). Raft thread.
 * ctx is the group.
 */
rr_status_t rr_server_checkpoint_fill(void *ctx, rr_meta_t *image);

/*
 * The save function of a data group's store (rr_apply_store_config_t.save): writes meta.mta. Store
 * thread; it reads only the group's id and folder. ctx is the group.
 */
rr_status_t rr_server_checkpoint_save(void *ctx, const rr_meta_t *image);

/*
 * Every checkpoint_interval: save the checkpoint, then ask the flusher to delete the log files that
 * no node needs. Raft thread. Never fails the tick: a failed
 * save only delays the compaction.
 */
rr_status_t rr_server_checkpoint_tick(struct rr_server *srv);

/* Log a WARN when the bootstrap admin_principal is set and no full-admin ACL rule exists. */
void rr_server_acl_warn_bootstrap(const struct rr_server *srv);

/* Save the cluster group when its ACL table changed: a restart must not honor a revoked rule. */
rr_status_t rr_server_acl_save(struct rr_server *srv);

/*
 * Give the apply step its way to read PREPARE entries, and reserve the message ids of the prepared
 * transactions. Call after the replay state is open.
 */
rr_status_t rr_server_prepared_setup(rr_server_group_t *g);

/*
 * The apply step's way to fill the duplicate window of a restored topic (rr_apply_topic_ops_t
 * scan_ids): the ids of the open files, and the id indexes of the sealed files, which it makes
 * again when one is missing or damaged. ctx is the server.
 */
rr_status_t rr_server_scan_ids(void *ctx, const rr_topic_def_t *def, uint64_t first_seq,
                               uint64_t end_seq, const rr_apply_id_sink_t *sink);

/*
 * The apply step's way to write the id index of a sealed file and open it (rr_apply_topic_ops_t
 * write_id_index). ctx is the server.
 */
/* Every id of a segment file, in a new array that the caller frees. *list is NULL for none. */
rr_status_t rr_server_collect_ids(const char *path, const uint8_t *kek, rr_idindex_entry_t **list,
                                  size_t *n);

rr_status_t rr_server_write_id_index(void *ctx, const rr_topic_def_t *def, uint32_t part,
                                     uint64_t base_offset, rr_idindex_entry_t *entries, size_t n,
                                     rr_idindex_t **out);

/*
 * The lowest log index that the saved checkpoint still needs for a prepared transaction, or
 * UINT64_MAX when none is prepared. The log delete floor never goes above it.
 */
uint64_t rr_server_prepared_floor(const rr_server_group_t *g);

/* Set up the lock of the subscription list. Call before the network starts. */
rr_status_t rr_srvsub_init(struct rr_server *srv);

/* Free it. Call after the network has stopped. Safe after a failed init. */
void rr_srvsub_destroy(struct rr_server *srv);

/*
 * Raft thread, every tick: end the wait of the client loops that have feeds when the apply step
 * has published new messages, an ack has opened a window, or a subscription has started.
 */
void rr_srvsub_wake(rr_server_group_t *g);

/* Raft thread, each tick: answer the SUBSCRIBE requests whose wait for current state has ended. */
void rr_srvsub_wait_tick(rr_server_group_t *g);

/* Raft thread: run the requests for an unknown topic whose cluster state is current; refuse the
 * late ones. */
void rr_srvtwait_tick(struct rr_server *srv);

/*
 * Read index (server_read.c), Raft thread. rr_srvread_ask makes a token and asks the leader of the
 * group, which may be this node, for an index. State that has the index applied is no older than
 * the ask.
 */
rr_status_t rr_srvread_ask(rr_server_group_t *g, uint64_t *token);

/* True when a leader answered the token, or a later one. */
bool rr_srvread_answered(const rr_server_group_t *g, uint64_t token);

/* True when the token is answered and this node has applied the index of the answer. */
bool rr_srvread_current(const rr_server_group_t *g, uint64_t token);

/* Each tick. waiting: an asker still waits, so an ask with no answer goes out again. */
void rr_srvread_tick(rr_server_group_t *g, bool waiting);

/* The handler for READ_INDEX and READ_INDEX_OK. */
void rr_srvread_on_frame(rr_server_group_t *g, int32_t from, uint8_t type, const uint8_t *body,
                         size_t len);

/*
 * Raft thread, each tick: start the subscriptions that the lease names, stop the others. An owner
 * whose cursor an applied SET moved to a new generation starts again on it.
 */
void rr_srvsub_reconcile(rr_server_group_t *g);

/*
 * Raft thread, once per tick: after the ACL table changed, end with DENIED every subscription whose
 * principal lost consume on its topic. No frame is built for it after this; one built before may
 * still be sent. Other nodes end theirs when they apply the change.
 */
void rr_srvsub_acl_check(struct rr_server *srv);

/* Make the cursor tables and the buffer. Call before the network starts. */
rr_status_t rr_srvcur_init(rr_server_group_t *g);

/* Free them. Call after the network has stopped. Safe after a failed init. */
void rr_srvcur_destroy(rr_server_group_t *g);

/*
 * Copy the local cursors that are ahead of the applied table into the state that the checkpoint
 * saves. Raft thread. Does nothing after rr_srvcur_destroy.
 */
void rr_srvcur_capture(rr_server_group_t *g);

/* Fill the local cursors from the saved state. Call once after rr_server_recover. */
void rr_srvcur_load(rr_server_group_t *g);

/*
 * Raft thread, every tick: every ack_flush_interval, a leader proposes one CURSOR entry for the
 * cursors that are ahead of the applied table, and a follower sends them to the leader.
 */
void rr_srvcur_tick(rr_server_group_t *g);

/* Raft thread: the next rr_srvcur_tick flushes without waiting for the interval. */
void rr_srvcur_expedite(rr_server_group_t *g);

/* True when no cursor of the subscription waits to reach the log: not at the leader's pending table
 * and not ahead of the applied table in the local one. A lease moves only then. */
bool rr_srvcur_stream_quiet(const rr_server_group_t *g, uint32_t topic_id, const char *name);

/* The group forms of rr_server_cursor_get and rr_server_cursor_ack. */
void rr_srvcur_get(const rr_server_group_t *g, uint32_t topic_id, const char *name,
                   int replicated_only, uint32_t *generation, uint64_t *value);
rr_status_t rr_srvcur_ack(rr_server_group_t *g, uint32_t topic_id, const char *name,
                          uint32_t generation, uint64_t value);

/* The group forms of rr_server_lease_owner, rr_server_lease_request and rr_server_lease_release. */
int rr_srvlease_owner(const rr_server_group_t *g, uint32_t topic_id, const char *name,
                      uint32_t *node, uint64_t *session);
rr_status_t rr_srvlease_request(rr_server_group_t *g, uint32_t topic_id, const char *name,
                                uint64_t session);
rr_status_t rr_srvlease_release(rr_server_group_t *g, uint32_t topic_id, const char *name,
                                uint64_t session);

/* The group forms of rr_server_commit_encoded, rr_server_prepare_encoded and rr_server_decide. */
rr_status_t rr_srvgroup_commit(rr_server_group_t *g, uint64_t producer_id, uint64_t txn_seq,
                               uint32_t msg_count, const uint8_t *msgs, size_t msgs_len,
                               uint64_t *index);
rr_status_t rr_srvgroup_prepare(rr_server_group_t *g, const char *principal, uint64_t producer_id,
                                uint64_t txn_seq, uint32_t msg_count, const uint8_t *msgs,
                                size_t msgs_len, uint64_t *index);
rr_status_t rr_srvgroup_decide(rr_server_group_t *g, bool commit, uint64_t prepare_index,
                               uint64_t producer_id, uint64_t txn_seq, uint64_t *index);

/* True for the kinds that carry a commit time: PREPARE, COMMIT and ABORT. */
bool rr_srvgroup_kind_timed(uint8_t kind);

/*
 * Raft thread: raise the stamp of g to the time of a PREPARE, COMMIT or ABORT entry in its log, so
 * the next time is above it. A payload that does not decode is left for the apply to report.
 */
void rr_srvgroup_stamp_seen(rr_server_group_t *g, uint8_t kind, const uint8_t *payload, size_t len);

/* Raft thread: note a message from a peer. Each message counts as a sign of life. */
void rr_srvheard_note(struct rr_server *srv, int32_t from);

/*
 * Raft thread, each tick before the reconcile: sets lease_fenced. A follower is fenced when the
 * leader was silent for owner_timeout. A leader is fenced when no majority of voters was heard in
 * that time. A fenced node delivers nothing and stops refreshing its consumers.
 */
void rr_srvlease_fence_check(rr_server_group_t *g);

/* Raft thread, each tick after consensus ticked: logs a new leader, a lost one and a new term. */
void rr_srvleader_watch(rr_server_group_t *g);

/* Raft thread. The ready voter with the highest log index, ties by the lowest id, or NULL. */
const rr_consensus_member_t *rr_srvleader_pick(struct rr_server *srv, const rr_server_group_t *g,
                                               const rr_consensus_member_t *table, size_t count);

/*
 * A log that waits for disk space (server_log_full.c), Raft thread. tick first passes the appends
 * the flusher gave back to consensus, once every append sent was answered. Then it sets log_full
 * from the flusher: while set the node is not electable, a leader hands the group to another
 * voter, and an ERROR repeats each second. propose is rr_consensus_propose, refused with
 * RR_ERR_TIMEOUT while the log waits, as during a leader transfer.
 */
void rr_srvfull_tick(rr_server_group_t *g);

/*
 * A leader of g that cannot go on hands the group to the best voter: the transfer target, -1 when
 * this node does not lead or no voter is ready. Raft thread.
 */
int32_t rr_srvfull_hand_off(rr_server_group_t *g);

/*
 * Segments that wait for space or memory (server_log_full.c), Raft thread, after the writers were
 * polled. While a writer of g is stalled, seg_full is set: the apply is paused, the node is not
 * electable, a leader hands the group to another voter, and an ERROR repeats each second. An INFO
 * says when it clears.
 */
void rr_srvsegfull_tick(rr_server_group_t *g);
rr_status_t rr_srvfull_propose(rr_server_group_t *g, uint8_t kind, size_t len,
                               rr_consensus_fill_fn fill, void *ctx, uint64_t *index);

/* Make the lease lists and the buffer. Call before the network starts. */
rr_status_t rr_srvlease_init(rr_server_group_t *g);

/* Free them. Call after the network has stopped. Safe after a failed init. */
void rr_srvlease_destroy(rr_server_group_t *g);

/*
 * Raft thread, every tick: a leader proposes LEASE entries for the subscriptions whose active role
 * is free, and a follower sends its consumers and its releases to the leader.
 */
void rr_srvlease_tick(rr_server_group_t *g);

/* What the leader knows about one extension on one node. */
typedef enum rr_extl_state {
	RR_EXTL_HAS,
	RR_EXTL_LACKS,
	RR_EXTL_UNKNOWN /* no report, or one older than RR_SRVEXTL_STALE_US */
} rr_extl_state_t;

/* A follower repeats its report at this interval. A report older than STALE counts as none. */
#define RR_SRVEXTL_SEND_US 1000000ull
#define RR_SRVEXTL_STALE_US 3000000ull
#define RR_SRVHEALTH_SEND_US 5000000ull
#define RR_SRVHEALTH_STALE_US 15000000ull

/* Make the mutex of the reports. Call before the network starts. Safe to destroy after a failure.
 */
rr_status_t rr_srvextl_init(struct rr_server *srv);
void rr_srvextl_destroy(struct rr_server *srv);

/*
 * Raft thread, every tick: a node sends the names of its loaded extensions to the leader of the
 * cluster group once a second, and at once when that leader or the number of names changes. A node
 * that does not lead the cluster group forgets the reports it holds.
 */
void rr_srvextl_tick(struct rr_server *srv);

/* The handler for EXT_LOADED: the cluster leader keeps the list, another node drops the frame. */
rr_status_t rr_srvextl_on_frame(void *ctx, int32_t from, uint8_t type, const uint8_t *body,
                                size_t len);

/*
 * Cluster leader: does node have the extension? This node answers from its own table. For a peer
 * the answer is RR_EXTL_UNKNOWN until its report comes in, and on a node that does not lead the
 * cluster group. Any thread.
 */
rr_extl_state_t rr_srvextl_state(struct rr_server *srv, int32_t node, const char *name);

/*
 * Raft thread, leader: every name must be loaded on every member of the group. RR_ERR_EXT_MISSING
 * when a member lacks one or is not known, unless force. RR_ERR_TIMEOUT instead when no member
 * lacks one and this node has led the cluster group for less than RR_SRVEXTL_STALE_US: a member
 * may not have reported yet. Logs one warning for the miss.
 */
rr_status_t rr_srvextl_precheck(struct rr_server *srv, const char *const *names, size_t count,
                                bool force);

/* The handler for LEASE_REQUEST and LEASE_RELEASE: they go to the registry of a leader. */
rr_status_t rr_srvlease_on_frame(void *ctx, int32_t from, uint8_t type, const uint8_t *body,
                                 size_t len);

/*
 * Raft thread: ask for a SET entry that moves a cursor (a SEEK). The leader proposes it. Another
 * node sends it to the leader, which proposes it when the generation still fits: no reply comes
 * back, the caller watches its applied cursor table. RR_ERR_DENIED when no leader is known,
 * RR_ERR_NOMEM when a queue is full.
 */
rr_status_t rr_srvcur_seek(rr_server_group_t *g, uint32_t topic_id, const char *name,
                           uint32_t expected, uint64_t value);

/* The handler for auxiliary node frames: a CURSOR_UPDATE goes to the pending table of a leader. */
rr_status_t rr_srvcur_on_frame(void *ctx, int32_t from, uint8_t type, const uint8_t *body,
                               size_t len);

/* The folder of a topic of the group. RR_ERR_INVALID when it does not fit in cap bytes. */
rr_status_t rr_server_topic_dir(const rr_server_group_t *g, const char *topic, char *out,
                                size_t cap);

/*
 * The apply step's way to start a new segment of a partition (rr_apply_topic_ops_t). Syncs the old
 * writer, makes the file for base_offset and syncs the folder. ctx is the group. It runs on the
 * partition's writer thread: it reads only what stays fixed while the group is open.
 */
rr_status_t rr_server_roll_segment(void *ctx, const rr_topic_def_t *def, uint32_t part,
                                   rr_segment_t *old, rr_segment_t **fresh);

/* The rolled op: fresh takes the place of old in g->segs. ctx is the group. Raft thread. */
rr_status_t rr_server_rolled_segment(void *ctx, rr_segment_t *old, rr_segment_t *fresh);

/*
 * The apply step's way to delete the old files of a partition (rr_apply_topic_ops_t). Deletes the
 * files that end at or below floor_offset, oldest first, never the newest, and syncs the folder.
 * It stops at the first file that it cannot delete. ctx is the server.
 */
rr_status_t rr_server_detach_files(void *ctx, const rr_topic_def_t *def, uint32_t part,
                                   uint64_t floor_offset, uint64_t index);

/*
 * The apply step's way to delete a topic (rr_apply_topic_ops_t). Ends the subscriptions of the
 * topic, closes its writers, saves the checkpoint (so a restart never needs the files), then
 * deletes the files and the folder. When the checkpoint cannot be saved the files stay. ctx is the
 * server.
 */
/* The blob ops of the topic ops: the files of storage/extblob.h under the data directory. */
/*
 * One enabled-extension row for a name: RR_ERR_INVALID for a bad name, RR_ERR_EXT_MISSING when no
 * loaded extension has it. The apply-hooks flag comes from the loaded copy.
 */
rr_status_t rr_server_ext_row(const char *name, rr_topic_ext_t *out);

/*
 * Raft thread. Propose a TOPIC_EXT that replaces the blob of one enabled extension and keeps the
 * rest. RR_ERR_DENIED when not leader, NOT_FOUND for an unknown topic, EXT_MISSING when the topic
 * has not enabled ext, CONFLICT for a stale version, TIMEOUT when a change of the topic is in
 * flight, NOMEM for a full queue, LIMIT above 4 MB. On RR_OK the entry is *index.
 */
rr_status_t rr_server_topic_ext_blob(struct rr_server *srv, const char *ext, const char *topic,
                                     uint32_t expected_version, const uint8_t *blob, size_t len,
                                     uint64_t *index, uint32_t *topic_id);

/* The apply ops for the replicated files of the extensions (server_extfile.c). */
rr_status_t rr_server_ext_file_version(void *ctx, const char *ext, const char *name,
                                       uint32_t *version);
rr_status_t rr_server_ext_file_write(void *ctx, const char *ext, const char *name, uint32_t version,
                                     const uint8_t *data, size_t len);
rr_status_t rr_server_ext_file_remove(void *ctx, const char *ext, const char *name);

rr_status_t rr_server_ext_blob_write(void *ctx, uint32_t topic_id, bool encrypted,
                                     const char *ext_name, const uint8_t *blob, size_t len);

/*
 * The key for a file of an extension that no topic owns: the KEK when [security]
 * file_encryption_enabled is set, else NULL. For a topic blob use rr_server_topic_kek.
 */
const uint8_t *rr_server_files_kek(const struct rr_server *srv);

/* The KEK for a topic: NULL when the topic is not encrypted. RR_ERR_INVALID when it is and there is
 * no key. */
rr_status_t rr_server_topic_kek(const struct rr_server *srv, bool encrypted, const uint8_t **kek);
rr_status_t rr_server_ext_blob_remove(void *ctx, uint32_t topic_id, const char *ext_name);

/* The same ops for the cluster group, which keeps its own copy of each blob. */
rr_status_t rr_server_cluster_blob_write(void *ctx, uint32_t topic_id, bool encrypted,
                                         const char *ext_name, const uint8_t *blob, size_t len);
rr_status_t rr_server_cluster_blob_remove(void *ctx, uint32_t topic_id, const char *ext_name);
rr_status_t rr_server_ext_blob_read(void *ctx, uint32_t topic_id, bool encrypted,
                                    const char *ext_name, uint8_t **blob, size_t *len);

/*
 * The drop ops of a data group (rr_apply_topic_ops_t). drop forgets the topic and records its
 * tombstone. drop_files closes its segments and renames topics/<name> to the tombstone folder,
 * deleted once a checkpoint at or above index is saved (rr_srvtomb_saved). Raft thread.
 */
rr_status_t rr_server_drop_topic(void *ctx, const rr_topic_def_t *def, uint64_t index);
rr_status_t rr_server_drop_files(void *ctx, const rr_topic_def_t *def, uint64_t index);

/* The tombstone folder of a topic: <topics_dir>/RR_SRVTOMB_PREFIX<topic_id>. */
rr_status_t rr_srvtomb_path(const rr_server_group_t *g, uint32_t topic_id, char *out, size_t cap);

/*
 * The folder that holds the files of the topic named by the len bytes at name: its tombstone
 * folder when a drop moved it there, else <topics_dir>/<name>. Raft thread.
 */
rr_status_t rr_srvtomb_topic_dir(const rr_server_group_t *g, const char *name, size_t len,
                                 char *out, size_t cap);

/* Delete the tombstones moved by drops at or below saved_index, after that checkpoint is saved. */
void rr_srvtomb_saved(rr_server_group_t *g, uint64_t saved_index);

/* True while a tombstone of a dropped topic named name is there: a new topic of it must wait. */
bool rr_srvtomb_blocks(const rr_server_group_t *g, const char *name);

/* Delete the moved tombstones at or below the saved checkpoint: a clean group saves nothing new. */
void rr_srvtomb_release(rr_server_group_t *g);

/*
 * Once per tick: the 1 s clock of a held attach (not electable, hand-off, ERROR) and of a skipped
 * one, the retry of a failed move and the checkpoint that deletes the tombstone. Raft thread.
 */
void rr_srvtomb_hold_tick(rr_server_group_t *g);

/*
 * Before def opens from a checkpoint below its drop: rename its tombstone back to its folder.
 * RR_ERR_EXISTS, with an ERROR, when both are there.
 */
rr_status_t rr_srvtomb_restore(rr_server_group_t *g, const rr_topic_def_t *def);

/* Forget the tombstone entries: the sweep at the next open owns their folders. */
void rr_srvtomb_clear(rr_server_group_t *g);

/* True on the data leader while a TOPIC_DETACH of this topic is proposed and not yet applied. */
bool rr_server_topic_dropping(const rr_server_group_t *g, uint32_t topic_id);

/* The size of a file in bytes, 0 when it cannot be read. */
uint64_t rr_server_file_bytes(const char *path);

/*
 * Every retention_check_interval, on the leader: find the files of each topic that are older than
 * its retention and propose one DETACH. Time is the commit time of the newest message, never the
 * wall clock. Raft thread. Waits while an earlier DETACH is not applied.
 */
void rr_srvret_tick(rr_server_group_t *g);

/* Raft thread. Reads the config file again when rr_server_request_reload asked for it. */
void rr_srvreload_tick(struct rr_server *srv);

/*
 * Give the abi module the calls that the file_*_global host calls reach (server_extgfile.c), and
 * take them back. clear runs after the client loops are gone.
 */
void rr_srvextfile_ops_set(struct rr_server *srv);
void rr_srvextfile_ops_clear(struct rr_server *srv);

/* Raft thread. RR_EXT_ROLE_* of this node in group g, 0 when the group is not running. */
uint32_t rr_srvext_role(const rr_server_group_t *g);

/* Raft thread. Give the apply of g the role that its extension events carry. */
void rr_srvext_apply_role(rr_server_group_t *g);

/*
 * Extension state of this node (server_extstate.c). The cb is the ext_state op of the apply step.
 * sync gives the consensus module the electable and apply flags that match the state, log_full and
 * seg_full: call it after the consensus module is created. tick repeats the WARN once a second
 * while the node is unhealthy.
 */
void rr_server_ext_state_cb(void *ctx, rr_apply_ext_state_t state, const char *ext,
                            uint32_t topic_id);
void rr_server_ext_sync(rr_server_group_t *g);

/* Raft thread. Work out the extension health of this node again, after a group was closed. */
void rr_server_ext_refresh(struct rr_server *srv);
void rr_srvext_state_tick(struct rr_server *srv);

/* server_health.c. tick is for the Raft thread, stale for any thread. */
void rr_srvhealth_tick(struct rr_server *srv);
bool rr_srvhealth_stale(const struct rr_server *srv);

/* Raft thread. The health of this node: a RR_NET_HEALTH_STATE_* value, and the reason bits. */
uint8_t rr_srvhealth_local(const struct rr_server *srv, uint32_t *reasons);

/*
 * Raft thread. True when that node says the data group lists it and is not open on it: this node
 * from its own state, a peer from a report that is not stale.
 */
bool rr_srvhealth_group_not_open(struct rr_server *srv, int32_t node, uint32_t group_id);

/*
 * Raft thread. Every node sends its report to every peer and keeps the last report of each peer.
 * The tick also frees the reports of nodes that left the member list. init allocates the send
 * buffer once the node has a peer network; destroy frees it and every stored report.
 */
rr_status_t rr_srvhealth_init(struct rr_server *srv);
void rr_srvhealth_destroy(struct rr_server *srv);
void rr_srvhealth_report_tick(struct rr_server *srv);
/*
 * Raft thread. A cluster group that has had no leader for a while asks a member it knows for its
 * applied member list, and takes in the members it lacks without a vote (MEMBERS_ASK, MEMBERS).
 * RR_ERR_INVALID, which closes the link, for a frame that breaks a rule or has a group id
 * other than 0.
 */
void rr_srvmask_tick(struct rr_server *srv);
rr_status_t rr_srvmask_on_frame(struct rr_server *srv, uint32_t group_id, int32_t from,
                                uint8_t type, const uint8_t *body, size_t len);

/*
 * A NODE_HEALTH frame. A frame that breaks a rule or has a group id other than 0 is dropped with a
 * WARN, once per run of bad frames from that node: the link stays up.
 */
rr_status_t rr_srvhealth_on_frame(struct rr_server *srv, uint32_t group_id, int32_t from,
                                  const uint8_t *body, size_t len);

/*
 * server_health_leader.c, Raft thread. The leader of a group: this node's own view when it hosts
 * the group (age 0) and every peer report that lists the group as led. The highest term wins; at
 * equal terms the newest report, and the own view counts as newest. A stale report still counts.
 * false with node 0 when no source names a leader.
 */
bool rr_srvhealth_group_leader(struct rr_server *srv, uint32_t group_id, int32_t *node,
                               uint64_t *term, uint64_t *age_us);

/* Raft thread. The leader promotes a caught-up non-voting member that is not read-only. */
void rr_srvmember_tick(struct rr_server *srv);

/* Raft thread. The cluster leader proposes FOUNDING_LIST from its applied members until applied. */
void rr_srvfounding_tick(struct rr_server *srv);

/* Raft thread. True once the cluster group applied its FOUNDING_LIST entry. */
bool rr_srvfounding_applied(const struct rr_server *srv);

/*
 * The placement of a data group from the cluster group's table: the row, or all_nodes for the
 * default group, which has none. NULL for a group that is not in the table. *changed_index is the
 * cluster log index that wrote the row, 0 without one. Raft thread.
 */
const rr_group_place_t *rr_srvmember_place(const struct rr_server *srv, uint32_t group_id,
                                           uint64_t *changed_index);

/* True when the group's members, as the cluster group applied them, include the node. */
bool rr_srvmember_listed(const struct rr_server *srv, uint32_t group_id, uint32_t node_id);

/*
 * True when the cluster table has the group and this node does not run it: it is not open here
 * and its members do not include this node. A listed group that is not open yet is not elsewhere.
 */
bool rr_srvmember_elsewhere(const struct rr_server *srv, uint32_t group_id);

/* The data-group leader makes the data group's members match its row in the cluster table. */
void rr_srvmember_reconcile_tick(rr_server_group_t *g);

/* The data-group leader makes the topics of the data group equal to the topic table. */
void rr_srvtopic_follow_tick(rr_server_group_t *g);

/* The data group on this node that has the topic, or NULL. */
rr_server_group_t *rr_srvtopic_group(const struct rr_server *srv, uint32_t topic_id);
rr_server_group_t *rr_srvtopic_group_named(const struct rr_server *srv, const char *name,
                                           uint32_t *topic_id);

/* True while a drop of this topic is proposed here in the cluster group and not yet applied. */
bool rr_srvtopic_drop_pending(const struct rr_server *srv, uint32_t topic_id);
/* On the cluster leader: false until it has applied an entry of its term, so its table is old. */
bool rr_srvtopic_table_ready(const struct rr_server *srv);

/*
 * Tell the peers whether this node is a joiner that has applied nothing (fresh), and refuse the
 * link of a peer that says so while the member table holds it as a voter. Raft thread.
 */
void rr_srvfresh_tick(struct rr_server *srv);

/* What the retention pass would remove from the topic with this retention. Changes nothing. */
typedef struct rr_srvret_preview {
	uint32_t files;
	uint64_t bytes;
	uint64_t first_seq; /* the first sequence that stays, 0 when nothing goes */
} rr_srvret_preview_t;

rr_status_t rr_srvret_preview(const rr_server_group_t *g, const rr_topic_def_t *def,
                              uint64_t retention_ms, rr_srvret_preview_t *out);

/* Wake the Raft loop. Safe from any thread. */
void rr_server_wake(struct rr_server *srv);

/* Set up the lock for client requests. Call before the network starts. */
rr_status_t rr_server_clients_init(struct rr_server *srv);

/* The hooks that the network layer calls for each client request. */
void rr_server_clients_hooks(struct rr_server *srv, rr_net_client_hooks_t *out);

/* Raft thread, every tick: take queued client requests and answer the ones that are done. */
void rr_server_clients_pump(struct rr_server *srv);

/* Raft thread: answer every waiting request BUSY. Call before the network stops. */
void rr_server_clients_close(struct rr_server *srv);

/* Free the lock. Call after the network has stopped. */
void rr_server_clients_destroy(struct rr_server *srv);

#ifdef RR_TEST_HOOKS
/* Raft thread, at each tick: answer a waiting rr_server_test_probe. */
void rr_server_test_probe_answer(struct rr_server *srv);
#endif

#endif
