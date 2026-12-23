/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SERVER_H
#define RR_SERVER_H

#include <stdbool.h>
#include <stdint.h>

#include "ratchet/abi/ext.h"
#include "ratchet/config/config.h"
#include "ratchet/consensus/consensus.h"
#include "ratchet/core/status.h"
#include "ratchet/format/acl.h"
#include "ratchet/format/group_payload.h"
#include "ratchet/format/txn_payload.h"
#include "ratchet/net/client_frame.h"

/*
 * One node of one consensus group. The Raft thread owns the server: it calls rr_server_commit,
 * rr_server_tick and rr_server_run, and reads the state below. rr_server_stop is safe from any
 * thread. The flusher thread writes the transaction log (txn/flusher.h).
 */
typedef struct rr_server rr_server_t;

/*
 * Recover, then take part in the group. A single voting node is the leader when this returns. It
 * refuses to start with RR_ERR_CORRUPT when data is lost.
 */
rr_status_t rr_server_create(const rr_config_t *cfg, rr_server_t **out);

/* Ticks until rr_server_stop is called or a fatal error occurs. */
rr_status_t rr_server_run(rr_server_t *srv);
void rr_server_stop(rr_server_t *srv);

/*
 * Ask the Raft thread to read the config file again, apply the settings that can change at run
 * time and open the log file again. Safe from any thread. The work runs on the next tick, so the
 * result is only in the log. A file that does not read or validate changes nothing.
 */
void rr_server_request_reload(rr_server_t *srv);

/*
 * Give the server the place where the caller keeps its extension manager, so a reload can load the
 * extensions that the file lists but that are not loaded. *ext may be NULL: the first load makes
 * the manager. The caller unloads it after rr_server_destroy. Call it once, before rr_server_run.
 */
void rr_server_set_extensions(rr_server_t *srv, rr_ext_manager_t **ext);

/*
 * The extension state of this node: RR_SERVER_EXT_OK when every extension that a topic enables is
 * loaded, RR_SERVER_EXT_NOT_ELECTABLE when one without apply-path hooks is missing (the node cannot
 * become leader), RR_SERVER_EXT_STOPPED when one with apply-path hooks is missing. Any thread.
 */
#define RR_SERVER_EXT_OK 0
#define RR_SERVER_EXT_NOT_ELECTABLE 1
#define RR_SERVER_EXT_STOPPED 2
int rr_server_ext_health(const rr_server_t *srv);

/*
 * The health of a node as this node knows it: 1 and the state and reasons (RR_NET_HEALTH_STATE_*
 * and the reason bits of net/protocol.h) for this node and for a peer with a recent report, else 0.
 * A peer's report counts for 15 s. Safe from any thread.
 */
int rr_server_node_health(rr_server_t *srv, int32_t node, uint8_t *state, uint32_t *reasons);

/* True when a reload applies the setting at run time. For tests of the tables. */
int rr_server_reload_handles(const char *section, const char *name);

/* Saves a checkpoint, so the next start replays less. */
void rr_server_destroy(rr_server_t *srv);

/*
 * group_id, outside the rr_server_test_ functions, names a data group that is open on this node.
 * rr_server_is_leader, rr_server_term, rr_server_applied_index, rr_server_written_index,
 * rr_server_checkpoint_index, rr_server_log_floor, rr_server_snapshot_index and
 * rr_server_group_members also take 0, the cluster group. For another id a function returns
 * RR_ERR_NOT_FOUND, or 0 when it returns no status (rr_server_cursor_get gives generation 0 and
 * value 0), and a void function does nothing.
 */

/*
 * Stamp the commit time, encode the payload and propose it as a COMMIT entry. On RR_OK the entry
 * has *index and is queued. It is applied after it is durable and committed (see rr_server_tick).
 * RR_ERR_DENIED when this node is not the leader. RR_ERR_NOMEM when the flusher queue is full.
 * payload->commit_ts_us is ignored.
 */
rr_status_t rr_server_commit(rr_server_t *srv, uint32_t group_id, const rr_txn_payload_t *payload,
                             uint64_t *index);

/*
 * Like rr_server_commit, for messages that are already encoded: msgs is msg_count messages, each a
 * topic id (4) and one record, as in the payload of a COMMIT entry (format/txn_payload.h). The
 * caller has checked them. RR_ERR_INVALID when the entry would pass the entry maximum.
 */
rr_status_t rr_server_commit_encoded(rr_server_t *srv, uint32_t group_id, uint64_t producer_id,
                                     uint64_t txn_seq, uint32_t msg_count, const uint8_t *msgs,
                                     size_t msgs_len, uint64_t *index);

/*
 * Propose a PREPARE entry for messages that are already encoded, as for rr_server_commit_encoded.
 * The SHA-256 of the principal (RR_PRINCIPAL_HASH_BYTES) is stored with the entry: only that
 * principal or an admin may decide the transaction. The transaction id is the log index in *index.
 * The messages are written when a decision entry commits the transaction.
 */
