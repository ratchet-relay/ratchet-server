/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SERVER_DELIVER_INTERNAL_H
#define RR_SERVER_DELIVER_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/txn/topic_marks.h"

/*
 * The delivery of one subscription: it reads the topic and builds the MESSAGE and BATCH frames
 * that a client connection sends. Two threads share it. The Raft thread opens it, activates it,
 * and handles ACK frames. The loop thread of the connection calls rr_delivery_next, which
 * reads the segments, so the Raft thread never waits for the disk or the socket. The shared fields
 * sit behind one mutex. Everything else belongs to the loop thread. A reference count frees it
 * when both threads have let go.
 *
 * A subscription starts after its cursor. It sends at most window_messages messages that the
 * client has not acked. It never reads at or above the visible sequence that the apply step
 * publishes, so a message that is half written is never sent. A message is flagged first or last of
 * its transaction by a change of commit time, which names the entry (txn/stamp.h).
 */
typedef struct rr_delivery rr_delivery_t;

typedef struct rr_delivery_cfg {
	uint32_t subscription_id;
	uint8_t form; /* RR_NET_SUB_MESSAGE or RR_NET_SUB_BATCH */
	uint32_t batch_max_messages;
	uint32_t batch_max_bytes;
	uint32_t window_messages; /* unacked messages in flight, at least 1 */
	uint32_t part_count;
	const char *dir;         /* the topic folder. Copied */
	const uint8_t *kek;      /* NULL for an unencrypted topic. Copied */
	rr_topic_marks_t *marks; /* the delivery takes its own reference */
} rr_delivery_cfg_t;

/* The caller holds the first reference. The delivery is not active until rr_delivery_activate. */
rr_status_t rr_delivery_create(const rr_delivery_cfg_t *cfg, rr_delivery_t **out);
void rr_delivery_retain(rr_delivery_t *d);

/* The first sequence that is left in the topic: messages below it are gone. Any thread. */
uint64_t rr_delivery_first(const rr_delivery_t *d);
void rr_delivery_release(rr_delivery_t *d);

/*
 * Raft thread. Start delivery after cursor in the given generation, or start again from there.
 * Messages at or below redeliver_below carry the redelivered flag.
 */
void rr_delivery_activate(rr_delivery_t *d, uint32_t generation, uint64_t cursor,
                          uint64_t redeliver_below);

/* Raft thread. Stop delivery and keep the connection. A later activate starts again. */
void rr_delivery_deactivate(rr_delivery_t *d);

bool rr_delivery_is_active(rr_delivery_t *d);

/* Raft thread. Send nothing new from now on, for good, and keep taking ACKs. */
void rr_delivery_pause(rr_delivery_t *d);

/* Raft thread. True when the active delivery sent a message that the client has not acked. */
bool rr_delivery_unacked(rr_delivery_t *d);

/* Raft thread. True once the loop thread took the ERROR frame of rr_delivery_end to send. */
bool rr_delivery_end_taken(rr_delivery_t *d);

/*
 * Raft thread. End the subscription: the loop thread sends one ERROR frame with the code and then
 * nothing more. A later activate does not start it again.
 */
void rr_delivery_end(rr_delivery_t *d, uint16_t code);

/*
 * Raft thread. Check an ACK: RR_ERR_CONFLICT for a standby or another generation, RR_ERR_INVALID
 * for a sequence that was never sent. On RR_OK the window opens up to seq.
 */
rr_status_t rr_delivery_ack(rr_delivery_t *d, uint32_t generation, uint64_t seq);

/* Raft thread. The last sequence sent in the current generation, 0 for none. */
uint64_t rr_delivery_sent(rr_delivery_t *d, uint32_t *generation);

/*
 * Client thread. The first sequence whose commit time is at or above ts_us, read from the segments
 * with a reader of its own. *seq is 0 when no message has one yet. Scans from the first message.
 */
rr_status_t rr_delivery_find_time(rr_delivery_t *d, uint64_t ts_us, uint64_t *seq);

/*
 * Loop thread. The next frame, whole, valid until the next call. False when there is none now:
 * the window is full, nothing new is readable, or the delivery is not active. A read error gives
 * one ERROR frame and then nothing more.
 */
bool rr_delivery_next(rr_delivery_t *d, const uint8_t **frame, size_t *len);

/* Loop thread. True once rr_delivery_next gave its last frame: it returns false from then on. */
bool rr_delivery_over(const rr_delivery_t *d);

#endif
