/* SPDX-License-Identifier: AGPL-3.0-only */

#include "storage_scan_internal.h"

rr_status_t rr_block_load_header(const rr_file_t *file, const uint8_t *kek, rr_file_header_t *hdr,
                                 rr_aead_t **aead)
{
	uint8_t raw[RR_FILE_HEADER_BYTES];
	size_t n = 0;
	rr_status_t st = rr_file_pread(file, raw, sizeof(raw), 0, &n);

	if (st != RR_OK) {
		return st;
	}

	if (n < sizeof(raw)) {
		return RR_ERR_CORRUPT;
	}

	st = rr_file_header_decode(raw, hdr);

	if (st != RR_OK) {
		return st;
	}

	bool encrypted = (hdr->flags & RR_FILE_FLAG_ENCRYPTED) != 0;

	if (encrypted != (kek != NULL)) {
		return RR_ERR_INVALID;
	}

	*aead = NULL;

	if (!encrypted) {
		return RR_OK;
	}

	uint8_t dek[RR_KEY_BYTES];

	st = rr_crypto_unwrap_key(kek, hdr->wrapped_dek, dek);

	if (st == RR_OK) {
		st = rr_aead_create(dek, aead);
	}

	rr_crypto_cleanse(dek, sizeof(dek));
	return st;
}
