/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_CRYPTO_NODE_ID_H
#define RR_CRYPTO_NODE_ID_H

#include <stdint.h>

#include "ratchet/core/status.h"

/*
 * The id of a node comes from its address. It is the first 4 bytes of SHA-256 over the text
 * "host:port", read as little endian, with the top bit cleared; 0 becomes 1. The host is as
 * written (no brackets around an IPv6 address, no case change) and the port is in decimal. The
 * result is 1 to INT32_MAX. This function is part of the compatibility contract: a change would
 * give every node a new id. RR_ERR_INVALID for an empty host, a host over RR_NODE_HOST_MAX
 * bytes or port 0.
 */
rr_status_t rr_crypto_node_id(const char *host, uint16_t port, int32_t *id);

#endif
