/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/crypto/node_id.h"

#include <stdio.h>
#include <string.h>

#include "ratchet/core/limits.h"
#include "ratchet/crypto/crypto.h"

rr_status_t rr_crypto_node_id(const char *host, uint16_t port, int32_t *id)
{
	char text[RR_NODE_HOST_MAX + 8];
	uint8_t digest[RR_SHA256_BYTES];
	size_t len = host != NULL ? strlen(host) : 0;

	if (len == 0 || len > RR_NODE_HOST_MAX || port == 0) {
		return RR_ERR_INVALID;
	}

	int n = snprintf(text, sizeof(text), "%s:%u", host, (unsigned) port);

	if (n < 0 || (size_t) n >= sizeof(text)) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_crypto_sha256(text, (size_t) n, digest);

	if (st != RR_OK) {
		return st;
	}

	uint32_t v = (uint32_t) digest[0] | (uint32_t) digest[1] << 8 | (uint32_t) digest[2] << 16 |
	             (uint32_t) digest[3] << 24;

	v &= 0x7fffffffu;
	*id = (int32_t) (v != 0 ? v : 1u);
	return RR_OK;
}
