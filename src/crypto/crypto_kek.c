/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/core/macros.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/platform/file.h"

#define GROUP_OTHER_BITS 077u

rr_status_t rr_crypto_load_kek(const char *path, uint8_t kek[RR_KEY_BYTES])
{
	rr_file_t f;
	rr_file_info_t info;
	uint8_t tmp[RR_KEY_BYTES];
	size_t n = 0;
	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_info(&f, &info);

	if (st == RR_OK && (!info.regular || info.size != RR_KEY_BYTES)) {
		st = RR_ERR_INVALID;
	}

	if (st == RR_OK && (info.mode & GROUP_OTHER_BITS) != 0) {
		st = RR_ERR_DENIED;
	}

	if (st == RR_OK) {
		st = rr_file_pread(&f, tmp, sizeof(tmp), 0, &n);
	}

	if (st == RR_OK && n != sizeof(tmp)) {
		st = RR_ERR_INVALID;
	}

	if (st == RR_OK) {
		for (size_t i = 0; i < RR_KEY_BYTES; i++) {
			kek[i] = tmp[i];
		}
	}

	rr_crypto_cleanse(tmp, sizeof(tmp));
	rr_file_close(&f);
	return st;
}

rr_status_t rr_crypto_create_kek(const char *path)
{
	uint8_t key[RR_KEY_BYTES];
	rr_file_t f;
	rr_status_t st = rr_crypto_random(key, sizeof(key));

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f);

	if (st == RR_OK) {
		st = rr_file_pwrite(&f, key, sizeof(key), 0);

		if (st == RR_OK) {
			st = rr_file_sync(&f);
		}

		rr_file_close(&f);

		if (st != RR_OK) {
			rr_status_t ust = rr_file_unlink(path);

			RR_UNUSED(ust);
		}
	}

	rr_crypto_cleanse(key, sizeof(key));
	return st;
}
