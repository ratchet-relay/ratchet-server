/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_BLOCK_H
#define RR_BLOCK_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/status.h"
#include "ratchet/crypto/crypto.h"

/*
 * A block on disk: header (56 bytes), body, tag (16 bytes, encrypted files only).
 * The body is the records followed by a CRC32C over the header and the records.
 * With encryption the whole body is sealed with AES-256-GCM and the header is the AAD.
 * Each block has its own random 96-bit nonce, stored in the header. A nonce that depends on the
 * block position would repeat after a truncation, and a repeat breaks AES-GCM.
 */

#define RR_BLOCK_HEADER_BYTES 56u
#define RR_BLOCK_CRC_BYTES 4u
#define RR_BLOCK_MAX_BYTES (128u * 1024u * 1024u)
#define RR_BLOCK_CODEC_NONE 0u

_Static_assert(RR_BLOCK_MAX_BYTES > RR_TXN_ENTRY_MAX_BYTES, "a block must hold the largest entry");

typedef struct rr_block_header {
	uint32_t stored_len; /* body bytes on disk: records plus CRC, without the tag */
	uint32_t record_count;
	uint64_t base_offset;
	uint64_t base_seq;
	uint64_t base_ts_us;
	uint8_t codec;
	uint8_t nonce[RR_AEAD_NONCE_BYTES]; /* all zero in a file without encryption */
} rr_block_header_t;

void rr_block_header_encode(const rr_block_header_t *h, uint8_t out[RR_BLOCK_HEADER_BYTES]);

/* RR_ERR_CORRUPT when a field is out of range. Checks the length before the caller allocates. */
rr_status_t rr_block_header_decode(const uint8_t in[RR_BLOCK_HEADER_BYTES], rr_block_header_t *h);

/* Bytes of the block on disk after the header: body plus tag. */
size_t rr_block_tail_len(const rr_block_header_t *h, int encrypted);

/*
 * Seal a block in place. buf holds the records at buf + RR_BLOCK_HEADER_BYTES. It has room for
 * the header, the records, the CRC and the tag. aead NULL means no encryption. The h->stored_len
 * and h->nonce fields are ignored: the call sets them.
 */
rr_status_t rr_block_seal(const rr_block_header_t *h, rr_aead_t *aead, uint8_t *buf,
                          size_t records_len, size_t *total_len);

/*
 * Open a block in place. hdr_bytes is the raw header. body holds stored_len bytes then the tag
 * when aead is set. On success the records are at body, *records_len bytes long.
 * RR_ERR_CORRUPT for a failed tag or CRC. RR_ERR_CRYPTO when OpenSSL fails, which may clear.
 */
rr_status_t rr_block_open(const rr_block_header_t *h,
                          const uint8_t hdr_bytes[RR_BLOCK_HEADER_BYTES], rr_aead_t *aead,
                          uint8_t *body, size_t *records_len);

#endif
