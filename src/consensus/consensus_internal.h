/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CONSENSUS_INTERNAL_H
#define RR_CONSENSUS_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "raft.h"
#include "ratchet/consensus/consensus.h"
#include "ratchet/format/config_payload.h"

#define RR_CONSENSUS_WINDOW_BYTES_DEFAULT (64ull * 1024 * 1024)

/* A guess, not measured; S7 revisits. Payload bytes of applied entries kept for the apply. */
#define RR_CONSENSUS_PIN_BYTES_DEFAULT (64ull * 1024 * 1024)
#define RR_CONSENSUS_APPEND_BYTES_DEFAULT (1024u * 1024u)
#define RR_CONSENSUS_INFLIGHT_DEFAULT 4u
#define RR_CONSENSUS_ELECTION_MS_DEFAULT 1000u

/* True after rr_consensus_init has run. */
bool rr_consensus_is_initialized(void);

/* A ring of the entries that the log writer or the apply step may still need. Owner thread only. */
typedef struct rr_cons_window {
	raft_entry_t **slots;
	size_t cap; /* a power of two, or 0 before the first push */
	size_t head;
	size_t count;
	uint64_t base;  /* the index just before the first held entry */
	uint64_t bytes; /* payload bytes held */
} rr_cons_window_t;

/* An applied entry that something outside the library still reads, and its index. */
typedef struct rr_cons_pin {
	raft_entry_t *e;
	uint64_t index;
} rr_cons_pin_t;

/* A ring of pins in index order, kept until the written index passes them. Owner thread only. */
typedef struct rr_cons_pins {
	rr_cons_pin_t *slots;
	size_t cap; /* a power of two, or 0 before the first push */
	size_t head;
	size_t count;
	uint64_t bytes; /* payload bytes pinned */
} rr_cons_pins_t;

/* Msg ids of the AppendEntries with entries that a follower has not answered. A ring. */
typedef struct rr_cons_inflight {
	uint64_t *ids; /* RR_CONSENSUS_INFLIGHT_MAX slots, NULL until a peer uses the ring */
	size_t head;
	size_t count;
	uint64_t since_us; /* when the oldest unanswered message was sent, or the last answer came */
	/* The last entry read from the log for this peer, valid while the leader term is the same. */
	uint64_t sent_index;
	uint64_t sent_term;
	uint64_t sent_lead_term;
	bool log_read; /* entries were read from the log for this peer in this tick */
} rr_cons_inflight_t;

#define RR_CONSENSUS_PENDING_REPLIES 256u

/* The snapshot chunk of a peer that has not been answered yet, and when the next may go out. */
#define RR_CONSENSUS_SNAPSHOT_WAIT_US (5ull * 1000000ull)
#define RR_CONSENSUS_SNAPSHOT_RETRY_US (1ull * 1000000ull)

/* A log read that keeps failing is tried again on every tick: it is logged once per interval. */
#define RR_CONSENSUS_READ_WARN_US (1ull * 1000000ull)

typedef struct rr_cons_snap_peer {
	int32_t id;
	bool used;
	bool waiting;      /* a chunk is out and no answer came */
	uint64_t until_us; /* no new chunk before this time while waiting */
} rr_cons_snap_peer_t;

/* An AppendEntries reply that waits until the entries it vouches for are durable. */
typedef struct rr_cons_reply {
	int32_t to;
	uint64_t needed; /* the synced index at which the reply may go out */
	rr_consensus_msg_t msg;
} rr_cons_reply_t;

struct rr_consensus {
	raft_server_t *raft;
	rr_consensus_ops_t ops;
	rr_cons_window_t win;
	rr_cons_pins_t pins;
	bool failed;
	bool in_append;           /* inside raft_recv_appendentries: the log must not wait for fsync */
	bool send_deferred;       /* a peer waits for the next tick to have its entries read */
	uint64_t unwritten_from;  /* the writer took no entry from here on (disk full); 0: none */
	rr_cons_reply_t *replies; /* a ring, in the order the messages came */
	size_t reply_head;
	size_t reply_count;
	int32_t self_id;
	int32_t *peers; /* the other nodes, voting or not: RR_CONSENSUS_PEERS_MAX slots */
	size_t peer_count;
	rr_consensus_member_t members[RR_CONSENSUS_MEMBERS_MAX]; /* as of the applied index */
	size_t member_count;
	uint64_t window_bytes;
	uint64_t pin_bytes;
	uint32_t append_bytes;
	uint32_t inflight_cap;
	uint64_t inflight_timeout_us;
	uint64_t read_warn_until_us;  /* a failed log read is not logged again before this time */
	rr_cons_inflight_t *inflight; /* one per peer, in the order of peers */
	/* Scratch for the entries of one message. Grown on demand, never per message. */
	rr_consensus_entry_t *msg_entries;
	size_t msg_entries_cap;
	raft_entry_t **msg_raft_entries;
	size_t msg_raft_entries_cap;
	/* Made on the first snapshot chunk: nothing is allocated by a group that never sends one. */
	rr_cons_snap_peer_t *snap_peers;   /* RR_CONSENSUS_PEERS_MAX slots */
	uint8_t *snap_buf;                 /* RR_CONSENSUS_SNAPSHOT_CHUNK_MAX bytes */
	rr_consensus_confirm_fn read_done; /* the confirmation that runs, NULL for none */
	void *read_ctx;
#ifdef RR_TEST_HOOKS
	uint64_t test_apply_stop; /* apply no entry above it, 0 for no stop */
#endif
};

