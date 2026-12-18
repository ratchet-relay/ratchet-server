/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RRC_CLIENT_HEADER_INTERNAL_H
#define RRC_CLIENT_HEADER_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/client/rr_client.h"

/* A consumed message and its header block; rrc_batch_message hands out &pub. */
typedef struct rrci_message {
	rrc_message_t pub;
	const uint8_t *headers;
	uint32_t headers_len;
} rrci_message_t;

/* A batch and its messages; rrc_consumer_next hands out &pub. */
typedef struct rrci_batch {
	rrc_batch_t pub;
	const rrci_message_t *views;
} rrci_batch_t;

/* A sample in one allocation: the struct, then the key, the value and the header block. */
typedef struct rrci_sample {
	rrc_sample_t pub;
	const uint8_t *headers;
	uint32_t headers_len;
	uint8_t data[];
} rrci_sample_t;

#endif
