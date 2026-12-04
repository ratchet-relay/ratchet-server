#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/format/txlog_entry.h"
#include "server_state_internal.h"

/* The apply step reads a PREPARE entry. Raft thread. */
static rr_status_t read_prepare(void *ctx, uint64_t index, uint8_t *out, size_t len)
{
	struct rr_server *srv = ctx;
	rr_flusher_entry_t fe;
	rr_status_t st;

	if (srv->data.flusher == NULL) {
		/* Before the flusher starts the server owns the log. */
		rr_txlog_buf_t buf = {0};
		rr_txlog_entry_t e;

		st = rr_txlog_read(srv->data.log, index, &buf, &e);

		if (st == RR_OK && (e.kind != RR_TXLOG_PREPARE || e.payload_len != len)) {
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

	st = rr_flusher_read_sync(srv->data.flusher, index, out, (uint32_t) len, &fe);

	if (st == RR_OK && (fe.kind != RR_TXLOG_PREPARE || fe.payload_len != len)) {
		st = RR_ERR_CORRUPT;
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot read the PREPARE entry at log index %llu, status %d",
		             (unsigned long long) index, (int) st);
	}

	return st;
}

rr_status_t rr_server_prepared_setup(struct rr_server *srv)
{
	rr_apply_log_ops_t ops = {.read_prepare = read_prepare, .ctx = srv};

	rr_apply_set_log_ops(srv->data.replay.apply, &ops);
	rr_apply_set_decided_retention(srv->data.replay.apply,
	                               srv->cfg.global.decided_txn_retention_ms * 1000ull);
	return rr_apply_ids_restore(srv->data.replay.apply);
}

uint64_t rr_server_prepared_floor(const struct rr_server *srv)
{
	/* The saved checkpoint decides: a restart replays decisions from there and reads the PREPAREs.
	 */
	if (srv->data.replay.meta.prepared_count == 0) {
		return UINT64_MAX;
	}

	return srv->data.replay.meta.prepared[0].index;
}