rr_status_t rr_server_prepare_encoded(rr_server_t *srv, uint32_t group_id, const char *principal,
                                      uint64_t producer_id, uint64_t txn_seq, uint32_t msg_count,
                                      const uint8_t *msgs, size_t msgs_len, uint64_t *index);

/*
 * Propose a COMMIT (commit true) or ABORT decision for the prepared transaction whose PREPARE entry
 * is at prepare_index. The caller has checked that it is prepared and who may decide it. A decision
 * for a transaction that is no longer prepared is a no-op when it applies.
 */
rr_status_t rr_server_decide(rr_server_t *srv, uint32_t group_id, bool commit,
                             uint64_t prepare_index, uint64_t producer_id, uint64_t txn_seq,
                             uint64_t *index);

/* Run timers, commit and apply. After an error the node must stop. */
rr_status_t rr_server_tick(rr_server_t *srv);

/*
 * Membership changes, on the Raft thread, on the leader (RR_ERR_DENIED elsewhere). A node is added
 * without a vote, and promoted when rr_server_member_caught_up says it has the log. Removing this
 * node is refused. The change is replicated as a CONFIG entry. See consensus.h for the errors.
 */
rr_status_t rr_server_member_add(rr_server_t *srv, int32_t id, const char *host, uint16_t port,
                                 bool read_only);
rr_status_t rr_server_member_promote(rr_server_t *srv, int32_t id);
rr_status_t rr_server_member_remove(rr_server_t *srv, int32_t id);
int rr_server_member_caught_up(const rr_server_t *srv, int32_t id);

/*
 * True when the node leads a data group, by this node's view and the health reports; *group_id is
 * the first such group in id order. Raft thread.
 */
bool rr_server_member_leads_group(rr_server_t *srv, int32_t id, uint32_t *group_id);

/* The members of a group as of its applied index. Returns the count, at most max are copied. */
size_t rr_server_group_members(const rr_server_t *srv, uint32_t group_id,
                               rr_consensus_member_t *out, size_t max);

#ifdef RR_TEST_HOOKS
/*
 * Tests only: rr_server_destroy without the final checkpoints, so the next start replays the log
 * of each group from its last saved checkpoint, as after a crash.
 */
void rr_server_test_crash_close(rr_server_t *srv);
/*
 * Tests only: the next topic drop stops at step, and the group takes no checkpoint while a drop
 * waits at step 1 or 2: 1 before its folder is renamed, 2 after the rename and its fsync, 3 after
 * the checkpoint past the drop and before the delete, 4 after about half of the files are deleted.
 * 0 for none. Call it on the thread that ticks.
 */
void rr_server_test_drop_halt(rr_server_t *srv, uint32_t step);
/* Tests only: drop the consensus frames of one group, sent and received, on this node. */
void rr_server_test_cut_group(rr_server_t *srv, uint32_t group_id, bool cut);
/* Tests only: the next tick closes a data group of this node, then opens it again from its files.
 */
void rr_server_test_close_group(rr_server_t *srv, uint32_t group_id);
/* Tests only: this node neither opens nor unlist-deletes the data group while held. 0: none. */
void rr_server_test_hold_group(rr_server_t *srv, uint32_t group_id);
/* Tests only: the next consensus tick of a data group of this node fails with RR_ERR_IO. */
void rr_server_test_fail_group(rr_server_t *srv, uint32_t group_id);
/* Tests only: as rr_server_test_fail_group, with the status st. */
void rr_server_test_fail_group_status(rr_server_t *srv, uint32_t group_id, rr_status_t st);
/*
 * Tests only: the next log append of the group (0 = cluster) fails with st and writes nothing, as a
 * failed write. RR_ERR_NOSPACE, a full disk, stays until it is called with RR_OK. RR_ERR_NOT_FOUND
 * when the group is not open. Call it on the thread that ticks.
 */
rr_status_t rr_server_test_log_full(rr_server_t *srv, uint32_t group_id, rr_status_t st);
/* Tests only: a group start reads its applied entry with this status. RR_OK: a real read. */
void rr_server_test_applied_read_fail(rr_server_t *srv, rr_status_t st);
/* Tests only: propose an entry of any kind in a group (0 = cluster). The payload is not checked. */
rr_status_t rr_server_test_propose(rr_server_t *srv, uint32_t group_id, uint8_t kind,
                                   const uint8_t *payload, size_t len, uint64_t *index);

/* Tests only, every server of the process: no cluster leader proposes FOUNDING_LIST while held. */
void rr_server_test_hold_founding(bool hold);

/* Tests only: the cluster group applies no entry above index. 0 lifts it. The ticking thread. */
void rr_server_test_cluster_apply_stop(rr_server_t *srv, uint64_t index);

/*
 * Tests only: each snapshot install of the cluster group fails with st before it closes the old
 * log. RR_OK lifts it. The ticking thread.
 */
void rr_server_test_install_fail(rr_server_t *srv, rr_status_t st);

/* Tests only: while held, the index thread starts no new job of a sealed file. Any thread. */
void rr_server_test_index_hold(rr_server_t *srv, bool hold);
/* Tests only: the next jobs of the index thread fail as a write failure. Any thread. */
void rr_server_test_index_fail(rr_server_t *srv, uint32_t jobs);

