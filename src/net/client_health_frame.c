/* SPDX-License-Identifier: Apache-2.0 */

#include <stdbool.h>
#include <string.h>

#include "net_row_internal.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/label.h"
#include "ratchet/net/client_frame.h"

void rr_net_health_encode(uint32_t request_id, uint8_t out[RR_NET_HEALTH_BYTES])
{
	rr_put_le32(out, request_id);
}

rr_status_t rr_net_health_decode(const uint8_t *body, size_t len, uint32_t *request_id)
{
	if (len != RR_NET_HEALTH_BYTES) {
		return RR_ERR_CORRUPT;
	}

	*request_id = rr_get_le32(body);
	return RR_OK;
}

rr_status_t rr_net_health_ok_encode(const rr_net_health_ok_t *m,
                                    uint8_t out[RR_NET_HEALTH_OK_BYTES])
{
	if (m->state > RR_NET_HEALTH_STATE_UNHEALTHY) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	out[4] = m->state;
	memset(out + 5, 0, 3);
	rr_put_le32(out + 8, m->reasons);
	return RR_OK;
}

rr_status_t rr_net_health_ok_decode(const uint8_t *body, size_t len, rr_net_health_ok_t *out)
{
	if (len != RR_NET_HEALTH_OK_BYTES || body[4] > RR_NET_HEALTH_STATE_UNHEALTHY || body[5] != 0 ||
	    body[6] != 0 || body[7] != 0) {
		return RR_ERR_CORRUPT;
	}

	out->request_id = rr_get_le32(body);
	out->state = body[4];
	out->reasons = rr_get_le32(body + 8);
	return RR_OK;
}

static bool tag_seen(const char (*tags)[RR_NET_TAG_MAX + 1], uint8_t n, const char *tag)
{
	for (uint8_t i = 0; i < n; i++) {
		if (strcmp(tags[i], tag) == 0) {
			return true;
		}
	}

	return false;
}

static bool counts_ok(const rr_net_node_health_t *m)
{
	return m->state <= RR_NET_HEALTH_STATE_UNHEALTHY && m->hosted <= RR_NET_MAX_GROUPS_MAX &&
	       m->led_count <= RR_NET_MAX_GROUPS_MAX && m->affected_count <= RR_NET_MAX_GROUPS_MAX &&
	       m->tag_count <= RR_NET_TAGS_MAX;
}

static bool reason_ok(const rr_net_node_health_t *m)
{
	bool not_open = (m->reasons & RR_NET_HEALTH_GROUP_NOT_OPEN) != 0;

	return not_open == (m->affected_count != 0) &&
	       (!not_open || m->state != RR_NET_HEALTH_STATE_OK);
}

/* led is in ascending group id order. */
static bool affected_ok(const rr_net_node_health_t *m, const rr_net_node_led_t *led)
{
	uint32_t prev = 0;
	uint16_t l = 0;

	for (uint16_t i = 0; i < m->affected_count; i++) {
		uint32_t id = m->affected[i];

		if (id <= prev) {
			return false;
		}

		while (l < m->led_count && led[l].group_id < id) {
			l++;
		}

		if (l < m->led_count && led[l].group_id == id) {
			return false;
		}

		prev = id;
	}

	return true;
}

static bool zone_ok(const char *zone, size_t len)
{
	return len == 0 || rr_label_valid(zone, len, RR_NET_ZONE_MAX);
}

