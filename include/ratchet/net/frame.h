#ifndef RR_NET_FRAME_H
#define RR_NET_FRAME_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/status.h"
#include "ratchet/format/cert_payload.h"
#include "ratchet/net/protocol.h"

_Static_assert(RR_NET_HOST_MAX == RR_NODE_HOST_MAX, "one node host limit on the wire and in core");
_Static_assert(RR_CERT_SEEN_MAX_BYTES <= RR_NET_AUX_BODY_MAX, "a CERT_SIGHTING body is one frame");

/*
 * A frame is a 16-byte header and a body. Header: version (1), type (1), reserved (2, zero), group
 * id (4), body length (4), CRC32C (4) over the first 12 header bytes and the body. All integers are
 * little endian. A reader checks the length against RR_NET_FRAME_MAX_BODY before it allocates the
 * body. The raw constants are in net/protocol.h. This file holds the values that combine them.
 * The group id names the consensus group of a CONSENSUS, FRAGMENT or auxiliary frame. It has 32
 * bits like the one in a transaction id: our own limit, not a standard's. Ids are never reused, so
 * the limit counts the groups created over the life of a cluster. Other frames carry 0.
 */

/* The largest log entry plus room for the other fields of an AppendEntries message. */
#define RR_NET_FRAME_MAX_BODY (RR_TXN_ENTRY_MAX_BYTES + RR_NET_FRAME_BODY_SLACK)

/*
 * A message larger than the frame size of the sender is sent as FRAGMENT frames, in order, with no
 * other frame between them. Body: marker (1), then for the first fragment the total message length
 * (4), then a chunk. The joined chunks are the body of one CONSENSUS frame. The total is checked
 * against RR_NET_FRAME_MAX_BODY before the receiver allocates.
 */

/* The largest body of a client frame after the handshake: one message and its fields. */
#define RR_NET_CLIENT_BODY_MAX (RR_MESSAGE_HARD_MAX_BYTES + RR_NET_CLIENT_BODY_SLACK)

/* The largest fragment body a receiver accepts. */
#define RR_NET_FRAGMENT_MAX_BODY (RR_NET_FRAME_CHUNK_MAX + RR_NET_FRAG_PREFIX_MAX)

typedef struct rr_net_frame_header {
	uint8_t type;
	uint32_t group_id;
	uint32_t body_len;
	uint32_t crc;
} rr_net_frame_header_t;

/* out has RR_NET_FRAME_HEADER_BYTES. The CRC covers the body, which must be body_len bytes. */
void rr_net_frame_header_encode(uint8_t *out, uint8_t type, const uint8_t *body, uint32_t body_len);

/* Like the function above, for a frame of a group: CONSENSUS, FRAGMENT or auxiliary. */
void rr_net_frame_header_encode_group(uint8_t *out, uint32_t group_id, uint8_t type,
                                      const uint8_t *body, uint32_t body_len);

/* Like the function above, for a body in two pieces: prefix, then chunk. */
void rr_net_frame_header_encode2(uint8_t *out, uint32_t group_id, uint8_t type,
                                 const uint8_t *prefix, uint32_t prefix_len, const uint8_t *chunk,
                                 uint32_t chunk_len);

/*
 * RR_ERR_CORRUPT for a bad version, a reserved byte, an unknown type, a group id on a frame that
 * has none or a body length above RR_NET_FRAME_MAX_BODY (RR_NET_FRAGMENT_MAX_BODY for a fragment).
 * The caller then closes the connection.
 */
rr_status_t rr_net_frame_header_decode(const uint8_t *hdr, rr_net_frame_header_t *out);

/*
 * True for the auxiliary node frames: CURSOR_UPDATE, LEASE_REQUEST, LEASE_RELEASE, EXT_LOADED,
 * NODE_HEALTH and CERT_SIGHTING.
 */
bool rr_net_frame_is_aux(uint8_t type);

/* True for a frame that carries a group id: CONSENSUS, FRAGMENT and the auxiliary frames. */
bool rr_net_frame_has_group(uint8_t type);

/* RR_ERR_CORRUPT when the CRC of the header and body differs from the one in the header. */
rr_status_t rr_net_frame_check(const uint8_t *hdr, const uint8_t *body, size_t body_len);

typedef struct rr_net_hello {
	uint32_t node_id; /* 1 to INT32_MAX */
	bool fresh;       /* RR_NET_HELLO_FRESH */
} rr_net_hello_t;

void rr_net_hello_encode(const rr_net_hello_t *h, uint8_t *out);
rr_status_t rr_net_hello_decode(const uint8_t *body, size_t len, rr_net_hello_t *out);

#endif