/*
 * Tests only: while held, a tick writes no queued run of the writers (manual mode); a drain that a
 * drop, a shutdown or a waiting checkpoint makes still writes. Any thread.
 */
void rr_server_test_writer_hold(rr_server_t *srv, bool hold);

/*
 * Tests only: the store of each data group opened from now on has a ring of entries slots (a
 * power of two, 2 or more), so a few entries decided in one tick skip it; 0 is the default size.
 * Before rr_server_start, or on the server's thread.
 */
void rr_server_test_store_ring(rr_server_t *srv, uint32_t entries);

/*
 * Tests only: the consensus of each group started from now on has a pin budget of bytes
 * (rr_consensus_config_t.pin_bytes); 0 is the default. Before rr_server_start, or on the server's
 * thread.
 */
void rr_server_test_pin_bytes(rr_server_t *srv, uint64_t bytes);

/*
 * Tests only: rr_server_create for a node whose groups, opened at the start or later, run their
 * store and writers on threads when real_threads is set, as production does, not on the tick.
 */
rr_status_t rr_server_test_create(const rr_config_t *cfg, bool real_threads, rr_server_t **out);

/*
 * Tests only: the next runs of the writers of every group of this node fail with st before they
 * write; with writer_threads 0, the runs written inline. Any thread.
 */
void rr_server_test_writer_fail(rr_server_t *srv, uint32_t runs, rr_status_t st);

/*
 * Tests only: the next adds table additions of the writers of every group of this node fail with
 * st before they change the table; with writer_threads 0 there are none. Any thread.
 */
void rr_server_test_table_fail(rr_server_t *srv, uint32_t adds, rr_status_t st);

/* Tests only: the save time of a checkpoint round in one tick. 0 saves one group a tick. */
void rr_server_test_checkpoint_budget(rr_server_t *srv, uint64_t us);

/* Tests only: the flusher waits ms before it reports a finished log compaction. 0 for no wait. */
void rr_server_test_compact_delay(rr_server_t *srv, uint32_t ms);

/* Tests only: called with a topic folder once it is made, before its partitions open. */
typedef void (*rr_server_test_topic_gap_fn)(void *ctx, const char *topic_dir);
/* Set it only from the thread that ticks the server. NULL: none. */
void rr_server_test_topic_open_gap(rr_server_t *srv, rr_server_test_topic_gap_fn fn, void *ctx);

typedef struct rr_server_test_group {
	bool leader;
	uint64_t term;
	uint64_t applied;
	uint64_t commit;
	uint64_t synced;           /* the last entry in this node's synced log */
	uint64_t checkpoint_index; /* the applied index of the saved checkpoint */
	size_t topics;
	size_t member_count;
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX];
	/* The group's row in this node's cluster table. changed 0: no row. */
	uint64_t row_changed;
	rr_group_place_t row;
	/* This node's cluster apply: its FOUNDING_LIST index (0 before it) and its member list. */
	uint64_t founded;
	rr_group_members_t cluster_members;
	/* The highest value in the group's replicated cursor table: it is in the synced log. */
	uint64_t cursor_max;
	/* The join floor of the group on this node, as in its vote.mta. UINT64_MAX: not known yet. */
	uint64_t join_floor;
} rr_server_test_group_t;

/*
 * Tests only: the state of one group on this node. RR_ERR_NOT_FOUND when it is not open. Call it on
 * the thread that ticks the server; other threads use rr_server_test_probe.
 */
rr_status_t rr_server_test_group(rr_server_t *srv, uint32_t group_id, rr_server_test_group_t *out);

/*
 * Tests only: rr_server_test_group answered by the thread that runs rr_server_run, at its next
 * tick. Group 0 is the cluster group. RR_ERR_TIMEOUT when no tick took the request in time. One
 * caller at a time per server; never from the thread that ticks it.
 */
rr_status_t rr_server_test_probe(rr_server_t *srv, uint32_t group_id, rr_server_test_group_t *out,
                                 uint32_t timeout_ms);

/*
 * Tests only: true when this node leads the cluster group and has applied an entry of its term, so
 * an admin request gets no BUSY for a new leader. Call it on the thread that ticks the server.
 */
bool rr_server_test_admin_ready(const rr_server_t *srv);

/* Tests only: sets [consume] owner_timeout with no range check. Call it on the ticking thread. */
void rr_server_test_owner_timeout(rr_server_t *srv, uint64_t ms);

/* Tests only: resend an unchanged NODE_HEALTH after us microseconds. 0 restores the default. */
void rr_server_test_health_period(rr_server_t *srv, uint64_t us);

/*
 * Tests only: take a NODE_HEALTH body with that group id in its header, as if node from sent it.
 * Returns what the node frame router returns.
 */
rr_status_t rr_server_test_health_frame(rr_server_t *srv, uint32_t group_id, int32_t from,
                                        const uint8_t *body, size_t len);

