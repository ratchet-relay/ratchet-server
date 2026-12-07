/* SPDX-License-Identifier: AGPL-3.0-only */

#include "teststate.h"

#include <stdio.h>

#include "ratchet/abi/hooks.h"

void rrt_state_take(rrt_state_t *out)
{
	for (int t = 0; t < RR_MEM_TAG_COUNT; t++) {
		rr_mem_stats_t st;

		rr_mem_get_stats((rr_mem_tag_t) t, &st);
		out->used[t] = st.used_bytes;
		out->limit[t] = st.limit_bytes;
	}

	out->hooks_active = rr_hooks_active();
}

int rrt_state_check(const rrt_state_t *before, const char *case_name)
{
	rrt_state_t now;
	int rc = 0;

	rrt_state_take(&now);

	for (int t = 0; t < RR_MEM_TAG_COUNT; t++) {
		const char *tag = rr_mem_tag_name((rr_mem_tag_t) t);

		if (now.used[t] != before->used[t]) {
			fprintf(stderr, "case %s left memory of tag %s: %llu bytes, %llu before\n", case_name,
			        tag, (unsigned long long) now.used[t], (unsigned long long) before->used[t]);
			rc = 1;
		}

		if (now.limit[t] != before->limit[t]) {
			fprintf(stderr, "case %s left the limit of tag %s at %llu, %llu before\n", case_name,
			        tag, (unsigned long long) now.limit[t], (unsigned long long) before->limit[t]);
			rc = 1;
		}
	}

	if (now.hooks_active != before->hooks_active) {
		fprintf(stderr, "case %s left the extension hooks %s\n", case_name,
		        now.hooks_active ? "active" : "inactive");
		rc = 1;
	}

	return rc;
}
