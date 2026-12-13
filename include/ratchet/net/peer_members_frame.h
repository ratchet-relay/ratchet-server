/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_NET_PEER_MEMBERS_FRAME_H
#define RR_NET_PEER_MEMBERS_FRAME_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/net/protocol.h"

/* The MEMBERS_ASK and MEMBERS node frames (net/protocol.h). */

typedef struct rr_net_members_row {
	int32_t id;
	uint16_t port;
	uint8_t flags; /* RR_NET_MEMBERS_VOTER, RR_NET_MEMBERS_READ_ONLY */
	char host[RR_NET_HOST_MAX + 1];
} rr_net_members_row_t;

typedef struct rr_net_members {
	uint64_t token;
	uint64_t applied; /* the answering node's applied cluster index */
	uint8_t count;
	rr_net_members_row_t rows[RR_NET_MEMBERS_MAX];
} rr_net_members_t;

void rr_net_members_ask_encode(uint64_t token, uint8_t out[RR_NET_MEMBERS_ASK_BYTES]);

/* RR_ERR_CORRUPT for a body of the wrong size. */
rr_status_t rr_net_members_ask_decode(const uint8_t *body, size_t len, uint64_t *token);

/* out has RR_NET_MEMBERS_BODY_MAX bytes. RR_ERR_INVALID for a member list that breaks a rule. */
rr_status_t rr_net_members_encode(const rr_net_members_t *m, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for a body that breaks a rule of the frame or has bytes after the last member. */
rr_status_t rr_net_members_decode(const uint8_t *body, size_t len, rr_net_members_t *out);

#endif