typedef struct rr_server_test_report {
	uint64_t age_us;
	size_t stored;  /* peer reports this node keeps */
	size_t led_cap; /* led groups its buffer has room for */
	rr_net_node_health_t health;
	rr_net_node_led_t led[RR_NET_MAX_GROUPS_MAX];
} rr_server_test_report_t;

/* Tests only: the last report of a peer. RR_ERR_NOT_FOUND when none is kept. stored is always set.
 */
rr_status_t rr_server_test_peer_report(rr_server_t *srv, int32_t node,
                                       rr_server_test_report_t *out);

/*
 * Tests only, every server of the process: on stops the servers' own timers (leases, retries,
 * intervals, request deadlines, Raft elections) at the current time; off lets them follow the
 * monotonic clock again, from the held time on. Files, sockets and the flusher stay on real time.
 * One thread holds, advances and releases.
 */
void rr_server_test_clock_hold(bool on);

/* Tests only: move the held timers forward by us microseconds. No effect while not held. */
void rr_server_test_clock_advance(uint64_t us);

/* Tests only: the time the servers' timers read, in microseconds. Safe from any thread. */
rr_status_t rr_server_test_clock_us(uint64_t *us);
#endif

/* Encryption of a new topic. The default is [topic_defaults] encryption. */
#define RR_SERVER_TOPIC_ENC_DEFAULT 0
#define RR_SERVER_TOPIC_ENC_ON 1
#define RR_SERVER_TOPIC_ENC_OFF 2

#define RR_SERVER_RETENTION_FOREVER UINT64_MAX

/* The most extensions a topic can have. */
#define RR_SERVER_TOPIC_EXTS_MAX 8

typedef struct rr_server_topic_spec {
	const char *name; /* rr_topic_name_valid */
	/* Zero takes the value from [topic_defaults]. */
	uint32_t partition_count;
	uint64_t segment_bytes;
	uint64_t max_message_bytes;
	/* Zero takes [topic_defaults] retention. RR_SERVER_RETENTION_FOREVER keeps for ever. */
	uint64_t retention_ms;
	uint8_t encryption; /* RR_SERVER_TOPIC_ENC_* */
	/* Extensions the topic starts with. The create fails if one is not loaded on a member. */
	const char *extensions[RR_SERVER_TOPIC_EXTS_MAX];
	size_t extension_count;
	bool force;        /* skip the refusal when a member lacks an extension or is not known */
	const char *group; /* the data group, NULL for the default one */
	bool create_group; /* make the group with the topic. RR_ERR_EXISTS when it exists */
} rr_server_topic_spec_t;

/*
 * Create a topic, on the Raft thread, on the leader of the cluster group. The leader picks the next
 * topic id and proposes a TOPIC_CREATE entry. The data group then follows with a TOPIC_ATTACH
 * entry: every node opens the topic when it applies that. RR_ERR_DENIED on a node that is not the
 * leader. RR_ERR_INVALID for a bad name or setting, or encryption on a server with no key.
 * RR_ERR_EXISTS when the name is in use. RR_ERR_NOT_FOUND for an unknown group, RR_ERR_LIMIT when
 * the cluster has max_groups data groups. RR_ERR_EXT_MISSING when an extension of the spec is not
 * loaded on this node, or on a member that lacks it or is not known (unless spec->force): nothing
 * is created. RR_ERR_TIMEOUT while an earlier create of this node is not applied, or when a member
 * is not known yet in the first 3 seconds after this node became leader: try again. RR_ERR_NOMEM
 * when the flusher queue is full.
 *
 * On RR_OK, *topic_id is the id and *index the cluster log index of the entry. The topic exists on
 * a node once rr_server_topic_settled says so. If a create from another leader took the id or name
 * first, the entry is ignored on every node with a warning: look for the name with
 * rr_server_topic_find.
 */
rr_status_t rr_server_topic_create(rr_server_t *srv, const rr_server_topic_spec_t *spec,
                                   uint32_t *topic_id, uint64_t *index);

/*
 * True when this node has applied the cluster entry at index (from a create, an alter, an extension
 * change or a drop), and its data group has followed what the topic table now says about the topic.
 * Raft thread.
 */
bool rr_server_topic_settled(const rr_server_t *srv, uint64_t index, uint32_t topic_id);

/*
 * What a drop of the topic would remove, as of now. Nothing changes. Counts are a snapshot: a
 * client or a node can change them before the drop is proposed, so the apply step checks again.
 *
 * messages is the number of messages that are left. bytes is the size of the segment files on this
 * node. acl_rules counts the rules whose topic pattern is exactly the name (a prefix rule stays).
 * subscriptions counts the active roles of the whole group (replicated leases), cursors the saved
 * subscription cursors. staged_txns is the number of open transactions on this node with a staged
 * message for the topic: a drop rolls them back. prepared_txns is the number of prepared
 * transactions with a message for the topic: a drop aborts them.
 */
