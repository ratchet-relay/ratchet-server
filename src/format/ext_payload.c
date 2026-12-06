/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/ext_payload.h"

bool rr_ext_name_valid(const char *name)
{
	size_t len = strnlen(name, RR_EXT_NAME_BYTES);

	if (len == 0 || len >= RR_EXT_NAME_BYTES) {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		bool ok = (name[i] >= 'a' && name[i] <= 'z') || (name[i] >= '0' && name[i] <= '9') ||
		          name[i] == '_';

		if (!ok) {
			return false;
		}
	}

	return true;
}

static rr_status_t check_names(const rr_topic_ext_t *exts, size_t count, uint8_t allowed)
{
	if (count > RR_TOPIC_EXTS_MAX) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < count; i++) {
		if (!rr_ext_name_valid(exts[i].name) || (exts[i].flags & ~allowed) != 0) {
			return RR_ERR_INVALID;
		}

		for (size_t j = 0; j < i; j++) {
			if (strcmp(exts[i].name, exts[j].name) == 0) {
				return RR_ERR_INVALID;
			}
		}
	}

	return RR_OK;
}

rr_status_t rr_topic_exts_check(const rr_topic_ext_t *exts, size_t count)
{
	return check_names(exts, count, RR_TOPIC_EXT_APPLY_HOOKS);
}

rr_status_t rr_ext_change_check(const rr_ext_change_t *c)
{
	if (c->topic_id == 0 || c->expected_version == 0 ||
	    memchr(c->topic_name, '\0', sizeof(c->topic_name)) == NULL ||
	    !rr_topic_name_valid(c->topic_name) || c->count > RR_TOPIC_EXTS_MAX) {
		return RR_ERR_INVALID;
	}

	rr_topic_ext_t names[RR_TOPIC_EXTS_MAX];
	uint64_t blob_total = 0;

	for (size_t i = 0; i < c->count; i++) {
		const rr_ext_row_t *r = &c->rows[i];

		names[i] = r->ext;
		names[i].flags = (uint8_t) (r->ext.flags & RR_TOPIC_EXT_APPLY_HOOKS);

		if ((r->ext.flags & ~(RR_TOPIC_EXT_APPLY_HOOKS | RR_TOPIC_EXT_KEEP_BLOB)) != 0 ||
		    ((r->ext.flags & RR_TOPIC_EXT_KEEP_BLOB) != 0 && r->blob_len != 0) ||
		    (r->blob_len != 0 && r->blob == NULL)) {
			return RR_ERR_INVALID;
		}

		blob_total += r->blob_len;
	}

	if (blob_total > RR_EXT_BLOB_MAX_BYTES) {
		return RR_ERR_INVALID;
	}

	return check_names(names, c->count, RR_TOPIC_EXT_APPLY_HOOKS);
}

size_t rr_ext_change_size(const rr_ext_change_t *c)
{
	if (rr_ext_change_check(c) != RR_OK) {
		return 0;
	}

	size_t total = RR_EXT_HEAD_BYTES + strlen(c->topic_name);

	for (size_t i = 0; i < c->count; i++) {
		total += RR_EXT_ROW_BYTES + strlen(c->rows[i].ext.name) + c->rows[i].blob_len;
	}

	return total;
}

rr_status_t rr_ext_change_encode(const rr_ext_change_t *c, uint8_t *out, size_t *len)
{
	if (rr_ext_change_check(c) != RR_OK) {
		return RR_ERR_INVALID;
	}

	size_t n = strlen(c->topic_name);
	uint8_t *p = out;

	memset(p, 0, RR_EXT_HEAD_BYTES);
	p[0] = RR_EXT_PAYLOAD_VERSION;
	p[1] = (uint8_t) c->count;
	rr_put_le32(p + 4, c->topic_id);
	rr_put_le32(p + 8, c->expected_version);
	rr_put_le32(p + 12, (uint32_t) n);
	p += RR_EXT_HEAD_BYTES;
	memcpy(p, c->topic_name, n);
	p += n;

	for (size_t i = 0; i < c->count; i++) {
		const rr_ext_row_t *r = &c->rows[i];
		size_t name_len = strlen(r->ext.name);

		memset(p, 0, RR_EXT_ROW_BYTES);
		p[0] = r->ext.flags;
		p[1] = (uint8_t) name_len;
		rr_put_le32(p + 4, r->blob_len);
		p += RR_EXT_ROW_BYTES;
		memcpy(p, r->ext.name, name_len);
		p += name_len;

		if (r->blob_len != 0) {
			memcpy(p, r->blob, r->blob_len);
			p += r->blob_len;
		}
	}

	*len = (size_t) (p - out);
	return RR_OK;
}

rr_status_t rr_ext_change_decode(const uint8_t *in, size_t len, rr_ext_change_t *out)
{
	if (len < RR_EXT_HEAD_BYTES || in[0] != RR_EXT_PAYLOAD_VERSION || in[1] > RR_TOPIC_EXTS_MAX ||
	    rr_get_le16(in + 2) != 0) {
		return RR_ERR_CORRUPT;
	}

	rr_ext_change_t c;
	uint32_t n = rr_get_le32(in + 12);
	size_t pos = RR_EXT_HEAD_BYTES;

	memset(&c, 0, sizeof(c));
	c.topic_id = rr_get_le32(in + 4);
	c.expected_version = rr_get_le32(in + 8);
	c.count = in[1];

	if (n == 0 || n >= RR_TOPIC_NAME_MAX || len - pos < n) {
		return RR_ERR_CORRUPT;
	}

	memcpy(c.topic_name, in + pos, n);
	pos += n;

	for (size_t i = 0; i < c.count; i++) {
		if (len - pos < RR_EXT_ROW_BYTES) {
			return RR_ERR_CORRUPT;
		}

		const uint8_t *r = in + pos;
		size_t name_len = r[1];
		uint32_t blob_len = rr_get_le32(r + 4);

		pos += RR_EXT_ROW_BYTES;

		if (rr_get_le16(r + 2) != 0 || name_len == 0 || name_len >= RR_EXT_NAME_BYTES ||
		    len - pos < name_len || len - pos - name_len < blob_len ||
		    blob_len > RR_EXT_BLOB_MAX_BYTES) {
			return RR_ERR_CORRUPT;
		}

		c.rows[i].ext.flags = r[0];
		memcpy(c.rows[i].ext.name, in + pos, name_len);
		pos += name_len;
		c.rows[i].blob_len = blob_len;
		c.rows[i].blob = blob_len != 0 ? in + pos : NULL;
		pos += blob_len;
	}

	if (pos != len || rr_ext_change_check(&c) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	*out = c;
	return RR_OK;
}