/* Library callbacks and message handlers of the snapshot transfer (consensus_snapshot.c). */
int rr_cons_get_snapshot_chunk(raft_server_t *raft, void *udata, raft_node_t *node,
                               raft_size_t offset, raft_snapshot_chunk_t *chunk);
int rr_cons_send_snapshot(raft_server_t *raft, void *udata, raft_node_t *node,
                          raft_snapshot_req_t *req);
int rr_cons_store_snapshot_chunk(raft_server_t *raft, void *udata, raft_index_t snapshot_index,
                                 raft_size_t offset, raft_snapshot_chunk_t *chunk);
int rr_cons_clear_snapshot(raft_server_t *raft, void *udata);
int rr_cons_load_snapshot(raft_server_t *raft, void *udata, raft_term_t term, raft_index_t index);
rr_status_t rr_cons_recv_snapshot_req(rr_consensus_t *c, int32_t from, const rr_consensus_msg_t *m);
rr_status_t rr_cons_recv_snapshot_resp(rr_consensus_t *c, raft_node_t *node,
                                       const rr_consensus_msg_t *m);
void rr_cons_snap_forget(rr_consensus_t *c, int32_t id);

/* Library callbacks and the message handler of the leader transfer (consensus_transfer.c). */
int rr_cons_send_timeoutnow(raft_server_t *raft, void *udata, raft_node_t *node);
void rr_cons_transfer_event(raft_server_t *raft, void *udata, raft_leader_transfer_e result);
rr_status_t rr_cons_recv_timeout_now(rr_consensus_t *c, int32_t from, const rr_consensus_msg_t *m);
void rr_cons_snap_free(rr_consensus_t *c);

rr_status_t rr_cons_replies_init(rr_consensus_t *c);
void rr_cons_replies_free(rr_consensus_t *c);

/* Send the replies whose entries are durable, oldest first. */
rr_status_t rr_cons_replies_flush(rr_consensus_t *c);

/* Queue a reply, or send it at once when nothing waits and it needs no sync. */
rr_status_t rr_cons_reply(rr_consensus_t *c, int32_t to, const rr_consensus_msg_t *msg,
                          uint64_t needed);

/* Call before a peer is added. */
rr_status_t rr_cons_inflight_init(rr_consensus_t *c, uint32_t cap);
void rr_cons_inflight_free(rr_consensus_t *c);
/* A new peer takes slot idx: its ring is allocated when no earlier peer left one. */
rr_status_t rr_cons_inflight_add(rr_consensus_t *c, size_t idx);
/* The peer in slot idx is gone. The slots after it move down. Its ring stays for the next peer. */
void rr_cons_inflight_drop(rr_consensus_t *c, size_t idx);
size_t rr_cons_inflight_count(rr_consensus_t *c, int32_t peer);
void rr_cons_inflight_push(rr_consensus_t *c, int32_t peer, uint64_t msg_id, uint64_t now_us);
void rr_cons_inflight_ack(rr_consensus_t *c, int32_t peer, uint64_t msg_id, uint64_t now_us);
/* True when the oldest message went unanswered for the timeout. The ring is then cleared. */
bool rr_cons_inflight_expire(rr_consensus_t *c, int32_t peer, uint64_t now_us);

/* One log read per peer per tick: whether peer had its read, and the mark that it had it. */
bool rr_cons_log_read_used(rr_consensus_t *c, int32_t peer);
void rr_cons_log_read_mark(rr_consensus_t *c, int32_t peer);