typedef struct rr_server_drop_impact {
	uint32_t topic_id;
	uint32_t partitions;
	uint64_t messages;
	uint64_t bytes;
	uint32_t acl_rules;
	uint32_t subscriptions;
	uint32_t cursors;
	uint32_t staged_txns;
	uint32_t prepared_txns;
	char group[RR_TOPIC_NAME_MAX]; /* the group that the drop deletes, "" when it stays */
	uint64_t group_bytes;          /* all files of that group on this node */
	bool not_hosted;               /* this node does not run the group: only the table is read */
} rr_server_drop_impact_t;

/*
 * Raft thread, on the leader of the data group or the cluster group. staged_txns is right only on
 * the data leader. On a node that does not run the topic's group, only the topic id, partitions,
 * ACL rules and the group name are filled, and not_hosted is set. RR_ERR_DENIED on any other node,
 * RR_ERR_INVALID for a bad name, RR_ERR_NOT_FOUND for an unknown topic, RR_ERR_TIMEOUT while the
 * topic is being dropped or attached. The caller checks the right to drop before it calls this.
 */
rr_status_t rr_server_topic_drop_impact(rr_server_t *srv, const char *name,
                                        rr_server_drop_impact_t *out);

/*
 * Delete a topic with its data, on the Raft thread, on the leader of the cluster group. Proposes a
 * TOPIC_DROP entry, and the data group follows with a TOPIC_DETACH entry.
 * RR_ERR_DENIED on a node that is not the leader, RR_ERR_INVALID for a bad name, RR_ERR_NOT_FOUND
 * for an unknown topic, RR_ERR_TIMEOUT while an earlier drop of this node is not applied, and
 * RR_ERR_NOMEM when the flusher queue is full. On RR_OK, *index is the log index of the entry.
 *
 * When the data leader proposes the detach it rolls back the open transactions of the topic, and
 * the topic takes no new message. When a node applies the detach it ends the subscriptions of the
 * topic with a TOPIC_DELETED error, aborts the prepared transactions that name the topic, removes
 * its cursor, lease and exact-name ACL rows, saves the checkpoint and deletes the files. The id is
 * never used again. The caller checks the right to drop, and what the drop will cost, before it
 * calls this.
 */
rr_status_t rr_server_topic_drop(rr_server_t *srv, const char *name, uint64_t *index);

/* Bits of the field mask of an alter. The same values as RR_ALTER_* in format/alter_payload.h. */
#define RR_SERVER_ALTER_RETENTION 1u
#define RR_SERVER_ALTER_MAX_MESSAGE 2u
#define RR_SERVER_ALTER_SEGMENT 4u

/*
 * A change of topic settings. Only the fields with their mask bit are read. A retention of 0 with
 * its bit keeps for ever. expected_version is the settings version that the caller read (at least
 * 1): the change fails if the topic has another one. confirm_reduction says that the caller has
 * accepted the reductions that the change makes (see rr_server_alter_impact_t).
 */
typedef struct rr_server_alter_spec {
	const char *name;
	uint32_t mask;
	uint32_t expected_version;
	uint64_t retention_ms;
	uint32_t max_message_bytes;
	uint64_t segment_bytes;
	bool confirm_reduction;
} rr_server_alter_spec_t;

/*
 * What an alter would do, as of now. Nothing changes. changed has the fields whose value differs.
 * reductions has the changed fields that take something away: a shorter retention (a finite value
 * after for ever counts), a lower largest message, a smaller segment size.
 *
 * When the retention is cut, detach_files, detach_bytes and detach_messages are what the next
 * retention pass would remove with the new value, as seen by this node now. The numbers are a
 * snapshot. A subscription behind the new cut will fail with CURSOR_BEHIND_RETENTION until a
 * SUBSCRIBE with the start EARLIEST or LATEST moves it: that is not counted here.
 */
typedef struct rr_server_alter_impact {
	uint32_t topic_id;
	uint32_t settings_version;
	uint32_t changed;
	uint32_t reductions;
	uint64_t old_retention_ms;
	uint64_t new_retention_ms;
	uint32_t old_max_message_bytes;
	uint32_t new_max_message_bytes;
	uint64_t old_segment_bytes;
	uint64_t new_segment_bytes;
	uint32_t detach_files;
	uint64_t detach_bytes;
	uint64_t detach_messages;
	bool not_hosted; /* this node does not run the group: the detach counts are 0, not read */
} rr_server_alter_impact_t;

/*
 * Raft thread, on the leader of the topic's data group or of the cluster group: the retention
 * preview is right only on the data leader. RR_ERR_DENIED on any other node, RR_ERR_INVALID for a
 * bad name, mask or value, RR_ERR_NOT_FOUND for an unknown topic, RR_ERR_CONFLICT when the topic
 * has another settings version, RR_ERR_TIMEOUT while a drop or an alter of this topic is proposed
 * and not applied. The caller checks the right to alter before it calls this.
 */
rr_status_t rr_server_topic_alter_impact(rr_server_t *srv, const rr_server_alter_spec_t *spec,
                                         rr_server_alter_impact_t *out);

