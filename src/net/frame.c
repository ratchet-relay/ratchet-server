/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/net/frame.h"

#include <stdbool.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/crc32c.h"

_Static_assert(RR_NET_FRAME_HEADER_BYTES == 16u, "the frame header layout");

static uint32_t frame_crc(const uint8_t *hdr, const uint8_t *body, size_t body_len)
{
	uint32_t crc = rr_crc32c_update(0, hdr, 12);

	return body_len == 0 ? crc : rr_crc32c_update(crc, body, body_len);
}

void rr_net_frame_header_encode2(uint8_t *out, uint32_t group_id, uint8_t type,
                                 const uint8_t *prefix, uint32_t prefix_len, const uint8_t *chunk,
                                 uint32_t chunk_len)
{
	out[0] = (uint8_t) RR_NET_FRAME_VERSION;
	out[1] = type;
	rr_put_le16(out + 2, 0);
	rr_put_le32(out + 4, group_id);
	rr_put_le32(out + 8, prefix_len + chunk_len);

	uint32_t crc = rr_crc32c_update(0, out, 12);

	crc = prefix_len == 0 ? crc : rr_crc32c_update(crc, prefix, prefix_len);
	crc = chunk_len == 0 ? crc : rr_crc32c_update(crc, chunk, chunk_len);
	rr_put_le32(out + 12, crc);
}

void rr_net_frame_header_encode_group(uint8_t *out, uint32_t group_id, uint8_t type,
                                      const uint8_t *body, uint32_t body_len)
{
	rr_net_frame_header_encode2(out, group_id, type, NULL, 0, body, body_len);
}

void rr_net_frame_header_encode(uint8_t *out, uint8_t type, const uint8_t *body, uint32_t body_len)
{
	rr_net_frame_header_encode2(out, 0, type, NULL, 0, body, body_len);
}

bool rr_net_frame_is_aux(uint8_t type)
{
	return type == RR_NET_FRAME_CURSOR_UPDATE || type == RR_NET_FRAME_LEASE_REQUEST ||
	       type == RR_NET_FRAME_LEASE_RELEASE || type == RR_NET_FRAME_EXT_LOADED ||
	       type == RR_NET_FRAME_NODE_HEALTH || type == RR_NET_FRAME_READ_INDEX ||
	       type == RR_NET_FRAME_READ_INDEX_OK || type == RR_NET_FRAME_MEMBERS_ASK ||
	       type == RR_NET_FRAME_MEMBERS;
}

bool rr_net_frame_has_group(uint8_t type)
{
	return type == RR_NET_FRAME_CONSENSUS || type == RR_NET_FRAME_FRAGMENT ||
	       rr_net_frame_is_aux(type);
}

rr_status_t rr_net_frame_header_decode(const uint8_t *hdr, rr_net_frame_header_t *out)
{
	if (hdr[0] != RR_NET_FRAME_VERSION || rr_get_le16(hdr + 2) != 0) {
		return RR_ERR_CORRUPT;
	}

	bool client = hdr[1] >= RR_NET_FRAME_CLIENT_HELLO && hdr[1] <= RR_NET_FRAME_LEADER_TRANSFER_OK;

	if (!client && hdr[1] != RR_NET_FRAME_HELLO && hdr[1] != RR_NET_FRAME_CONSENSUS &&
	    hdr[1] != RR_NET_FRAME_FRAGMENT && !rr_net_frame_is_aux(hdr[1])) {
		return RR_ERR_CORRUPT;
	}

	out->type = hdr[1];
	out->group_id = rr_get_le32(hdr + 4);
	out->body_len = rr_get_le32(hdr + 8);
	out->crc = rr_get_le32(hdr + 12);

	if (out->group_id != 0 && !rr_net_frame_has_group(out->type)) {
		return RR_ERR_CORRUPT;
	}

	uint32_t max = RR_NET_FRAME_MAX_BODY;

	if (client) {
		max = RR_NET_CLIENT_BODY_MAX;
	} else if (out->type == RR_NET_FRAME_FRAGMENT) {
		max = RR_NET_FRAGMENT_MAX_BODY;
	} else if (rr_net_frame_is_aux(out->type)) {
		max = RR_NET_AUX_BODY_MAX;
	}

	return out->body_len > max ? RR_ERR_CORRUPT : RR_OK;
}

rr_status_t rr_net_frame_check(const uint8_t *hdr, const uint8_t *body, size_t body_len)
{
	return frame_crc(hdr, body, body_len) == rr_get_le32(hdr + 12) ? RR_OK : RR_ERR_CORRUPT;
}

void rr_net_hello_encode(const rr_net_hello_t *h, uint8_t *out)
{
	rr_put_le32(out, (h->node_id & ~RR_NET_HELLO_FRESH) | (h->fresh ? RR_NET_HELLO_FRESH : 0u));
	rr_put_le32(out + 4, 0);
}

rr_status_t rr_net_hello_decode(const uint8_t *body, size_t len, rr_net_hello_t *out)
{
	if (len != RR_NET_HELLO_BYTES) {
		return RR_ERR_CORRUPT;
	}

	uint32_t word = rr_get_le32(body);

	out->node_id = word & ~RR_NET_HELLO_FRESH;
	out->fresh = (word & RR_NET_HELLO_FRESH) != 0;

	return rr_get_le32(body + 4) == 0 ? RR_OK : RR_ERR_CORRUPT;
}