/* The last entry read from the log for peer, and the term of index when that is it. */
void rr_cons_sent_note(rr_consensus_t *c, int32_t peer, uint64_t index, uint64_t term,
                       uint64_t lead_term);
bool rr_cons_sent_term(rr_consensus_t *c, int32_t peer, uint64_t index, uint64_t lead_term,
                       uint64_t *term);

/* A new tick: every peer may read again. */
void rr_cons_log_reads_reset(rr_consensus_t *c);

/* Give the writer the window entries it did not take, in order, until it refuses one again. */
rr_status_t rr_cons_log_write_held(rr_consensus_t *c);

/* The error code of the library as a status. */
rr_status_t rr_cons_map_error(int e);

/* Peers: the other nodes. Adding a known peer is a no-op. */
rr_status_t rr_cons_peer_add(rr_consensus_t *c, int32_t id);
void rr_cons_peer_remove(rr_consensus_t *c, int32_t id);

/* The table of members as of the applied index. */
rr_status_t rr_cons_members_init(rr_consensus_t *c, const rr_consensus_config_t *cfg);

/* Add a node to the library and the peer list. A non-voting node counts as added. */
rr_status_t rr_cons_add_node(rr_consensus_t *c, const rr_consensus_member_t *m, int self);

/* Apply one decoded CONFIG entry to the table. RR_ERR_DENIED when it removes this node. */
rr_status_t rr_cons_members_apply(rr_consensus_t *c, const rr_config_change_t *ch);

/* Tell the ops about a node that came or went. */
void rr_cons_member_event(rr_consensus_t *c, int added, const rr_consensus_member_t *m);

/* The library node type for a CONFIG payload, or -1 when the payload is bad. */
int rr_cons_type_for_config(const uint8_t *payload, size_t len);

/* One entry by index: from the window, or read through the ops. A reference is held. */
raft_entry_t *rr_cons_get(rr_consensus_t *c, uint64_t idx);

/*
 * Up to max_n entries from idx on, with a reference held on each. The entries on disk come from
 * one read. Stops before the entry that would take the payload past max_bytes, but always takes
 * the first. Returns the count, 0 when idx is not in the log.
 */
size_t rr_cons_get_many(rr_consensus_t *c, uint64_t idx, size_t max_n, uint64_t max_bytes,
                        raft_entry_t **out);

/* The library type for a log entry, or -1. NOOP and CONFIG have their own types. */
int rr_cons_type_for_entry(uint8_t kind, const uint8_t *payload, size_t len);

extern const raft_log_impl_t rr_cons_log_impl;

/* Fill the library's callback table. */
void rr_cons_callbacks(raft_cbs_t *out, bool with_send, bool with_ready);

void rr_cons_window_init(rr_cons_window_t *w, uint64_t base);
void rr_cons_window_free(rr_cons_window_t *w);

/* Release every entry and set a new base. */
void rr_cons_window_reset(rr_cons_window_t *w, uint64_t base);

/* Holds a reference to e. The entry gets the index base + count + 1. */
rr_status_t rr_cons_window_push(rr_cons_window_t *w, raft_entry_t *e);

/* No reference is taken. NULL when idx is outside the window. */
raft_entry_t *rr_cons_window_get(const rr_cons_window_t *w, uint64_t idx);

uint64_t rr_cons_window_last(const rr_cons_window_t *w);

/* Release the youngest entry, or every entry from index from on. */
void rr_cons_window_pop_from(rr_cons_window_t *w, uint64_t from);

/* Release entries at or below upto. The youngest stays: the library reads its term. */
void rr_cons_window_trim(rr_cons_window_t *w, uint64_t upto);

void rr_cons_pins_init(rr_cons_pins_t *p);

/* Release every pin. */
void rr_cons_pins_free(rr_cons_pins_t *p);

/* Holds a second reference to e, the applied entry at index. Pushed in index order. */
rr_status_t rr_cons_pin_push(rr_cons_pins_t *p, raft_entry_t *e, uint64_t index);

/* Release the pins at or below index. */
void rr_cons_pins_release_upto(rr_cons_pins_t *p, uint64_t index);

/* True when an entry of bytes may be pinned within budget: always when nothing is pinned. */
bool rr_cons_pins_room(const rr_cons_pins_t *p, uint64_t budget, uint64_t bytes);

/* Map a library entry to a log entry. False for a type that has no kind. */
bool rr_cons_entry_view(const raft_entry_t *e, uint64_t index, rr_consensus_entry_t *out);

/* The library type for a log kind, or -1 for a kind that cannot be proposed. */
int rr_cons_type_for_kind(uint8_t kind);

#endif
