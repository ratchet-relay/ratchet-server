/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/format/txlog_entry.h"
#include "server_state_internal.h"

/* The apply step reads a PREPARE entry. Raft thread. */
static rr_status_t read_prepare(void *ctx, uint64_t index, uint8_t *out, size_t len)
{
	rr_server_group_t *g = ctx;
	rr_flusher_entry_t fe;
	rr_status_t st;

	if (g->flusher == NULL) {
		/* Before the flusher starts the server owns the log. */
		rr_txlog_buf_t buf = {0};
		rr_txlog_entry_t e;

		st = rr_txlog_read(g->log, index, &buf, &e);

		/* The checkpoint names this entry, so a log without it has lost data. */
		if (st == RR_ERR_NOT_FOUND ||
		    (st == RR_OK && (e.kind != RR_TXLOG_PREPARE || e.payload_len != len))) {
			st = RR_ERR_CORRUPT;
		}

		if (st == RR_OK) {
			memcpy(out, e.payload, len);
		}

		rr_txlog_buf_free(&buf);
		return st;
	}

	if (len > UINT32_MAX) {
		return RR_ERR_INVALID;
	}

	st = rr_flusher_read_sync(g->flusher, index, out, (uint32_t) len, &fe);

	if (st == RR_OK && (fe.kind != RR_TXLOG_PREPARE || fe.payload_len != len)) {
		st = RR_ERR_CORRUPT;
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot read the PREPARE entry at log index %llu, status %d",
		             (unsigned long long) index, (int) st);
	}

	return st;
}

rr_status_t rr_server_prepared_setup(rr_server_group_t *g)
{
	struct rr_server *srv = g->srv;
	rr_apply_log_ops_t ops = {.read_prepare = read_prepare, .ctx = g};

	rr_apply_set_log_ops(g->replay.apply, &ops);
	rr_apply_set_decided_retention(g->replay.apply,
	                               srv->cfg.global.decided_txn_retention_ms * 1000ull);
	return rr_apply_ids_restore(g->replay.apply);
}

uint64_t rr_server_prepared_floor(const rr_server_group_t *g)
{
	/* The saved checkpoint decides: a restart replays decisions from there and reads the PREPAREs.
	 */
	if (g->replay.meta.prepared_count == 0) {
		return UINT64_MAX;
	}

	return g->replay.meta.prepared[0].index;
}