/*
 * Change the settings of a topic, on the Raft thread, on the leader of the cluster group. Proposes
 * a TOPIC_ALTER entry. The errors of rr_server_topic_alter_impact apply, plus RR_ERR_CONFIRM when
 * the change reduces something and spec->confirm_reduction is false, and RR_ERR_NOMEM when the
 * flusher queue is full. A change that alters nothing proposes nothing and returns RR_OK with
 * *index 0. On RR_OK with a change, *index is the log index of the entry. Every node applies it at
 * its own time. The entry is ignored on every node with a warning if the settings version moved
 * before it was applied.
 *
 * Retention is read by the next retention pass, a new segment size at the next roll of each
 * partition. Stored messages and files are never rewritten.
 */
rr_status_t rr_server_topic_alter(rr_server_t *srv, const rr_server_alter_spec_t *spec,
                                  uint64_t *index);

/*
 * Change the extensions of a topic: add the names of enable, remove the names of disable. Names
 * already in the set stay with their data. Same rules as rr_server_topic_alter, with the extension
 * version in place of the settings version.
 */
typedef struct rr_server_ext_spec {
	const char *name; /* the topic */
	uint32_t expected_version;
	const char *enable[RR_SERVER_TOPIC_EXTS_MAX];
	size_t enable_count;
	const char *disable[RR_SERVER_TOPIC_EXTS_MAX];
	size_t disable_count;
	bool force; /* skip the refusal when a member lacks an extension or is not known */
} rr_server_ext_spec_t;

/* What the change would do, as of now. count is the size of the set after the change. */
typedef struct rr_server_ext_impact {
	uint32_t topic_id;
	uint32_t ext_version;
	uint32_t added;
	uint32_t removed;
	uint32_t count;
} rr_server_ext_impact_t;

/*
 * What the cluster leader knows about an extension on a node (a node id): 1 loaded, 0 not loaded,
 * -1 not known (no report in the last 3 seconds, or this node does not lead the cluster group).
 * Any thread.
 */
int rr_server_ext_node_state(rr_server_t *srv, int32_t node, const char *name);

/* Answers like rr_server_ext_node_state: 1 loaded, 0 not loaded, -1 not known. */
typedef int (*rr_server_ext_state_fn)(void *ctx, int32_t node, const char *name);

/* A node and name not loaded: one that lacks a name comes before one not known. state 0 or -1. */
typedef struct rr_server_ext_gap {
	int32_t node;
	const char *name;
	int state;
} rr_server_ext_gap_t;

/*
 * Decide an enable: every name must be loaded on every node. Returns RR_ERR_EXT_MISSING when one is
 * not, unless force is set. gap is filled with the miss, forced or not, and may be NULL: the first
 * node that lacks a name, else the first that is not known.
 */
rr_status_t rr_server_ext_precheck(const int32_t *nodes, size_t node_count,
                                   const char *const *names, size_t name_count, bool force,
                                   rr_server_ext_state_fn state, void *ctx,
                                   rr_server_ext_gap_t *gap);

/*
 * Raft thread, on the leader of the cluster group. RR_ERR_DENIED on another node, RR_ERR_INVALID
 * for a bad name or a name in both lists, RR_ERR_NOT_FOUND for an unknown topic or a disable of an
 * extension that is not enabled, RR_ERR_CONFLICT when the topic has another extension version,
 * RR_ERR_LIMIT when the set would pass RR_SERVER_TOPIC_EXTS_MAX, RR_ERR_EXT_MISSING when an enable
 * names an extension that is not loaded on this node, or on a member that lacks it or is not known
 * (unless spec->force), RR_ERR_TIMEOUT while a drop or an extension change of this topic is
 * proposed and not applied, or when a member is not known yet in the first 3 seconds after this
 * node became leader (unless spec->force). The caller checks the right to alter first.
 */
rr_status_t rr_server_topic_ext_impact(rr_server_t *srv, const rr_server_ext_spec_t *spec,
                                       rr_server_ext_impact_t *out);

/*
 * Change the extensions of a topic, on the Raft thread, on the leader of the cluster group.
 * Proposes a TOPIC_EXT entry there. A node has the change when rr_server_topic_settled says so. The
 * errors of rr_server_topic_ext_impact apply, plus RR_ERR_NOMEM when the flusher queue is full. A
 * change that alters nothing proposes nothing and returns RR_OK with *index 0. The entry is ignored
 * on every node with a warning if the extension version moved before it was applied.
 */
rr_status_t rr_server_topic_ext(rr_server_t *srv, const rr_server_ext_spec_t *spec,
                                uint64_t *index);

/*
 * A replicated file of an extension (scope global). write replaces the whole file, remove deletes
 * it. expected_version is the version that the caller read: 0 for a file that must not exist.
 */
typedef struct rr_server_extfile_spec {
	const char *ext;  /* the extension name, a-z, 0-9 and _ */
	const char *name; /* the file name, 1 to 64 characters of a-z, 0-9, _, - and . */
	uint32_t expected_version;
	const uint8_t *data; /* NULL when len is 0 */
	size_t len;          /* at most 4 MB, 0 for a remove */
	bool remove;
} rr_server_extfile_spec_t;

