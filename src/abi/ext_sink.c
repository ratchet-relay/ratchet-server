/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ext_manager_internal.h"
#include "ratchet/core/log.h"

/* A sink that logs would call itself. The guard drops those lines on the same thread. */
static _Thread_local bool in_sink;

static void dispatch(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	const struct rr_ext_manager *m = ctx;

	rr_log_stderr_sink(NULL, level, line, len);

	if (in_sink) {
		return;
	}

	in_sink = true;

	for (size_t i = 0; i < m->sink_count; i++) {
		m->sinks[i].fn(m->sinks[i].ctx, (int) level, line, len);
	}

	in_sink = false;
}

void rr_ext_sink_install(struct rr_ext_manager *m)
{
	rr_log_set_sink(dispatch, m);
}
