/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CONSENSUS_H
#define RR_CONSENSUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/status.h"

/*
 * Wrapper over the vendored consensus library. Only this module includes raft.h.
 *
 * One owner thread calls every function below except those marked safe. The library is not thread
 * safe. The owner thread is the Raft thread. It never writes the log: the writer thread does
 * (txn/flusher.h), and the owner learns how far the writer got through the ops.
 *
 * v1 stage 1: one voting node. There is no network and no membership change yet.
 */
typedef struct rr_consensus rr_consensus_t;

/* One log entry. kind is an rr_txlog_kind_t (format/txlog_entry.h). NOOP has an empty payload. */
typedef struct rr_consensus_entry {
	uint64_t index;
	uint64_t term;
	uint8_t kind;
	const uint8_t *payload;
	uint32_t payload_len;
} rr_consensus_entry_t;

typedef enum rr_consensus_msg_type {
	RR_CONSENSUS_VOTE_REQ = 1,
	RR_CONSENSUS_VOTE_RESP = 2,
	RR_CONSENSUS_APPEND_REQ = 3,
	RR_CONSENSUS_APPEND_RESP = 4,
	RR_CONSENSUS_SNAPSHOT_REQ = 5,
	RR_CONSENSUS_SNAPSHOT_RESP = 6,
	RR_CONSENSUS_TIMEOUT_NOW = 7
} rr_consensus_msg_type_t;

/* The most bytes of a snapshot in one SNAPSHOT_REQ. One buffer of this size is made on first use.
 */
#define RR_CONSENSUS_SNAPSHOT_CHUNK_MAX (1024u * 1024u)

/*
 * A message between two nodes. Which fields count depends on the type:
 *   VOTE_REQ:    term, prevote, candidate_id, last_log_idx, last_log_term
 *   VOTE_RESP:   term, prevote, request_term, vote_granted
 *   APPEND_REQ:  term, leader_id, msg_id, prev_log_idx, prev_log_term, leader_commit, entries
 *   APPEND_RESP: term, msg_id, success, current_idx
 *   SNAPSHOT_REQ:  term, leader_id, msg_id, snapshot_index, snapshot_term, chunk_offset, chunk,
 *                  chunk_len, last_chunk
 *   SNAPSHOT_RESP: term, msg_id, snapshot_index, chunk_offset, success, last_chunk
 *   TIMEOUT_NOW: term, leader_id
 * The network layer encodes these fields. It is not defined here.
 */
typedef struct rr_consensus_msg {
	uint8_t type;
	uint64_t term;
	uint8_t prevote;
	int32_t candidate_id;
	int32_t leader_id;
	uint64_t last_log_idx;
	uint64_t last_log_term;
	uint64_t request_term;
	uint8_t vote_granted;
	uint64_t msg_id;
	uint64_t prev_log_idx;
	uint64_t prev_log_term;
	uint64_t leader_commit;
	/* Entry i has index prev_log_idx + 1 + i. The index field of an entry is not used. */
	const rr_consensus_entry_t *entries;
	uint32_t entry_count;
	uint8_t success;
	uint64_t current_idx;
	uint64_t snapshot_index;
	uint64_t snapshot_term;
	uint64_t chunk_offset; /* SNAPSHOT_RESP: the offset that the follower expects next */
	const uint8_t *chunk;  /* valid until the send op returns */
	uint32_t chunk_len;
	uint8_t last_chunk;
} rr_consensus_msg_t;

/* Receives one entry that was read from the log. */
typedef rr_status_t (*rr_consensus_read_fn)(void *ctx, const rr_consensus_entry_t *e);

#define RR_CONSENSUS_MEMBERS_MAX 16u
#define RR_CONSENSUS_PEERS_MAX (RR_CONSENSUS_MEMBERS_MAX - 1u)

/* The most unanswered AppendEntries per peer that max_inflight can ask for. */
#define RR_CONSENSUS_INFLIGHT_MAX 1024u

/* A node of the group. This node has no address (port 0): it is not dialed by itself. */
typedef struct rr_consensus_member {
	int32_t id;
	uint8_t voting;    /* 0 for a non-voting member */
	uint8_t read_only; /* 1: stays non-voting until a promote. Never set with voting */
	uint16_t port;
	char host[RR_NODE_HOST_MAX + 1];
} rr_consensus_member_t;

