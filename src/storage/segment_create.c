/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/macros.h"
#include "storage_segment_internal.h"

rr_status_t rr_segment_create(const rr_segment_config_t *cfg, rr_segment_t **out)
{
	if (cfg == NULL || cfg->path == NULL || out == NULL) {
		return RR_ERR_INVALID;
	}

	rr_segment_t *seg = NULL;
	uint8_t dek[RR_KEY_BYTES] = {0};
	uint8_t raw[RR_FILE_HEADER_BYTES];
	bool created = false;
	rr_status_t st = rr_segment_alloc(cfg->block_bytes, &seg);

	if (st != RR_OK) {
		return st;
	}

	seg->hdr.type = RR_FILE_TYPE_SEGMENT;
	seg->hdr.group_id = cfg->group_id;
	seg->hdr.file_id = cfg->segment_id;
	seg->hdr.base_offset = cfg->base_offset;
	seg->hdr.partition_map_version = cfg->partition_map_version;
	seg->hdr.topic_id = cfg->topic_id;

	if (cfg->kek != NULL) {
		seg->hdr.flags = RR_FILE_FLAG_ENCRYPTED;
		st = rr_crypto_random(dek, sizeof(dek));

		if (st == RR_OK) {
			st = rr_crypto_wrap_key(cfg->kek, dek, seg->hdr.wrapped_dek);
		}

		if (st == RR_OK) {
			st = rr_aead_create(dek, &seg->aead);
		}

		if (st != RR_OK) {
			goto cleanup;
		}
	}

	st = rr_file_open(cfg->path, RR_FILE_READ | RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL,
	                  &seg->file);

	if (st != RR_OK) {
		goto cleanup;
	}

	created = true;
	rr_file_header_encode(&seg->hdr, raw);
	st = rr_file_pwrite(&seg->file, raw, sizeof(raw), 0);

	if (st != RR_OK) {
		goto cleanup;
	}

	seg->write_pos = RR_FILE_HEADER_BYTES;
	seg->next_offset = cfg->base_offset;
	seg->dirty = true;
	*out = seg;
	seg = NULL;

cleanup:
	rr_crypto_cleanse(dek, sizeof(dek));
	rr_segment_close(seg);

	if (st != RR_OK && created) {
		rr_status_t ust = rr_file_unlink(cfg->path);

		RR_UNUSED(ust);
	}

	return st;
}
