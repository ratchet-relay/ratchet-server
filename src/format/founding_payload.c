/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/founding_payload.h"

static bool members_ok(const rr_group_members_t *m)
{
	return m->count > 0 && rr_group_members_valid(m) && rr_group_members_voter_count(m) > 0;
}

rr_status_t rr_founding_encode(const rr_founding_t *f, uint8_t *out, size_t *len)
{
	if (!members_ok(&f->members)) {
		return RR_ERR_INVALID;
	}

	memset(out, 0, RR_FOUNDING_FIXED_BYTES);
	out[0] = RR_FOUNDING_VERSION;
	out[1] = f->members.count;
	rr_put_le64(out + 4, f->base_index);
	rr_group_members_encode(&f->members, out + RR_FOUNDING_FIXED_BYTES);
	*len = RR_FOUNDING_FIXED_BYTES + (size_t) f->members.count * RR_GROUP_MEMBER_BYTES;
	return RR_OK;
}

rr_status_t rr_founding_decode(const uint8_t *in, size_t len, rr_founding_t *out)
{
	memset(out, 0, sizeof(*out));

	if (len < RR_FOUNDING_FIXED_BYTES || in[0] != RR_FOUNDING_VERSION || in[2] != 0 || in[3] != 0 ||
	    in[1] > RR_GROUP_MEMBERS_MAX ||
	    len != RR_FOUNDING_FIXED_BYTES + (size_t) in[1] * RR_GROUP_MEMBER_BYTES) {
		return RR_ERR_CORRUPT;
	}

	out->base_index = rr_get_le64(in + 4);

	if (rr_group_members_decode(in + RR_FOUNDING_FIXED_BYTES, in[1], &out->members) != RR_OK ||
	    !members_ok(&out->members)) {
		return RR_ERR_CORRUPT;
	}

	return RR_OK;
}