typedef struct rr_consensus_ops {
	/*
	 * Queue the entry for the log writer. Must not block. The bytes stay valid until synced_index
	 * has passed e->index. Entries arrive in index order with no gap. RR_ERR_NOSPACE: not taken
	 * now, the disk is full; the entry and every later one are given again from the next tick, in
	 * order, until one is taken. Any other failure stops the node.
	 */
	rr_status_t (*write)(void *ctx, const rr_consensus_entry_t *e);
	/* Block until every entry up to index is durable. Used when a node becomes leader. */
	rr_status_t (*wait_synced)(void *ctx, uint64_t index);
	/* The last durable index. May be called often. */
	uint64_t (*synced_index)(void *ctx);
	/*
	 * Apply a committed entry. Entries arrive in index order. A failure stops the node. may_keep
	 * false: the kept entries are at the budget (pin_bytes), the apply should not read the bytes
	 * of this one after it returns. *kept true: it still reads them: the entry stays in memory
	 * until written_index passes it, whatever may_keep said. Without written_index nothing is kept.
	 */
	rr_status_t (*apply)(void *ctx, const rr_consensus_entry_t *e, bool may_keep, bool *kept);
	/* Make the term and the vote durable before it returns. vote is a node id, or -1 for none. */
	rr_status_t (*persist)(void *ctx, uint64_t term, int32_t vote);
	/* A monotonic clock in microseconds. */
	uint64_t (*monotonic_us)(void *ctx);

	/* The three below are needed only when the node has peers. */
	/*
	 * Remove every entry from from_index on from the log and return when that is durable. It
	 * blocks. A follower calls it when the leader's log differs from its own.
	 */
	rr_status_t (*truncate)(void *ctx, uint64_t from_index);
	/*
	 * Read entries that are no longer in memory, from first on, in index order. Call visit once
	 * for each entry, on the calling thread, before the call returns. An entry is valid only
	 * inside visit. Stop at the end of the log, after max_entries entries, or before the entry
	 * that would take the payload bytes past max_bytes. The first entry is always read. A visit
	 * that fails stops the read and its status is returned. It may block. A leader calls it for
	 * a follower that fell behind. RR_ERR_NOT_FOUND when first is outside the log.
	 */
	rr_status_t (*read)(void *ctx, uint64_t first, uint32_t max_entries, uint32_t max_bytes,
	                    rr_consensus_read_fn visit, void *visit_ctx);
	/*
	 * Send a message to a peer. Everything the message points to is valid only during the call.
	 * A peer that is down is not an error: return RR_OK and drop the message. An error stops the
	 * node.
	 */
	rr_status_t (*send)(void *ctx, int32_t to, const rr_consensus_msg_t *msg);
	/*
	 * Optional. A node was added to the group (added is 1) or removed from it (added is 0). It is
	 * called on the Raft thread from inside the library, when the entry is appended, applied or cut
	 * off, so it must not call back into this module. An added node has its address. It may be
	 * called again for a node that is already known.
	 */
	void (*member_event)(void *ctx, int added, const rr_consensus_member_t *m);
	/*
	 * Optional. The leader needs to send a snapshot to a peer: the entries that it lacks are below
	 * the log floor. Copy the bytes of the snapshot stream at snapshot_index from offset into buf,
	 * at most cap bytes (cap is RR_CONSENSUS_SNAPSHOT_CHUNK_MAX), and set *len and *last (the copy
	 * reaches the end). Called on the Raft thread from inside the library, for one chunk at a
	 * time: the next call comes after the peer answered, or after a wait. Any status but RR_OK
	 * means "not now": nothing is sent and the call comes again at a later attempt, so the op must
	 * rate-limit its own error log. It must not call back into this module. Without it nothing is
	 * sent. The receiving side is snapshot_store, snapshot_clear and snapshot_load.
	 */
	rr_status_t (*snapshot_chunk)(void *ctx, int32_t to, uint64_t snapshot_index, uint64_t offset,
	                              uint8_t *buf, size_t cap, size_t *len, bool *last);
	/*
	 * The three below are optional and come together: without snapshot_store this node refuses
	 * every snapshot. They run on the Raft thread, inside the library, and must not call back into
	 * this module.
	 *
	 * Store one chunk of the stream at snapshot_index. Chunks come in order from offset 0. last is
	 * set on the final chunk. Any status but RR_OK refuses the chunk and drops the snapshot: the
	 * op gets a clear call, and the leader starts again at offset 0.
	 */
	rr_status_t (*snapshot_store)(void *ctx, uint64_t snapshot_index, uint64_t offset,
	                              const uint8_t *data, size_t len, bool last);
	/* Drop the chunks stored so far. */
	void (*snapshot_clear)(void *ctx);
	/*
	 * The last chunk is stored. Verify the stream and make the state at index durable, with the
	 * log starting at index + 1 and the synced index at index. Copy the nodes of the new state into
	 * members (at most max, this node included when it is listed) and set *count. RR_ERR_IO means
	 * the old state is already gone: the node stops. Any other status but RR_OK means nothing
	 * changed: the leader starts again at offset 0.
	 */
	rr_status_t (*snapshot_load)(void *ctx, uint64_t index, uint64_t term,
	                             rr_consensus_member_t *members, size_t max, size_t *count);
	void *ctx;
	/*
	 * Optional. The last applied index whose entry bytes nothing outside the library still reads:
	 * an applied entry that the apply kept stays in memory until this index passes it. NULL means
	 * the applied index.
	 */
	uint64_t (*written_index)(void *ctx);
	/*
	 * Optional, Raft thread. Asked before the entry is applied: false holds the apply at it and
	 * asks again on the next tick, the entry stays committed. NULL means always ready.
	 */
	bool (*apply_ready)(void *ctx, const rr_consensus_entry_t *e);
} rr_consensus_ops_t;

