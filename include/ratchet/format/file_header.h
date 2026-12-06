/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_FILE_HEADER_H
#define RR_FILE_HEADER_H

#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/crypto/crypto.h"

#define RR_FILE_HEADER_BYTES 128u
#define RR_FILE_VERSION 1u
#define RR_FILE_TYPE_SEGMENT 1u
#define RR_FILE_TYPE_TXLOG 2u
#define RR_FILE_TYPE_IDINDEX 3u
#define RR_FILE_TYPE_SEQINDEX 4u
#define RR_FILE_FLAG_ENCRYPTED 0x01u

typedef struct rr_file_header {
	uint8_t type;
	uint8_t flags;
	uint32_t group_id;
	uint32_t file_id;
	uint64_t base_offset;
	uint32_t partition_map_version;
	uint32_t topic_id; /* 0 for a file that belongs to no topic */
	uint8_t wrapped_dek[RR_WRAPPED_KEY_BYTES];
	/* A txlog file only: the term of entry base_offset - 1, set when a snapshot starts the log. */
	uint64_t base_term;
} rr_file_header_t;

void rr_file_header_encode(const rr_file_header_t *h, uint8_t out[RR_FILE_HEADER_BYTES]);

/* RR_ERR_CORRUPT for a bad magic, CRC, type, flag or reserved byte. RR_ERR_INVALID for a version.
 */
rr_status_t rr_file_header_decode(const uint8_t in[RR_FILE_HEADER_BYTES], rr_file_header_t *h);

#endif
