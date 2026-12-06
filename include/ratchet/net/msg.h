/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_NET_MSG_H
#define RR_NET_MSG_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/status.h"
#include "ratchet/net/protocol.h"

_Static_assert(RR_CONSENSUS_SNAPSHOT_CHUNK_MAX == RR_NET_SNAPSHOT_CHUNK_MAX,
               "the leader and the decoder agree on the snapshot chunk size");

/* Most entries in one AppendEntries message. A decoder rejects more. */
#define RR_NET_MSG_MAX_ENTRIES 100000u

/*
 * The body of a CONSENSUS frame: the type (1 byte), then the fields that the type uses (see
 * rr_consensus_msg_t). An AppendEntries entry is kind (1), term (8), payload length (4), payload.
 * The entry index is not sent: entry i has index prev_log_idx + 1 + i.
 * SNAPSHOT_REQ is term (8), leader id (4), msg id (8), snapshot index (8), snapshot term (8), chunk
 * offset (8), last chunk (1), chunk length (4), then the chunk. SNAPSHOT_RESP is term (8), msg id
 * (8), snapshot index (8), chunk offset (8), success (1), last chunk (1). TIMEOUT_NOW is term (8),
 * leader id (4).
 */

/* RR_ERR_INVALID when the message is not valid or would not fit in one frame. */
rr_status_t rr_net_msg_size(const rr_consensus_msg_t *m, size_t *out);

/* out has room for rr_net_msg_size bytes. */
rr_status_t rr_net_msg_encode(const rr_consensus_msg_t *m, uint8_t *out, size_t cap, size_t *len);

typedef struct rr_net_decoded {
	rr_consensus_msg_t msg;
	rr_consensus_entry_t *entries; /* owned. The payloads point into the body given to decode */
} rr_net_decoded_t;

/*
 * Decode a body. The payload pointers of the entries stay valid while body does. Checks every
 * length against the bytes left before it allocates. RR_ERR_CORRUPT for any malformed body.
 * Release the result with rr_net_decoded_release.
 */
rr_status_t rr_net_msg_decode(const uint8_t *body, size_t len, rr_net_decoded_t *out);
void rr_net_decoded_release(rr_net_decoded_t *d);

#endif
