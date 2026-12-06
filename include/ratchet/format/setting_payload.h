/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_SETTING_PAYLOAD_H
#define RR_SETTING_PAYLOAD_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"

/*
 * The payload of a SETTING log entry, little endian: version (1), reserved (1, zero), key (2),
 * value (8). The log does not know the keys or their ranges: the server checks them.
 */

#define RR_SETTING_PAYLOAD_VERSION 1u
#define RR_SETTING_PAYLOAD_BYTES 12u

typedef struct rr_setting_change {
	uint16_t key;
	uint64_t value;
} rr_setting_change_t;

/* out has RR_SETTING_PAYLOAD_BYTES. RR_ERR_INVALID for a key of 0. */
rr_status_t rr_setting_encode(const rr_setting_change_t *c, uint8_t out[RR_SETTING_PAYLOAD_BYTES]);

/* RR_ERR_CORRUPT for a bad version, a reserved byte, a key of 0 or the length. */
rr_status_t rr_setting_decode(const uint8_t *in, size_t len, rr_setting_change_t *out);

#endif
