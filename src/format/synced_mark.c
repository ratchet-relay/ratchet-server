/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/format/synced_mark.h"

#define OFF_MAGIC 0u
#define OFF_VERSION 4u
#define OFF_RESERVED 6u
#define OFF_SEQ 8u
#define OFF_INDEX 16u
#define OFF_COMMITTED 24u
#define OFF_GROUP 32u
#define OFF_CRC 36u

_Static_assert(OFF_CRC + 4u == RR_SYNCED_MARK_SLOT_BYTES, "the CRC ends the slot");

void rr_synced_mark_encode(const rr_synced_mark_t *m, uint8_t out[RR_SYNCED_MARK_SLOT_BYTES])
{
	memset(out, 0, RR_SYNCED_MARK_SLOT_BYTES);
	rr_put_le32(out + OFF_MAGIC, RR_SYNCED_MARK_MAGIC);
	rr_put_le16(out + OFF_VERSION, RR_SYNCED_MARK_VERSION);
	rr_put_le64(out + OFF_SEQ, m->seq);
	rr_put_le64(out + OFF_INDEX, m->synced_index);
	rr_put_le64(out + OFF_COMMITTED, m->committed_index);
	rr_put_le32(out + OFF_GROUP, m->group_id);
	rr_put_le32(out + OFF_CRC, rr_crc32c(out, OFF_CRC));
}

rr_status_t rr_synced_mark_decode(const uint8_t in[RR_SYNCED_MARK_SLOT_BYTES], rr_synced_mark_t *m)
{
	if (rr_get_le32(in + OFF_MAGIC) != RR_SYNCED_MARK_MAGIC ||
	    rr_get_le16(in + OFF_VERSION) != RR_SYNCED_MARK_VERSION ||
	    rr_get_le16(in + OFF_RESERVED) != 0 ||
	    rr_get_le32(in + OFF_CRC) != rr_crc32c(in, OFF_CRC)) {
		return RR_ERR_CORRUPT;
	}

	m->seq = rr_get_le64(in + OFF_SEQ);
	m->synced_index = rr_get_le64(in + OFF_INDEX);
	m->committed_index = rr_get_le64(in + OFF_COMMITTED);
	m->group_id = rr_get_le32(in + OFF_GROUP);

	return m->seq != 0 && m->committed_index <= m->synced_index ? RR_OK : RR_ERR_CORRUPT;
}
