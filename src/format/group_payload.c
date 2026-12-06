/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/label.h"
#include "ratchet/format/group_payload.h"

#define ID_MAX 0x7fffffffu

bool rr_group_members_valid(const rr_group_members_t *m)
{
	if (m->count > RR_GROUP_MEMBERS_MAX || (m->voters >> m->count) != 0) {
		return false;
	}

	for (uint8_t i = 0; i < m->count; i++) {
		if (m->ids[i] == 0 || m->ids[i] > ID_MAX || (i > 0 && m->ids[i] <= m->ids[i - 1])) {
			return false;
		}
	}

	return true;
}

unsigned rr_group_members_voter_count(const rr_group_members_t *m)
{
	unsigned n = 0;

	for (uint8_t i = 0; i < m->count; i++) {
		n += (m->voters >> i) & 1u;
	}

	return n;
}

int rr_group_members_find(const rr_group_members_t *m, uint32_t id)
{
	int lo = 0;
	int hi = (int) m->count - 1;

	while (lo <= hi) {
		int mid = lo + (hi - lo) / 2;

		if (m->ids[mid] == id) {
			return mid;
		}

		if (m->ids[mid] < id) {
			lo = mid + 1;
		} else {
			hi = mid - 1;
		}
	}

	return -1;
}

bool rr_group_members_votes(const rr_group_members_t *m, uint32_t id)
{
	int at = rr_group_members_find(m, id);

	return at >= 0 && ((m->voters >> at) & 1u) != 0;
}

rr_status_t rr_group_members_put(rr_group_members_t *m, uint32_t id, bool voter)
{
	if (id == 0 || id > ID_MAX) {
		return RR_ERR_INVALID;
	}

	int at = rr_group_members_find(m, id);

	if (at < 0) {
		if (m->count >= RR_GROUP_MEMBERS_MAX) {
			return RR_ERR_LIMIT;
		}

		uint8_t pos = 0;

		while (pos < m->count && m->ids[pos] < id) {
			pos++;
		}

		uint16_t low = (uint16_t) (m->voters & ((1u << pos) - 1u));
		uint16_t high = (uint16_t) ((m->voters >> pos) << (pos + 1u));

		memmove(&m->ids[pos + 1], &m->ids[pos], (size_t) (m->count - pos) * sizeof(m->ids[0]));
		m->ids[pos] = id;
		m->voters = (uint16_t) (low | high);
		m->count++;
		at = pos;
	}

	uint16_t bit = (uint16_t) (1u << at);

	m->voters = voter ? (uint16_t) (m->voters | bit) : (uint16_t) (m->voters & ~bit);
	return RR_OK;
}

void rr_group_members_remove(rr_group_members_t *m, uint32_t id)
{
	int at = rr_group_members_find(m, id);

	if (at < 0) {
		return;
	}

	uint16_t low = (uint16_t) (m->voters & ((1u << at) - 1u));
	uint16_t high = (uint16_t) ((m->voters >> (at + 1)) << at);

	memmove(&m->ids[at], &m->ids[at + 1], (size_t) (m->count - at - 1) * sizeof(m->ids[0]));
	m->voters = (uint16_t) (low | high);
	m->count--;
	m->ids[m->count] = 0;
}

void rr_group_members_encode(const rr_group_members_t *m, uint8_t *out)
{
	for (uint8_t i = 0; i < m->count; i++) {
		rr_put_le32(out, m->ids[i]);
		out[4] = (uint8_t) ((m->voters >> i) & 1u);
		out += RR_GROUP_MEMBER_BYTES;
	}
}

rr_status_t rr_group_members_decode(const uint8_t *in, uint8_t count, rr_group_members_t *out)
{
	memset(out, 0, sizeof(*out));

	if (count > RR_GROUP_MEMBERS_MAX) {
		return RR_ERR_CORRUPT;
	}

	for (uint8_t i = 0; i < count; i++) {
		if ((in[4] & ~RR_GROUP_MEMBER_VOTER) != 0) {
			return RR_ERR_CORRUPT;
		}

		out->ids[i] = rr_get_le32(in);
		out->voters = (uint16_t) (out->voters | ((in[4] & 1u) << i));
		in += RR_GROUP_MEMBER_BYTES;
	}

	out->count = count;
	return rr_group_members_valid(out) ? RR_OK : RR_ERR_CORRUPT;
}

static bool tags_valid(const rr_group_place_t *p)
{
	if (p->tag_count > RR_TAGS_MAX) {
		return false;
	}

	for (uint8_t i = 0; i < p->tag_count; i++) {
		size_t n = strnlen(p->tags[i], RR_TAG_MAX + 1u);

		if (!rr_label_valid(p->tags[i], n, RR_TAG_MAX)) {
			return false;
		}

		for (uint8_t j = 0; j < i; j++) {
			if (strcmp(p->tags[i], p->tags[j]) == 0) {
				return false;
			}
		}
	}

	return true;
}

bool rr_group_place_valid(const rr_group_place_t *p)
{
	const rr_group_members_t *m = &p->members;
	bool all_nodes = (p->flags & RR_GROUP_FLAG_ALL_NODES) != 0;
	size_t zone = strnlen(p->zone, RR_ZONE_MAX + 1u);

	if ((p->flags & ~RR_GROUP_FLAG_ALL_NODES) != 0 || !rr_group_members_valid(m)) {
		return false;
	}

	unsigned voters = rr_group_members_voter_count(m);

	if (voters > RR_GROUP_VOTERS_MAX || (voters == 0 && !all_nodes) ||
	    (all_nodes && voters != m->count)) {
		return false;
	}

	if ((zone != 0 && !rr_label_valid(p->zone, zone, RR_ZONE_MAX)) || !tags_valid(p)) {
		return false;
	}

	return p->preferred_leader == 0 || rr_group_members_votes(m, p->preferred_leader) ||
	       (all_nodes && voters == 0 && p->preferred_leader <= ID_MAX);
}

