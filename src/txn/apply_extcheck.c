/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <string.h>

#include "ratchet/abi/hooks.h"
#include "txn_apply_internal.h"

/* STOPPED beats NOT_ELECTABLE. The first topic and extension that cause the state are reported. */
rr_apply_ext_state_t rr_apply_ext_check(rr_apply_t *a)
{
	rr_apply_ext_state_t state = RR_APPLY_EXT_OK;
	const char *bad = NULL;
	uint32_t bad_topic = 0;

	for (size_t i = 0; i < a->topic_count && state != RR_APPLY_EXT_STOPPED; i++) {
		const rr_topic_def_t *def = &a->topics[i].def;

		for (size_t k = 0; a->topics[i].has_def && k < def->ext_count; k++) {
			bool hooks = false;

			if (rr_hooks_ext_loaded(def->exts[k].name, &hooks)) {
				continue;
			}

			rr_apply_ext_state_t now = (def->exts[k].flags & RR_TOPIC_EXT_APPLY_HOOKS) != 0
			                               ? RR_APPLY_EXT_STOPPED
			                               : RR_APPLY_EXT_NOT_ELECTABLE;

			if (now > state) {
				state = now;
				bad = def->exts[k].name;
				bad_topic = a->topics[i].id;
			}
		}
	}

	if ((int) state != atomic_exchange_explicit(&a->ext_state, (int) state, memory_order_release) &&
	    a->topic_ops.ext_state != NULL) {
		a->topic_ops.ext_state(a->topic_ops.ctx, state, bad != NULL ? bad : "", bad_topic);
	}

	return state;
}

rr_apply_ext_state_t rr_apply_ext_state(const rr_apply_t *a)
{
	return (rr_apply_ext_state_t) atomic_load_explicit(&a->ext_state, memory_order_acquire);
}