typedef struct rr_consensus_config {
	int32_t node_id; /* at least 0 */
	/* State from the last start. All zero for a new node. */
	uint64_t applied_index; /* the last entry the apply step has made durable */
	uint64_t applied_term;  /* the term of that entry */
	/*
	 * Every log entry up to it was committed (the synced mark), maybe above applied_index. A
	 * sender that would replace one is refused as for a committed entry. 0 for none.
	 */
	uint64_t committed_floor;
	uint64_t term;
	int32_t vote; /* -1 for none */
	/* The other voting nodes. Empty means a single voting node, which leads at once. */
	const int32_t *peers;
	size_t peer_count;
	/*
	 * Instead of peers: every node of the group as of applied_index, this node included, with its
	 * voting state. member_count 0 means use peers. Changes after that come from CONFIG entries.
	 */
	const rr_consensus_member_t *members;
	size_t member_count;
	/* Entries kept in memory after they are synced and applied. 0 means 64 MB. */
	uint64_t window_bytes;
	/*
	 * Payload bytes of applied entries that the apply may keep: past it the apply is told
	 * may_keep false. One entry may always be kept when none is. 0 means 64 MB.
	 */
	uint64_t pin_bytes;
	/* Most payload bytes in one AppendEntries message. At least one entry. 0 means 1 MB. */
	uint32_t append_bytes;
	/* Most AppendEntries with entries that one follower may leave unanswered. 0 means 4. */
	uint32_t max_inflight;
	/* 0 means the library default (1000 ms and 200 ms). */
	uint32_t election_timeout_ms;
	uint32_t request_timeout_ms;
	/*
	 * Seeds the random election timeout; the node id is mixed in. Pass random bytes: nodes that
	 * draw the same timeouts and start together split every vote.
	 */
	uint64_t random_seed;
	rr_consensus_ops_t ops;
} rr_consensus_config_t;

/*
 * A follower hears that bytes of a large message from peer arrive. This counts as a sign of life
 * and resets the election timer when peer is the current leader. Call from the Raft thread.
 */
void rr_consensus_leader_alive(rr_consensus_t *c, int32_t peer);

/*
 * Change the most unanswered AppendEntries per follower, 1 to RR_CONSENSUS_INFLIGHT_MAX (other
 * values are cut to that range). Messages already in flight stay: a lower limit only stops new ones
 * until the count falls below it. Call it on the thread that owns c.
 */
void rr_consensus_set_max_inflight(rr_consensus_t *c, uint32_t limit);

/* Routes the library's allocations through rr_alloc. Call once, before any create. */
void rr_consensus_init(void);

rr_status_t rr_consensus_create(const rr_consensus_config_t *cfg, rr_consensus_t **out);
void rr_consensus_destroy(rr_consensus_t *c);

/*
 * Before start: add an entry that is already in the log. Entries go in index order, from
 * applied_index + 1. The bytes are copied. RR_ERR_INVALID for a gap or a bad kind.
 */
rr_status_t rr_consensus_load(rr_consensus_t *c, const rr_consensus_entry_t *e);

/* Call once after the last load. */
rr_status_t rr_consensus_start(rr_consensus_t *c);

/* Fills the payload bytes in place. len is the size given to rr_consensus_propose. */
typedef rr_status_t (*rr_consensus_fill_fn)(void *ctx, uint8_t *out, size_t len);

/*
 * Propose a PREPARE, COMMIT, ABORT, TOPIC_CREATE or ACL entry of len bytes. fill writes the payload
 * straight into the entry, so the time stamp is part of the replicated bytes. RR_ERR_DENIED when
 * this node is not the leader. On RR_OK the entry has *index and is queued, not yet committed.
 */
