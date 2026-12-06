/* SPDX-License-Identifier: Apache-2.0 */

#include <stddef.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/net/protocol.h"

typedef struct setting_row {
	uint16_t id;
	size_t offset;
	uint64_t min;
	uint64_t max;
	uint64_t def;
} setting_row_t;

/* One row per setting: a new setting adds a field, a key id, a range and a row here. */
static const setting_row_t rows[RR_NET_SETTINGS_COUNT] = {
    {RR_NET_SETTING_MAX_FRAME_BYTES, offsetof(rr_net_settings_t, max_frame_bytes),
	 RR_NET_MAX_FRAME_BYTES_MIN, RR_NET_MAX_FRAME_BYTES_MAX, RR_NET_MAX_FRAME_BYTES_DEFAULT},
    {RR_NET_SETTING_MAX_INFLIGHT_APPENDS, offsetof(rr_net_settings_t, max_inflight_appends),
	 RR_NET_MAX_INFLIGHT_APPENDS_MIN, RR_NET_MAX_INFLIGHT_APPENDS_MAX,
	 RR_NET_MAX_INFLIGHT_APPENDS_DEFAULT},
    {RR_NET_SETTING_MIN_VOTERS, offsetof(rr_net_settings_t, min_voters), RR_NET_MIN_VOTERS_MIN,
	 RR_NET_MIN_VOTERS_MAX, RR_NET_MIN_VOTERS_DEFAULT},
    {RR_NET_SETTING_MAX_GROUPS, offsetof(rr_net_settings_t, max_groups), RR_NET_MAX_GROUPS_MIN,
	 RR_NET_MAX_GROUPS_MAX, RR_NET_MAX_GROUPS_DEFAULT},
};

static uint64_t field_get(const rr_net_settings_t *s, const setting_row_t *r)
{
	uint64_t v;

	memcpy(&v, (const char *) s + r->offset, sizeof(v));
	return v;
}

static void field_set(rr_net_settings_t *s, const setting_row_t *r, uint64_t v)
{
	memcpy((char *) s + r->offset, &v, sizeof(v));
}

void rr_net_settings_default(rr_net_settings_t *s)
{
	memset(s, 0, sizeof(*s));

	for (size_t i = 0; i < RR_NET_SETTINGS_COUNT; i++) {
		field_set(s, &rows[i], rows[i].def);
	}
}

rr_status_t rr_net_settings_set(rr_net_settings_t *s, uint16_t key, uint64_t value)
{
	for (size_t i = 0; i < RR_NET_SETTINGS_COUNT; i++) {
		if (rows[i].id == key) {
			if (value < rows[i].min || value > rows[i].max) {
				return RR_ERR_INVALID;
			}

			field_set(s, &rows[i], value);
			return RR_OK;
		}
	}

	return RR_ERR_INVALID;
}

rr_status_t rr_net_settings_entry(const rr_net_settings_t *s, size_t index, uint16_t *key,
                                  uint64_t *value)
{
	if (index >= RR_NET_SETTINGS_COUNT) {
		return RR_ERR_INVALID;
	}

	*key = rows[index].id;
	*value = field_get(s, &rows[index]);
	return RR_OK;
}

rr_status_t rr_net_settings_encode(const rr_net_settings_t *s, uint8_t out[RR_NET_SETTINGS_BYTES])
{
	uint8_t *p = out;

	*p++ = (uint8_t) RR_NET_SETTINGS_COUNT;

	for (size_t i = 0; i < RR_NET_SETTINGS_COUNT; i++) {
		uint64_t v = field_get(s, &rows[i]);

		if (v < rows[i].min || v > rows[i].max) {
			return RR_ERR_INVALID;
		}

		rr_put_le16(p, rows[i].id);
		rr_put_le64(p + 2, v);
		p += RR_NET_SETTING_ENTRY_BYTES;
	}

	return RR_OK;
}

rr_status_t rr_net_settings_decode(const uint8_t *body, size_t len, rr_net_settings_t *out)
{
	unsigned seen = 0;

	if (len != RR_NET_SETTINGS_BYTES || body[0] != RR_NET_SETTINGS_COUNT) {
		return RR_ERR_CORRUPT;
	}

	memset(out, 0, sizeof(*out));

	for (size_t i = 0; i < RR_NET_SETTINGS_COUNT; i++) {
		const uint8_t *e = body + 1 + i * RR_NET_SETTING_ENTRY_BYTES;
		uint16_t id = rr_get_le16(e);
		uint64_t v = rr_get_le64(e + 2);
		size_t k = 0;

		while (k < RR_NET_SETTINGS_COUNT && rows[k].id != id) {
			k++;
		}

		if (k == RR_NET_SETTINGS_COUNT || (seen & (1u << k)) != 0 || v < rows[k].min ||
		    v > rows[k].max) {
			return RR_ERR_CORRUPT;
		}

		seen |= 1u << k;
		field_set(out, &rows[k], v);
	}

	return RR_OK;
}

void rr_net_setting_set_encode(uint32_t request_id, uint16_t key, uint64_t value,
                               uint8_t out[RR_NET_SETTING_SET_BYTES])
{
	rr_put_le32(out, request_id);
	rr_put_le16(out + 4, key);
	rr_put_le64(out + 6, value);
}

rr_status_t rr_net_setting_set_decode(const uint8_t *body, size_t len, uint32_t *request_id,
                                      uint16_t *key, uint64_t *value)
{
	if (len != RR_NET_SETTING_SET_BYTES || rr_get_le16(body + 4) == 0) {
		return RR_ERR_CORRUPT;
	}

	*request_id = rr_get_le32(body);
	*key = rr_get_le16(body + 4);
	*value = rr_get_le64(body + 6);
	return RR_OK;
}

void rr_net_setting_ok_encode(uint32_t request_id, uint8_t flags,
                              uint8_t out[RR_NET_SETTING_OK_BYTES])
{
	rr_put_le32(out, request_id);
	out[4] = flags;
}

rr_status_t rr_net_setting_ok_decode(const uint8_t *body, size_t len, uint32_t *request_id,
                                     uint8_t *flags)
{
	if (len != RR_NET_SETTING_OK_BYTES || (body[4] & ~RR_NET_SETTING_OK_RESTART) != 0) {
		return RR_ERR_CORRUPT;
	}

	*request_id = rr_get_le32(body);
	*flags = body[4];
	return RR_OK;
}