rr_status_t rr_net_node_health_encode(const rr_net_node_health_t *m, const rr_net_node_led_t *led,
                                      uint8_t *out, size_t *len)
{
	size_t zn = strnlen(m->zone, RR_NET_ZONE_MAX + 1u);

	if (!counts_ok(m) || !reason_ok(m) || !zone_ok(m->zone, zn)) {
		return RR_ERR_INVALID;
	}

	out[0] = m->state;
	memset(out + 1, 0, 3);
	rr_put_le32(out + 4, m->reasons);
	rr_put_le16(out + 8, m->hosted);
	rr_put_le16(out + 10, m->led_count);
	out[12] = (uint8_t) zn;
	out[13] = m->tag_count;
	rr_put_le16(out + 14, m->affected_count);

	size_t p = RR_NET_NODE_HEALTH_FIXED;
	uint32_t prev = 0;

	for (uint16_t i = 0; i < m->led_count; i++) {
		if (led[i].group_id <= prev || led[i].term == 0) {
			return RR_ERR_INVALID;
		}

		rr_put_le32(out + p, led[i].group_id);
		rr_put_le64(out + p + 4, led[i].term);
		prev = led[i].group_id;
		p += RR_NET_NODE_HEALTH_LED_BYTES;
	}

	if (!affected_ok(m, led)) {
		return RR_ERR_INVALID;
	}

	for (uint16_t i = 0; i < m->affected_count; i++) {
		rr_put_le32(out + p, m->affected[i]);
		p += RR_NET_NODE_HEALTH_AFFECTED_BYTES;
	}

	memcpy(out + p, m->zone, zn);
	p += zn;

	for (uint8_t i = 0; i < m->tag_count; i++) {
		size_t tn = strnlen(m->tags[i], RR_NET_TAG_MAX + 1u);

		if (!rr_label_valid(m->tags[i], tn, RR_NET_TAG_MAX) || tag_seen(m->tags, i, m->tags[i])) {
			return RR_ERR_INVALID;
		}

		out[p] = (uint8_t) tn;
		memcpy(out + p + 1, m->tags[i], tn);
		p += 1u + tn;
	}

	*len = p;
	return RR_OK;
}

rr_status_t rr_net_node_health_decode(const uint8_t *body, size_t len, rr_net_node_health_t *out,
                                      rr_net_node_led_t *led)
{
	if (len < RR_NET_NODE_HEALTH_FIXED || body[1] != 0 || body[2] != 0 || body[3] != 0) {
		return RR_ERR_CORRUPT;
	}

	size_t zn = body[12];

	memset(out, 0, sizeof(*out));
	out->state = body[0];
	out->reasons = rr_get_le32(body + 4);
	out->hosted = rr_get_le16(body + 8);
	out->led_count = rr_get_le16(body + 10);
	out->tag_count = body[13];
	out->affected_count = rr_get_le16(body + 14);

	uint16_t led_count = out->led_count;
	size_t lists = (size_t) led_count * RR_NET_NODE_HEALTH_LED_BYTES +
	               (size_t) out->affected_count * RR_NET_NODE_HEALTH_AFFECTED_BYTES;

	if (!counts_ok(out) || !reason_ok(out) || len - RR_NET_NODE_HEALTH_FIXED < lists + zn) {
		return RR_ERR_CORRUPT;
	}

	size_t p = RR_NET_NODE_HEALTH_FIXED;
	uint32_t prev = 0;

	for (uint16_t i = 0; i < led_count; i++) {
		led[i].group_id = rr_get_le32(body + p);
		led[i].term = rr_get_le64(body + p + 4);

		if (led[i].group_id <= prev || led[i].term == 0) {
			return RR_ERR_CORRUPT;
		}

		prev = led[i].group_id;
		p += RR_NET_NODE_HEALTH_LED_BYTES;
	}

	for (uint16_t i = 0; i < out->affected_count; i++) {
		out->affected[i] = rr_get_le32(body + p);
		p += RR_NET_NODE_HEALTH_AFFECTED_BYTES;
	}

	if (!affected_ok(out, led) || !zone_ok((const char *) (body + p), zn)) {
		return RR_ERR_CORRUPT;
	}

	memcpy(out->zone, body + p, zn);
	p += zn;

	for (uint8_t i = 0; i < out->tag_count; i++) {
		if (len - p < 1 || len - p - 1 < body[p] ||
		    !rr_label_valid((const char *) (body + p + 1), body[p], RR_NET_TAG_MAX)) {
			return RR_ERR_CORRUPT;
		}

		memcpy(out->tags[i], body + p + 1, body[p]);

		if (tag_seen((const char (*)[RR_NET_TAG_MAX + 1]) out->tags, i, out->tags[i])) {
			return RR_ERR_CORRUPT;
		}

		p += 1u + body[p];
	}

	return p == len ? RR_OK : RR_ERR_CORRUPT;
}

void rr_net_node_list_encode(uint32_t request_id, uint8_t out[RR_NET_NODE_LIST_BYTES])
{
	rr_put_le32(out, request_id);
}

rr_status_t rr_net_node_list_decode(const uint8_t *body, size_t len, uint32_t *request_id)
{
	if (len != RR_NET_NODE_LIST_BYTES) {
		return RR_ERR_CORRUPT;
	}

	*request_id = rr_get_le32(body);
	return RR_OK;
}