/*
 * Change one replicated file, on the Raft thread, on the leader of the cluster group, which keeps
 * these files. Proposes an EXT_FILE entry. On RR_OK the entry is *index: wait until it is applied,
 * then read the file. RR_ERR_DENIED on a node that is not the leader, RR_ERR_INVALID for a bad
 * name, RR_ERR_LIMIT above 4 MB, RR_ERR_CONFLICT when the file version on this node is not
 * expected_version, RR_ERR_TIMEOUT while an earlier file change of this node is not applied,
 * RR_ERR_NOMEM for a full queue. Every node applies the entry in log order and ignores it with a
 * warning when its file has another version. A new file has version 1, each write adds 1, and a
 * remove leaves a marker with the next version, so the version of a name only goes up.
 */
rr_status_t rr_server_ext_file_propose(rr_server_t *srv, const rr_server_extfile_spec_t *spec,
                                       uint64_t *index);

/*
 * Read the copy of a replicated file that this node has applied. *data is a new buffer that the
 * caller frees with rr_free (NULL when *len is 0). RR_ERR_NOT_FOUND when there is no such file.
 */
rr_status_t rr_server_ext_file_get(const rr_server_t *srv, const char *ext, const char *name,
                                   uint32_t *version, uint8_t **data, size_t *len);

/* RR_OK and *topic_id when the applied state has a topic with this name, else RR_ERR_NOT_FOUND. */
rr_status_t rr_server_topic_find(const rr_server_t *srv, const char *name, uint32_t *topic_id);

/*
 * Change the ACL table with a batch of rows, all or nothing, on the Raft thread, on the leader of
 * the cluster group. Proposes an ACL entry there. The change takes effect on a node when that node
 * applies the entry. RR_ERR_DENIED on a node that is not the leader. RR_ERR_CONFLICT when
 * expected_version is not the version of the applied table, RR_ERR_NOT_FOUND for a REMOVE or
 * REMOVE_PRINCIPAL that finds nothing, RR_ERR_LIMIT for a full table, RR_ERR_INVALID for a bad
 * batch. RR_ERR_TIMEOUT while an earlier change of this node is not applied, or while a new leader
 * catches up: try again. RR_ERR_NOMEM when the flusher queue is full. On RR_OK, *index is the log
 * index of the entry, or 0 when the batch changes nothing and no entry was proposed.
 */
rr_status_t rr_server_acl_change(rr_server_t *srv, const rr_acl_change_t *c, uint64_t *index);

/* The version of the applied ACL table. */
uint64_t rr_server_acl_version(const rr_server_t *srv);

/*
 * True when the principal may do the action on the topic, by the rules that this node has applied:
 * a change can reach the data leader after ACL_OK. Deny by default. The bootstrap
 * admin_principal may do the admin action while no rule gives full admin.
 */
int rr_server_authorize(const rr_server_t *srv, const char *principal, const char *topic,
                        uint8_t action);

/*
 * True when the principal holds at least one of publish, consume or admin on the topic. Same rules
 * as rr_server_authorize, and it does not log when the bootstrap admin_principal is used.
 */
int rr_server_topic_visible(const rr_server_t *srv, const char *principal, const char *topic);

/*
 * Consumer cursors. On the Raft thread, on any node. A node keeps
 * the latest cursor of its consumers locally. Every ack_flush_interval it sends the ones that are
 * ahead of the replicated cursor to the leader, which writes them to the log in one CURSOR entry.
 * The caller has checked that the principal may consume the topic.
 *
 * rr_server_cursor_ack records that the subscription (topic id and name) has processed every
 * message up to the topic sequence value in the given generation. RR_ERR_NOT_FOUND for an unknown
 * topic, RR_ERR_INVALID for a bad name or a value that was never assigned, RR_ERR_CONFLICT when the
 * generation is older than the one the node holds (a stale ack: nothing changes), RR_ERR_LIMIT when
 * the node holds the most cursors it may.
 */
rr_status_t rr_server_cursor_ack(rr_server_t *srv, uint32_t group_id, uint32_t topic_id,
                                 const char *name, uint32_t generation, uint64_t value);

/*
 * Move the cursor to value with a SET entry for generation expected_generation + 1. The leader
 * proposes it, a follower sends it to the leader. The apply step drops it when the replicated
 * generation is no longer expected_generation, and nothing tells the caller. RR_ERR_INVALID for a
 * bad name, RR_ERR_DENIED for a follower with no leader.
 */
rr_status_t rr_server_cursor_seek(rr_server_t *srv, uint32_t group_id, uint32_t topic_id,
                                  const char *name, uint32_t expected_generation, uint64_t value);

/*
 * Read a cursor. With replicated_only the answer is the applied table, otherwise it is the more
 * advanced of the local and the replicated cursor, which is where delivery starts. A subscription
 * with no cursor has generation 0 and value 0.
 */
void rr_server_cursor_get(const rr_server_t *srv, uint32_t group_id, uint32_t topic_id,
                          const char *name, int replicated_only, uint32_t *generation,
                          uint64_t *value);