void rr_group_place_effective(const rr_group_place_t *p, const rr_group_members_t *cluster,
                              rr_group_members_t *out)
{
	if ((p->flags & RR_GROUP_FLAG_ALL_NODES) == 0) {
		*out = p->members;
		return;
	}

	*out = *cluster;

	if (p->members.voters != 0) {
		out->voters = 0;

		for (uint8_t i = 0; i < out->count; i++) {
			bool votes = rr_group_members_votes(&p->members, out->ids[i]);

			out->voters = (uint16_t) (out->voters | ((votes ? 1u : 0u) << i));
		}
	}
}

size_t rr_group_place_tail_bytes(const rr_group_place_t *p)
{
	size_t n = (size_t) p->members.count * RR_GROUP_MEMBER_BYTES + strlen(p->zone);

	for (uint8_t i = 0; i < p->tag_count; i++) {
		n += 1u + strlen(p->tags[i]);
	}

	return n;
}

void rr_group_place_tail_encode(const rr_group_place_t *p, uint8_t *out)
{
	size_t zone = strlen(p->zone);

	rr_group_members_encode(&p->members, out);
	out += (size_t) p->members.count * RR_GROUP_MEMBER_BYTES;
	memcpy(out, p->zone, zone);
	out += zone;

	for (uint8_t i = 0; i < p->tag_count; i++) {
		size_t n = strlen(p->tags[i]);

		out[0] = (uint8_t) n;
		memcpy(out + 1, p->tags[i], n);
		out += 1u + n;
	}
}

rr_status_t rr_group_place_tail_decode(const uint8_t *in, size_t len, uint8_t member_count,
                                       uint8_t zone_len, uint8_t tag_count, rr_group_place_t *p,
                                       size_t *used)
{
	size_t members = (size_t) member_count * RR_GROUP_MEMBER_BYTES;
	size_t pos = members + zone_len;

	if (member_count > RR_GROUP_MEMBERS_MAX || zone_len > RR_ZONE_MAX || tag_count > RR_TAGS_MAX ||
	    len < pos) {
		return RR_ERR_CORRUPT;
	}

	if (rr_group_members_decode(in, member_count, &p->members) != RR_OK ||
	    (zone_len != 0 && !rr_label_valid((const char *) (in + members), zone_len, RR_ZONE_MAX))) {
		return RR_ERR_CORRUPT;
	}

	memset(p->zone, 0, sizeof(p->zone));
	memcpy(p->zone, in + members, zone_len);
	memset(p->tags, 0, sizeof(p->tags));
	p->tag_count = tag_count;

	for (uint8_t i = 0; i < tag_count; i++) {
		if (len - pos < 1u || len - pos - 1u < in[pos] ||
		    !rr_label_valid((const char *) (in + pos + 1), in[pos], RR_TAG_MAX)) {
			return RR_ERR_CORRUPT;
		}

		memcpy(p->tags[i], in + pos + 1, in[pos]);
		pos += 1u + in[pos];
	}

	*used = pos;
	return RR_OK;
}

rr_status_t rr_group_set_encode(const rr_group_set_t *s, uint8_t *out, size_t *len)
{
	const rr_group_place_t *p = &s->place;

	if (s->group_id == 0 || !rr_group_place_valid(p)) {
		return RR_ERR_INVALID;
	}

	memset(out, 0, RR_GROUP_SET_FIXED_BYTES);
	out[0] = RR_GROUP_SET_VERSION;
	out[1] = p->flags;
	out[2] = p->members.count;
	out[3] = (uint8_t) strlen(p->zone);
	out[4] = p->tag_count;
	rr_put_le32(out + 8, s->group_id);
	rr_put_le32(out + 12, p->preferred_leader);
	rr_put_le64(out + 16, s->base_index);
	rr_group_place_tail_encode(p, out + RR_GROUP_SET_FIXED_BYTES);
	*len = RR_GROUP_SET_FIXED_BYTES + rr_group_place_tail_bytes(p);
	return RR_OK;
}

rr_status_t rr_group_set_decode(const uint8_t *in, size_t len, rr_group_set_t *out)
{
	size_t used = 0;

	memset(out, 0, sizeof(*out));

	if (len < RR_GROUP_SET_FIXED_BYTES || in[0] != RR_GROUP_SET_VERSION || in[5] != 0 ||
	    in[6] != 0 || in[7] != 0 || rr_get_le32(in + 8) == 0) {
		return RR_ERR_CORRUPT;
	}

	out->group_id = rr_get_le32(in + 8);
	out->base_index = rr_get_le64(in + 16);
	out->place.flags = in[1];
	out->place.preferred_leader = rr_get_le32(in + 12);

	if (rr_group_place_tail_decode(in + RR_GROUP_SET_FIXED_BYTES, len - RR_GROUP_SET_FIXED_BYTES,
	                               in[2], in[3], in[4], &out->place, &used) != RR_OK ||
	    used != len - RR_GROUP_SET_FIXED_BYTES || !rr_group_place_valid(&out->place)) {
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}