rr_status_t rr_consensus_propose(rr_consensus_t *c, uint8_t kind, size_t len,
                                 rr_consensus_fill_fn fill, void *ctx, uint64_t *index);

/*
 * Handle a message from a peer. Call tick afterwards. RR_ERR_INVALID for a message from a node
 * that is not in the group, or for an entry kind that cannot be replicated. RR_ERR_CORRUPT when the
 * sender's log disagrees with an entry this copy holds as committed; the group then stays failed. A
 * follower waits for the log writer inside this call, because it must not answer before its
 * entries are durable.
 */
rr_status_t rr_consensus_recv(rr_consensus_t *c, int32_t from, const rr_consensus_msg_t *msg);

/*
 * The writer gave back the entries from index on unwritten (ops.write took them, then answered
 * them RR_ERR_NOSPACE): they are given to ops.write again from the next tick, in order. False, and
 * nothing changes, when this node holds no entry at index with term: a truncate replaced it.
 */
bool rr_consensus_rewrite_from(rr_consensus_t *c, uint64_t index, uint64_t term);

/* True while entries wait to be given to ops.write again: it may not have seen all of them yet. */
bool rr_consensus_writes_wait(const rr_consensus_t *c);

/*
 * Run timers, take the synced index from the ops, commit, and apply. Call it often, and after the
 * writer reports progress. A failure stops the node: every later call returns RR_ERR_IO.
 */
rr_status_t rr_consensus_tick(rr_consensus_t *c);

/* True when a tick stopped early to leave time for other work. Call tick again soon. */
int rr_consensus_pending(const rr_consensus_t *c);

/*
 * The lowest match index over the peers: every entry from that index on may still be needed by a
 * peer. A peer whose match is not known counts as 0, which is the case right after this node became
 * leader. UINT64_MAX when this node is not the leader or has no peers. *slowest is the node id of
 * the peer with the lowest match (unchanged when the result is UINT64_MAX).
 */
uint64_t rr_consensus_peer_floor(const rr_consensus_t *c, int32_t *slowest);

/*
 * The state that a snapshot carries: the checkpoint that is durable at index, and the term of that
 * entry. Call it after each checkpoint. RR_ERR_INVALID for an index that is not applied yet or goes
 * down, or a term of 0. Sends nothing and compacts nothing.
 */
rr_status_t rr_consensus_set_snapshot(rr_consensus_t *c, uint64_t index, uint64_t term);

/*
 * The first index that the log can still serve to a peer. Call it at start and after each
 * compaction. A leader needs to send a snapshot to a peer whose next index is at or below it (see
 * snapshot_chunk). 0 or 1 means nothing is compacted.
 */
void rr_consensus_set_log_floor(rr_consensus_t *c, uint64_t first_index);

/*
 * Membership changes. Only the leader may propose one: RR_ERR_DENIED otherwise. One change takes
 * effect when its entry is appended and is final when it is applied. RR_ERR_EXISTS for an id that
 * is already a member (add) or a node that already votes (promote). RR_ERR_NOT_FOUND for an id that
 * is not a member (promote, remove). RR_ERR_INVALID for a node that has not caught up (promote), a
 * bad address or a group that is full. This node cannot be removed: RR_ERR_DENIED.
 * RR_ERR_TIMEOUT when another voting change is in progress: try again. The node is added without
 * a vote. Promote it after the log shows it caught up. follows is stored in the entry: the log
 * index of the member list of another group that this group follows, or 0.
 */
rr_status_t rr_consensus_member_add(rr_consensus_t *c, int32_t id, const char *host, uint16_t port,
                                    bool read_only, uint64_t follows);
rr_status_t rr_consensus_member_promote(rr_consensus_t *c, int32_t id, uint64_t follows);
rr_status_t rr_consensus_member_remove(rr_consensus_t *c, int32_t id, uint64_t follows);

/*
 * The nodes of the group as of the applied index, this node included. Save it in the checkpoint.
 * Returns the count, at most max are copied.
 */
size_t rr_consensus_members(const rr_consensus_t *c, rr_consensus_member_t *out, size_t max);

/*
 * Read the local log from index from to its end for CONFIG entries about this node, which
 * rr_consensus_members shows only once applied: a node that the leader removed never applies them.
 * *vote is 1 when the last one makes it a voter, 0 when not, -1 for none. *next is the index after
 * the last one read. RR_ERR_IO for an entry that cannot be read.
 */
rr_status_t rr_consensus_member_log_vote(rr_consensus_t *c, uint64_t from, uint64_t *next,
                                         int *vote);

/* True when id is in the node table, which takes CONFIG entries when they are appended. */
bool rr_consensus_member_known(const rr_consensus_t *c, int32_t id);

