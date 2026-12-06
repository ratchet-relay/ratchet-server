/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/group_payload.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static void three_voters(rr_group_set_t *s)
{
	memset(s, 0, sizeof(*s));
	s->group_id = 2;
	s->base_index = 0x0102030405060708ull;
	s->place.members.ids[0] = 1;
	s->place.members.ids[1] = 2;
	s->place.members.ids[2] = 3;
	s->place.members.count = 3;
	s->place.members.voters = 7;
	s->place.preferred_leader = 2;
}

static void largest(rr_group_set_t *s)
{
	memset(s, 0, sizeof(*s));
	s->group_id = 0xfffffffeu;
	s->base_index = UINT64_MAX;

	for (uint8_t i = 0; i < RR_GROUP_MEMBERS_MAX; i++) {
		s->place.members.ids[i] = 0x7ffffff0u + i;
	}

	s->place.members.count = RR_GROUP_MEMBERS_MAX;
	s->place.members.voters = 0x1f;
	s->place.preferred_leader = 0x7ffffff0u;
	memset(s->place.zone, 'z', RR_ZONE_MAX);
	s->place.tag_count = RR_TAGS_MAX;

	for (uint8_t i = 0; i < RR_TAGS_MAX; i++) {
		memset(s->place.tags[i], 'a' + i, RR_TAG_MAX);
	}
}

static int same(const rr_group_set_t *a, const rr_group_set_t *b)
{
	const rr_group_place_t *p = &a->place;
	const rr_group_place_t *q = &b->place;

	if (a->group_id != b->group_id || a->base_index != b->base_index || p->flags != q->flags ||
	    p->preferred_leader != q->preferred_leader || p->tag_count != q->tag_count ||
	    p->members.count != q->members.count || p->members.voters != q->members.voters ||
	    memcmp(p->members.ids, q->members.ids, sizeof(p->members.ids)) != 0 ||
	    memcmp(p->zone, q->zone, sizeof(p->zone)) != 0) {
		return 0;
	}

	return memcmp(p->tags, q->tags, sizeof(p->tags)) == 0;
}

static int test_round_trip(void)
{
	uint8_t buf[RR_GROUP_SET_MAX_BYTES];
	rr_group_set_t in;
	rr_group_set_t out;
	size_t len = 0;

	three_voters(&in);
	CHECK(rr_group_set_encode(&in, buf, &len) == RR_OK);
	CHECK(len == RR_GROUP_SET_FIXED_BYTES + 3u * RR_GROUP_MEMBER_BYTES);
	CHECK(buf[0] == 1 && buf[1] == 0 && buf[2] == 3 && buf[3] == 0 && buf[4] == 0);
	CHECK(buf[8] == 2 && buf[12] == 2 && buf[16] == 0x08 && buf[23] == 0x01);
	CHECK(buf[24] == 1 && buf[28] == 1 && buf[29] == 2 && buf[33] == 1);
	CHECK(rr_group_set_decode(buf, len, &out) == RR_OK && same(&in, &out));

	largest(&in);
	CHECK(rr_group_set_encode(&in, buf, &len) == RR_OK);
	CHECK(len == RR_GROUP_SET_MAX_BYTES);
	CHECK(rr_group_set_decode(buf, len, &out) == RR_OK && same(&in, &out));

	memset(&in, 0, sizeof(in));
	in.group_id = 3;
	in.place.flags = RR_GROUP_FLAG_ALL_NODES;
	strcpy(in.place.zone, "eu-west-1");
	in.place.tag_count = 2;
	strcpy(in.place.tags[0], "ssd");
	strcpy(in.place.tags[1], "big.mem");
	CHECK(rr_group_set_encode(&in, buf, &len) == RR_OK);
	CHECK(len == RR_GROUP_SET_FIXED_BYTES + 9u + 4u + 8u);
	CHECK(rr_group_set_decode(buf, len, &out) == RR_OK && same(&in, &out));
	return 0;
}

static int refuse(rr_group_set_t *s)
{
	uint8_t buf[RR_GROUP_SET_MAX_BYTES];
	size_t len = 0;

	return rr_group_set_encode(s, buf, &len) == RR_ERR_INVALID;
}

static int test_place_rules(void)
{
	rr_group_set_t s;

	three_voters(&s);
	s.group_id = 0;
	CHECK(refuse(&s));

	three_voters(&s);
	s.place.flags = 2;
	CHECK(refuse(&s));

	three_voters(&s);
	s.place.members.ids[1] = 1;
	CHECK(refuse(&s));

	three_voters(&s);
	s.place.members.ids[0] = 0;
	CHECK(refuse(&s));

	three_voters(&s);
	s.place.members.ids[2] = 0x80000000u;
	CHECK(refuse(&s));

	three_voters(&s);
	s.place.members.voters = 0xf;
	CHECK(refuse(&s));

	three_voters(&s);
	s.place.members.voters = 0;
	CHECK(refuse(&s));

	largest(&s);
	s.place.members.voters = 0x3f;
	CHECK(refuse(&s));

	three_voters(&s);
	s.place.flags = RR_GROUP_FLAG_ALL_NODES;
	s.place.members.voters = 3;
	CHECK(refuse(&s));

	three_voters(&s);
	s.place.members.voters = 3;
	s.place.preferred_leader = 3;
	CHECK(refuse(&s));

	three_voters(&s);
	s.place.preferred_leader = 9;
	CHECK(refuse(&s));

	three_voters(&s);
	strcpy(s.place.zone, "eu west");
	CHECK(refuse(&s));

	three_voters(&s);
	s.place.tag_count = 2;
	strcpy(s.place.tags[0], "ssd");
	strcpy(s.place.tags[1], "ssd");
	CHECK(refuse(&s));

	three_voters(&s);
	s.place.tag_count = 1;
	CHECK(refuse(&s));

	three_voters(&s);
	s.place.tag_count = RR_TAGS_MAX + 1u;
	CHECK(refuse(&s));

	memset(&s, 0, sizeof(s));
	s.group_id = 2;
	s.place.flags = RR_GROUP_FLAG_ALL_NODES;
	s.place.preferred_leader = 4;
	CHECK(!refuse(&s));
	return 0;
}