/*
 * The active role of a subscription. On the Raft thread, on any node.
 * rr_server_lease_request says that the connection with this session (not 0) of this node wants the
 * active role of the subscription. The leader keeps the requests in order of arrival and gives the
 * role to the oldest one when it is free, with a LEASE entry that also bumps the generation. The
 * node tells the leader again at each refresh, so a lost frame or a leader change heals.
 * rr_server_lease_release gives the role up, or leaves the queue: the cursor flush of the
 * subscription goes first and the next owner starts after the last ack. RR_ERR_NOT_FOUND for an
 * unknown topic, or a release of a request that is not there, RR_ERR_INVALID for a bad name or a
 * session of 0, RR_ERR_LIMIT when a list is full.
 */
rr_status_t rr_server_lease_request(rr_server_t *srv, uint32_t group_id, uint32_t topic_id,
                                    const char *name, uint64_t session);
rr_status_t rr_server_lease_release(rr_server_t *srv, uint32_t group_id, uint32_t topic_id,
                                    const char *name, uint64_t session);

/* The owner in the applied table: returns 1 and fills node and session, or 0 for no owner. */
int rr_server_lease_owner(const rr_server_t *srv, uint32_t group_id, uint32_t topic_id,
                          const char *name, uint32_t *node, uint64_t *session);

/* On a leader, the number of consumers that it holds in memory, owners included. 0 elsewhere. */
size_t rr_server_lease_standbys(const rr_server_t *srv, uint32_t group_id);

/* 1 while this node delivers for no subscription because of owner_timeout, else 0. */
int rr_server_lease_fenced(const rr_server_t *srv, uint32_t group_id);

int rr_server_is_leader(const rr_server_t *srv, uint32_t group_id);

/*
 * True after a FOUND_COMMIT saved the member list: rr_server_run returns shortly after, and the
 * caller destroys the server and creates it again, which starts it as a member.
 */
bool rr_server_founded(const rr_server_t *srv);
uint64_t rr_server_term(const rr_server_t *srv, uint32_t group_id);
uint64_t rr_server_applied_index(const rr_server_t *srv, uint32_t group_id);

/*
 * The last log index whose messages are in the topic segment files: at or below the applied index,
 * which it reaches once the store thread and the writers of the group have caught up. Raft thread.
 */
uint64_t rr_server_written_index(const rr_server_t *srv, uint32_t group_id);

/* The applied index of the last saved checkpoint. Old log files below it may be deleted. */
uint64_t rr_server_checkpoint_index(const rr_server_t *srv, uint32_t group_id);

/*
 * The first log index still on disk as consensus knows it, and the index of the checkpoint that a
 * snapshot would carry. Raft thread only.
 */
uint64_t rr_server_log_floor(const rr_server_t *srv, uint32_t group_id);

/* The id of this node: a hash of its address, or 1 for a node with no network. For tests. */
int32_t rr_server_node_id(const rr_server_t *srv);
uint64_t rr_server_snapshot_index(const rr_server_t *srv, uint32_t group_id);

/*
 * Replace the state of this node by the verified staging folder of a snapshot at index and term
 * (see snapshot_recv.h). staging holds meta.mta and extensions/. The topic folders are not in it:
 * they must be in <data_dir>/<group_id>/RR_SNAPSHOT_TOPICS_STAGING (snapshot_install.h), and a
 * missing folder there is RR_ERR_CORRUPT. Raft thread only, and only on a node that holds no state.
 * It stops the flusher, closes the log, the segments and the apply step, installs the files (see
 * snapshot_install.h), opens everything again at index, and restarts the flusher. members gets
 * the group of the checkpoint (at most max, *count of them). After an error other than
 * RR_ERR_INVALID the old state is gone and the node cannot run: stop it.
 */
rr_status_t rr_server_snapshot_install(rr_server_t *srv, uint32_t group_id, const char *staging,
                                       uint64_t index, uint64_t term,
                                       rr_consensus_member_t *members, size_t max, size_t *count);

/*
 * What the consensus ops of a group do on a node that takes a snapshot. Raft thread only. store:
 * take one chunk of the stream. At offset 0 it opens the receiver, and refuses with RR_ERR_CONFLICT
 * when the node holds data (log it once per 30 s: wipe the node and join again). Any error drops
 * what was received. load: after the last chunk, check the stream against its checkpoint, install
 * it with rr_server_snapshot_install and return RR_ERR_IO when the node changed and failed (it must
 * stop); any other error changed nothing. clear: drop the receiver.
 */
rr_status_t rr_server_snapshot_store(rr_server_t *srv, uint32_t group_id, uint64_t index,
                                     uint64_t offset, const uint8_t *data, size_t len, bool last);
void rr_server_snapshot_clear(rr_server_t *srv, uint32_t group_id);
rr_status_t rr_server_snapshot_load(rr_server_t *srv, uint32_t group_id, uint64_t index,
                                    uint64_t term, rr_consensus_member_t *members, size_t max,
                                    size_t *count);

#endif