/*
 * Add id to the node table without a vote, so that its messages are taken: the leader of a copy
 * that missed the CONFIG entries adding it. The quorum does not change, and those entries correct
 * the table when they arrive. The caller decides which senders qualify. RR_ERR_EXISTS for a known
 * id, RR_ERR_INVALID for a negative id or a full table, RR_ERR_IO after a failure.
 */
rr_status_t rr_consensus_member_admit(rr_consensus_t *c, int32_t id);

/* True when the node with this id has the log it needs for a promotion. Leader only. */
int rr_consensus_member_caught_up(const rr_consensus_t *c, int32_t id);

/*
 * Leader only: ask the voter id to take over (RR_ERR_DENIED on another node). The library sends it
 * the missing entries, then tells it to start an election at once. While the transfer runs, every
 * proposal is refused with RR_ERR_TIMEOUT. It ends when another node leads, or after the election
 * timeout with this node still leading. RR_ERR_EXISTS for this node, RR_ERR_NOT_FOUND for an id
 * that is not a member, RR_ERR_INVALID for a member that does not vote, RR_ERR_TIMEOUT when a
 * transfer already runs. Call it on the thread that ticks.
 */
rr_status_t rr_consensus_transfer_leader(rr_consensus_t *c, int32_t id);

typedef void (*rr_consensus_confirm_fn)(void *ctx, bool ok);

/*
 * Leader only: confirm with a quorum that this node still leads (RR_ERR_DENIED on another node).
 * done runs once, from a later rr_consensus_tick or message: with ok, this node led after the call
 * and has applied every entry that was committed before it, so rr_consensus_applied_index is then
 * an index that a reader on any node may wait for. Without ok the node stopped leading. One
 * confirmation runs at a time: RR_ERR_LIMIT for a second one. done is not called by
 * rr_consensus_destroy. Call it on the thread that ticks.
 */
rr_status_t rr_consensus_read_confirm(rr_consensus_t *c, rr_consensus_confirm_fn done, void *ctx);

/* The voter that a running transfer goes to, or -1 when none runs. */
int32_t rr_consensus_transfer_target(const rr_consensus_t *c);

/*
 * Leader only: the highest log index that the member id is known to hold. 0 when it is not known,
 * on a node that does not lead, and for this node.
 */
uint64_t rr_consensus_member_match(const rr_consensus_t *c, int32_t id);

/*
 * Allow or forbid this node to start an election. A node that is not electable still votes and
 * follows a leader. Call it from the thread that ticks. RR_ERR_INVALID when c is NULL.
 */
rr_status_t rr_consensus_set_electable(rr_consensus_t *c, bool electable);

/*
 * Stop or resume the apply of committed entries. While it is off the node still takes entries,
 * votes and commits, but applies nothing: the applied index stays where it is. Safe inside the
 * apply callback. Takes effect at the next entry. RR_ERR_INVALID when c is NULL.
 */
rr_status_t rr_consensus_set_apply_enabled(rr_consensus_t *c, bool enabled);
bool rr_consensus_apply_enabled(const rr_consensus_t *c);

int rr_consensus_is_leader(const rr_consensus_t *c);

/* 1 while this node is a voting member of the group, the leader included. */
int rr_consensus_is_voting(const rr_consensus_t *c);

/* The id of the node that this node believes leads the group, or -1 when it knows none. */
int32_t rr_consensus_leader_id(const rr_consensus_t *c);
uint64_t rr_consensus_term(const rr_consensus_t *c);
/* The election timeout drawn last: from election_timeout_ms up to twice that. */
uint64_t rr_consensus_election_timer_ms(const rr_consensus_t *c);
uint64_t rr_consensus_commit_index(const rr_consensus_t *c);
/* The last entry this node holds: written, or waiting for the log writer. */
uint64_t rr_consensus_last_index(const rr_consensus_t *c);
uint64_t rr_consensus_applied_index(const rr_consensus_t *c);
/* 0 before the first entry */
uint64_t rr_consensus_applied_term(const rr_consensus_t *c);
/* The index given to rr_consensus_set_snapshot, or the applied index of the start. */
uint64_t rr_consensus_snapshot_index(const rr_consensus_t *c);
/* The term given to rr_consensus_set_snapshot, 0 when none was given. */
uint64_t rr_consensus_snapshot_term(const rr_consensus_t *c);

#ifdef RR_TEST_HOOKS
/* Tests only: apply no entry above index; still take in and acknowledge entries. 0: none. */
void rr_consensus_test_apply_stop(rr_consensus_t *c, uint64_t index);
#endif

#endif
