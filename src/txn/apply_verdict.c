/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/assert.h"
#include "ratchet/core/mem.h"
#include "txn_store_internal.h"

#define WORD_BITS 64u

rr_status_t rr_apply_verdict_drop(apply_verdict_t *v, uint32_t ordinal)
{
	uint64_t *words = &v->inline_bits;

	RR_ASSERT(ordinal < v->msg_count);

	if (v->msg_count > APPLY_VERDICT_INLINE_BITS) {
		if (v->bitmap == NULL) {
			v->bitmap =
			    rr_zalloc(RR_MEM_TXN, (v->msg_count + WORD_BITS - 1u) / WORD_BITS, sizeof(*words));

			if (v->bitmap == NULL) {
				return RR_ERR_NOMEM;
			}
		}

		words = v->bitmap;
	}

	words[ordinal / WORD_BITS] |= (uint64_t) 1 << (ordinal % WORD_BITS);
	v->flags |= APPLY_VERDICT_HAS_DROPS;
	return RR_OK;
}

bool rr_apply_verdict_dropped(const apply_verdict_t *v, uint32_t ordinal)
{
	if ((v->flags & APPLY_VERDICT_HAS_DROPS) == 0 || ordinal >= v->msg_count) {
		return false;
	}

	const uint64_t *words = v->bitmap != NULL ? v->bitmap : &v->inline_bits;

	return ((words[ordinal / WORD_BITS] >> (ordinal % WORD_BITS)) & 1u) != 0;
}

void rr_apply_verdict_free(apply_verdict_t *v)
{
	rr_free(v->bitmap);
	rr_free(v->segments);
	rr_topic_marks_release(v->marks);
	memset(v, 0, sizeof(*v));
}

bool rr_apply_verdict_empty(const apply_verdict_t *v)
{
	return v->flags == 0 && v->bitmap == NULL && v->segments == NULL && v->marks == NULL &&
	       v->prepare_len == 0 && v->msg_count == 0 && v->inline_bits == 0;
}
