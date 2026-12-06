/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/ext_payload.h"
#include "ratchet/format/extfile_payload.h"

bool rr_extfile_name_valid(const char *name)
{
	size_t len = strnlen(name, RR_EXTFILE_NAME_MAX + 1u);

	if (len == 0 || len > RR_EXTFILE_NAME_MAX || name[0] == '.') {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		bool ok = (name[i] >= 'a' && name[i] <= 'z') || (name[i] >= '0' && name[i] <= '9') ||
		          name[i] == '_' || name[i] == '-' || name[i] == '.';

		if (!ok) {
			return false;
		}
	}

	return true;
}

rr_status_t rr_extfile_change_check(const rr_extfile_change_t *c)
{
	if ((c->op != RR_EXTFILE_OP_WRITE && c->op != RR_EXTFILE_OP_REMOVE) ||
	    memchr(c->ext, '\0', sizeof(c->ext)) == NULL || !rr_ext_name_valid(c->ext) ||
	    memchr(c->name, '\0', sizeof(c->name)) == NULL || !rr_extfile_name_valid(c->name) ||
	    c->len > RR_EXTFILE_MAX_BYTES || (c->len != 0 && c->data == NULL) ||
	    (c->op == RR_EXTFILE_OP_REMOVE && c->len != 0)) {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

size_t rr_extfile_change_size(const rr_extfile_change_t *c)
{
	if (rr_extfile_change_check(c) != RR_OK) {
		return 0;
	}

	return RR_EXTFILE_HEAD_BYTES + strlen(c->ext) + strlen(c->name) + c->len;
}

rr_status_t rr_extfile_change_encode(const rr_extfile_change_t *c, uint8_t *out, size_t *len)
{
	size_t size = rr_extfile_change_size(c);

	if (size == 0) {
		return RR_ERR_INVALID;
	}

	size_t ext_len = strlen(c->ext);
	size_t name_len = strlen(c->name);

	out[0] = (uint8_t) RR_EXTFILE_VERSION;
	out[1] = c->op;
	out[2] = (uint8_t) ext_len;
	out[3] = (uint8_t) name_len;
	rr_put_le32(out + 4, c->expected_version);
	rr_put_le32(out + 8, c->len);
	memcpy(out + RR_EXTFILE_HEAD_BYTES, c->ext, ext_len);
	memcpy(out + RR_EXTFILE_HEAD_BYTES + ext_len, c->name, name_len);

	if (c->len != 0) {
		memcpy(out + RR_EXTFILE_HEAD_BYTES + ext_len + name_len, c->data, c->len);
	}

	*len = size;
	return RR_OK;
}

rr_status_t rr_extfile_change_decode(const uint8_t *in, size_t len, rr_extfile_change_t *out)
{
	if (len < RR_EXTFILE_HEAD_BYTES || in[0] != RR_EXTFILE_VERSION) {
		return RR_ERR_CORRUPT;
	}

	size_t ext_len = in[2];
	size_t name_len = in[3];
	uint32_t data_len = rr_get_le32(in + 8);

	if (ext_len == 0 || ext_len >= sizeof(out->ext) || name_len == 0 ||
	    name_len > RR_EXTFILE_NAME_MAX || data_len > RR_EXTFILE_MAX_BYTES ||
	    len != RR_EXTFILE_HEAD_BYTES + ext_len + name_len + (size_t) data_len) {
		return RR_ERR_CORRUPT;
	}

	memset(out, 0, sizeof(*out));
	out->op = in[1];
	out->expected_version = rr_get_le32(in + 4);
	memcpy(out->ext, in + RR_EXTFILE_HEAD_BYTES, ext_len);
	memcpy(out->name, in + RR_EXTFILE_HEAD_BYTES + ext_len, name_len);
	out->len = data_len;
	out->data = data_len != 0 ? in + RR_EXTFILE_HEAD_BYTES + ext_len + name_len : NULL;
	return rr_extfile_change_check(out) == RR_OK ? RR_OK : RR_ERR_CORRUPT;
}