static int test_decode_refused(void)
{
	uint8_t buf[RR_GROUP_SET_MAX_BYTES];
	uint8_t bad[RR_GROUP_SET_MAX_BYTES];
	rr_group_set_t in;
	rr_group_set_t out;
	size_t len = 0;

	three_voters(&in);
	in.place.tag_count = 1;
	strcpy(in.place.tags[0], "ssd");
	strcpy(in.place.zone, "z1");
	CHECK(rr_group_set_encode(&in, buf, &len) == RR_OK);

	CHECK(rr_group_set_decode(buf, len - 1, &out) == RR_ERR_CORRUPT);
	CHECK(rr_group_set_decode(buf, len + 1, &out) == RR_ERR_CORRUPT);
	CHECK(rr_group_set_decode(buf, RR_GROUP_SET_FIXED_BYTES - 1, &out) == RR_ERR_CORRUPT);

	/* Each byte of the header that has a rule. */
	size_t at[] = {0, 1, 2, 3, 4, 5, 6, 7};
	uint8_t val[] = {2, 2, 17, 65, 9, 1, 1, 1};

	for (size_t i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
		memcpy(bad, buf, len);
		bad[at[i]] = val[i];
		CHECK(rr_group_set_decode(bad, len, &out) == RR_ERR_CORRUPT);
	}

	memcpy(bad, buf, len);
	memset(bad + 8, 0, 4);
	CHECK(rr_group_set_decode(bad, len, &out) == RR_ERR_CORRUPT);

	/* Member flags, then a repeated id, then the zone and the tag bytes. */
	memcpy(bad, buf, len);
	bad[28] = 2;
	CHECK(rr_group_set_decode(bad, len, &out) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	bad[29] = 1;
	CHECK(rr_group_set_decode(bad, len, &out) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	bad[39] = '\0';
	CHECK(rr_group_set_decode(bad, len, &out) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	bad[41] = 0;
	CHECK(rr_group_set_decode(bad, len, &out) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	bad[42] = '/';
	CHECK(rr_group_set_decode(bad, len, &out) == RR_ERR_CORRUPT);
	memcpy(bad, buf, len);
	bad[41] = 4;
	CHECK(rr_group_set_decode(bad, len, &out) == RR_ERR_CORRUPT);

	CHECK(rr_group_set_decode(buf, len, &out) == RR_OK);
	return 0;
}

static int test_members_edit(void)
{
	rr_group_members_t m = {0};

	CHECK(rr_group_members_put(&m, 5, true) == RR_OK);
	CHECK(rr_group_members_put(&m, 2, false) == RR_OK);
	CHECK(rr_group_members_put(&m, 9, true) == RR_OK);
	CHECK(rr_group_members_put(&m, 7, false) == RR_OK);
	CHECK(m.count == 4 && m.ids[0] == 2 && m.ids[1] == 5 && m.ids[2] == 7 && m.ids[3] == 9);
	CHECK(m.voters == 0xa && rr_group_members_voter_count(&m) == 2);
	CHECK(rr_group_members_votes(&m, 5) && !rr_group_members_votes(&m, 7));
	CHECK(rr_group_members_put(&m, 7, true) == RR_OK && m.voters == 0xe && m.count == 4);
	CHECK(rr_group_members_put(&m, 0, true) == RR_ERR_INVALID);
	CHECK(rr_group_members_put(&m, 0x80000000u, true) == RR_ERR_INVALID);

	rr_group_members_remove(&m, 5);
	CHECK(m.count == 3 && m.ids[0] == 2 && m.ids[1] == 7 && m.ids[2] == 9 && m.voters == 6);
	rr_group_members_remove(&m, 4);
	CHECK(m.count == 3 && rr_group_members_valid(&m));
	CHECK(rr_group_members_find(&m, 9) == 2 && rr_group_members_find(&m, 1) == -1);

	for (uint32_t id = 100; m.count < RR_GROUP_MEMBERS_MAX; id++) {
		CHECK(rr_group_members_put(&m, id, false) == RR_OK);
	}

	CHECK(rr_group_members_put(&m, 1, false) == RR_ERR_LIMIT);
	CHECK(rr_group_members_put(&m, 9, false) == RR_OK && rr_group_members_voter_count(&m) == 1);
	return 0;
}

int main(void)
{
	if (test_round_trip() != 0 || test_place_rules() != 0 || test_decode_refused() != 0 ||
	    test_members_edit() != 0) {
		return 1;
	}

	printf("group_payload: ok\n");
	return 0;
}
