/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/format/synced_mark.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

int main(void)
{
	rr_synced_mark_t m = {.seq = 7,
	                      .synced_index = 0x0102030405060708ull,
	                      .committed_index = 0x0102030405060700ull,
	                      .group_id = 9};
	rr_synced_mark_t out;
	uint8_t slot[RR_SYNCED_MARK_SLOT_BYTES];

	rr_synced_mark_encode(&m, slot);
	CHECK(slot[0] == 'R' && slot[1] == 'R' && slot[2] == 'S' && slot[3] == 'M');
	CHECK(slot[4] == RR_SYNCED_MARK_VERSION && slot[5] == 0 && slot[6] == 0 && slot[7] == 0);
	CHECK(slot[8] == 7 && slot[16] == 0x08 && slot[23] == 0x01);
	CHECK(slot[24] == 0x00 && slot[25] == 0x07 && slot[31] == 0x01 && slot[32] == 9);
	CHECK(rr_synced_mark_decode(slot, &out) == RR_OK);
	CHECK(out.seq == m.seq && out.synced_index == m.synced_index && out.group_id == m.group_id);
	CHECK(out.committed_index == m.committed_index);

	/* Every byte is covered: a flip anywhere is refused. */
	for (size_t i = 0; i < sizeof(slot); i++) {
		slot[i] ^= 0x10;
		CHECK(rr_synced_mark_decode(slot, &out) == RR_ERR_CORRUPT);
		slot[i] ^= 0x10;
	}

	/* A zero slot, one that was never written, is not a mark. */
	memset(slot, 0, sizeof(slot));
	CHECK(rr_synced_mark_decode(slot, &out) == RR_ERR_CORRUPT);

	/* A committed index at the synced index is a mark; one above it is not. */
	m.committed_index = m.synced_index;
	rr_synced_mark_encode(&m, slot);
	CHECK(rr_synced_mark_decode(slot, &out) == RR_OK && out.committed_index == m.synced_index);
	m.committed_index = m.synced_index + 1u;
	rr_synced_mark_encode(&m, slot);
	CHECK(rr_synced_mark_decode(slot, &out) == RR_ERR_CORRUPT);
	m.committed_index = 0;

	/* Sequence 0 is never written. */
	m.seq = 0;
	rr_synced_mark_encode(&m, slot);
	CHECK(rr_synced_mark_decode(slot, &out) == RR_ERR_CORRUPT);

	puts("synced_mark: ok");
	return 0;
}
