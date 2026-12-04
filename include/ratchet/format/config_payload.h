#ifndef RR_CONFIG_PAYLOAD_H
#define RR_CONFIG_PAYLOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/status.h"

/*
 * The payload of a CONFIG log entry (a membership change), little endian: version (1), operation
 * (1), flags (1), reserved (1, zero), node id (4), port (2), host length (1), follows (8), host
 * bytes. A node is added as a non-voting member, promoted to voting once it has caught up, and
 * removed. One node per entry. Add carries the address of the node and the flags. Promote and
 * remove carry no address: flags 0, port 0, no host.
 */

#define RR_CONFIG_PAYLOAD_VERSION 1u
#define RR_CONFIG_PAYLOAD_FIXED_BYTES 19u
#define RR_CONFIG_HOST_MAX RR_NODE_HOST_MAX

/* A read-only node stays non-voting until a promote. Add only. */
#define RR_CONFIG_FLAG_READ_ONLY 1u
#define RR_CONFIG_PAYLOAD_MAX_BYTES (RR_CONFIG_PAYLOAD_FIXED_BYTES + RR_CONFIG_HOST_MAX)

typedef enum rr_config_op {
	RR_CONFIG_ADD_NONVOTING = 1,
	RR_CONFIG_PROMOTE = 2,
	RR_CONFIG_REMOVE = 3
} rr_config_op_t;

typedef struct rr_config_change {
	rr_config_op_t op;
	int32_t node_id;                   /* 1 to INT32_MAX */
	uint16_t port;                     /* add only */
	char host[RR_CONFIG_HOST_MAX + 1]; /* add only: letters, digits and . - : [ ] _ */
	bool read_only;                    /* add only: RR_CONFIG_FLAG_READ_ONLY */
	uint64_t follows; /* log index of the member list of another group it follows, or 0 */
} rr_config_change_t;

/* RR_ERR_INVALID for a bad operation, id, port or host. out has RR_CONFIG_PAYLOAD_MAX_BYTES. */
rr_status_t rr_config_payload_encode(const rr_config_change_t *c, uint8_t *out, size_t *len);

/* RR_ERR_CORRUPT for any violation: version, reserved bytes, operation, id, host or length. */
rr_status_t rr_config_payload_decode(const uint8_t *in, size_t len, rr_config_change_t *out);

#endif
