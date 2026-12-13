/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdbool.h>
#include <string.h>

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/net/peer_members_frame.h"

_Static_assert(RR_NET_MEMBERS_MAX == RR_CONSENSUS_MEMBERS_MAX, "one member limit for every layer");
_Static_assert(RR_NET_HOST_MAX == RR_NODE_HOST_MAX, "one host limit for every layer");
_Static_assert(RR_NET_MEMBERS_BODY_MAX <= RR_NET_AUX_BODY_MAX, "an answer fits an aux frame");

static bool host_char_ok(char ch)
{
	return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
	       ch == '.' || ch == '-' || ch == ':' || ch == '[' || ch == ']' || ch == '_';
}

static bool row_ok(const rr_net_members_row_t *r, const char *host, size_t host_len)
{
	const uint8_t both = RR_NET_MEMBERS_VOTER | RR_NET_MEMBERS_READ_ONLY;

	if (r->id < 0 || r->port == 0 || host_len == 0 || host_len > RR_NET_HOST_MAX ||
	    (r->flags & ~both) != 0 || (r->flags & both) == both) {
		return false;
	}

	for (size_t i = 0; i < host_len; i++) {
		if (!host_char_ok(host[i])) {
			return false;
		}
	}

	return true;
}

static bool ids_unique(const rr_net_members_row_t *rows, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		for (size_t j = 0; j < i; j++) {
			if (rows[j].id == rows[i].id) {
				return false;
			}
		}
	}

	return true;
}

void rr_net_members_ask_encode(uint64_t token, uint8_t out[RR_NET_MEMBERS_ASK_BYTES])
{
	rr_put_le64(out, token);
}

rr_status_t rr_net_members_ask_decode(const uint8_t *body, size_t len, uint64_t *token)
{
	if (len != RR_NET_MEMBERS_ASK_BYTES) {
		return RR_ERR_CORRUPT;
	}

	*token = rr_get_le64(body);
	return RR_OK;
}

rr_status_t rr_net_members_encode(const rr_net_members_t *m, uint8_t *out, size_t *len)
{
	if (m->count == 0 || m->count > RR_NET_MEMBERS_MAX || !ids_unique(m->rows, m->count)) {
		return RR_ERR_INVALID;
	}

	rr_put_le64(out, m->token);
	rr_put_le64(out + 8, m->applied);
	out[16] = m->count;

	size_t at = RR_NET_MEMBERS_FIXED;

	for (size_t i = 0; i < m->count; i++) {
		const rr_net_members_row_t *r = &m->rows[i];
		size_t hn = strnlen(r->host, sizeof(r->host));

		if (!row_ok(r, r->host, hn)) {
			return RR_ERR_INVALID;
		}

		rr_put_le32(out + at, (uint32_t) r->id);
		rr_put_le16(out + at + 4, r->port);
		out[at + 6] = r->flags;
		out[at + 7] = (uint8_t) hn;
		memcpy(out + at + RR_NET_MEMBERS_ROW_FIXED, r->host, hn);
		at += RR_NET_MEMBERS_ROW_FIXED + hn;
	}

	*len = at;
	return RR_OK;
}

rr_status_t rr_net_members_decode(const uint8_t *body, size_t len, rr_net_members_t *out)
{
	if (len < RR_NET_MEMBERS_FIXED) {
		return RR_ERR_CORRUPT;
	}

	memset(out, 0, sizeof(*out));
	out->token = rr_get_le64(body);
	out->applied = rr_get_le64(body + 8);
	out->count = body[16];

	if (out->count == 0 || out->count > RR_NET_MEMBERS_MAX) {
		return RR_ERR_CORRUPT;
	}

	size_t at = RR_NET_MEMBERS_FIXED;

	for (size_t i = 0; i < out->count; i++) {
		rr_net_members_row_t *r = &out->rows[i];

		if (len - at < RR_NET_MEMBERS_ROW_FIXED) {
			return RR_ERR_CORRUPT;
		}

		size_t hn = body[at + 7];

		r->id = (int32_t) rr_get_le32(body + at);
		r->port = rr_get_le16(body + at + 4);
		r->flags = body[at + 6];

		const char *host = (const char *) body + at + RR_NET_MEMBERS_ROW_FIXED;

		if (len - at - RR_NET_MEMBERS_ROW_FIXED < hn || !row_ok(r, host, hn)) {
			return RR_ERR_CORRUPT;
		}

		memcpy(r->host, host, hn);

		at += RR_NET_MEMBERS_ROW_FIXED + hn;
	}

	return at == len && ids_unique(out->rows, out->count) ? RR_OK : RR_ERR_CORRUPT;
}