static bool row_valid(const rr_net_node_row_t *r, size_t host_len)
{
	bool state_ok =
	    r->state <= RR_NET_HEALTH_STATE_UNHEALTHY || r->state == RR_NET_NODE_STATE_UNKNOWN;

	return state_ok && host_len <= RR_NET_HOST_MAX &&
	       (r->flags &
	        ~(RR_NET_NODE_VOTING | RR_NET_NODE_LEADER | RR_NET_NODE_SELF | RR_NET_NODE_READ_ONLY |
	          RR_NET_NODE_FOUNDED | RR_NET_NODE_GROUP_NOT_OPEN)) == 0;
}

rr_status_t rr_net_node_row_put(const rr_net_node_row_t *r, uint8_t *out, size_t *used)
{
	size_t hn = strnlen(r->host, RR_NET_HOST_MAX + 1u);

	if (!row_valid(r, hn)) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, (uint32_t) r->id);
	out[4] = r->flags;
	out[5] = r->state;
	rr_put_le16(out + 6, r->port);
	rr_put_le32(out + 8, r->reasons);
	rr_put_le32(out + 12, r->age_ms);
	out[16] = (uint8_t) hn;
	memcpy(out + RR_NET_NODE_ROW_FIXED, r->host, hn);
	*used = RR_NET_NODE_ROW_FIXED + hn;
	return RR_OK;
}

rr_status_t rr_net_node_row_get(const uint8_t *body, size_t len, rr_net_node_row_t *r, size_t *used)
{
	if (len < RR_NET_NODE_ROW_FIXED) {
		return RR_ERR_CORRUPT;
	}

	size_t hn = body[16];

	memset(r, 0, sizeof(*r));
	r->id = (int32_t) rr_get_le32(body);
	r->flags = body[4];
	r->state = body[5];
	r->port = rr_get_le16(body + 6);
	r->reasons = rr_get_le32(body + 8);
	r->age_ms = rr_get_le32(body + 12);

	if (!row_valid(r, hn) || len - RR_NET_NODE_ROW_FIXED < hn) {
		return RR_ERR_CORRUPT;
	}

	memcpy(r->host, body + RR_NET_NODE_ROW_FIXED, hn);
	*used = RR_NET_NODE_ROW_FIXED + hn;
	return RR_OK;
}

rr_status_t rr_net_node_list_ok_encode(const rr_net_node_list_ok_t *m, uint8_t *out, size_t *len)
{
	size_t p = RR_NET_NODE_LIST_OK_FIXED;

	if (m->count > RR_NET_NODES_MAX) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	rr_put_le32(out + 4, m->count);

	if (rr_net_settings_encode(&m->settings, out + p) != RR_OK) {
		return RR_ERR_INVALID;
	}

	p += RR_NET_SETTINGS_BYTES;

	for (uint32_t i = 0; i < m->count; i++) {
		size_t used = 0;

		if ((m->rows[i].flags & RR_NET_NODE_GROUP_NOT_OPEN) != 0 ||
		    rr_net_node_row_put(&m->rows[i], out + p, &used) != RR_OK) {
			return RR_ERR_INVALID;
		}

		p += used;
	}

	*len = p;
	return RR_OK;
}

rr_status_t rr_net_node_list_ok_decode(const uint8_t *body, size_t len, rr_net_node_list_ok_t *out)
{
	size_t p = RR_NET_NODE_LIST_OK_FIXED;

	if (len < RR_NET_NODE_LIST_OK_FIXED + RR_NET_SETTINGS_BYTES) {
		return RR_ERR_CORRUPT;
	}

	uint32_t count = rr_get_le32(body + 4);

	if (count > RR_NET_NODES_MAX) {
		return RR_ERR_CORRUPT;
	}

	memset(out, 0, sizeof(*out));
	out->request_id = rr_get_le32(body);
	out->count = count;

	if (rr_net_settings_decode(body + p, RR_NET_SETTINGS_BYTES, &out->settings) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	p += RR_NET_SETTINGS_BYTES;

	for (uint32_t i = 0; i < count; i++) {
		size_t used = 0;

		if (rr_net_node_row_get(body + p, len - p, &out->rows[i], &used) != RR_OK ||
		    (out->rows[i].flags & RR_NET_NODE_GROUP_NOT_OPEN) != 0) {
			return RR_ERR_CORRUPT;
		}

		p += used;
	}

	return p == len ? RR_OK : RR_ERR_CORRUPT;
}
