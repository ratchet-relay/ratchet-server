#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/format/cert_payload.h"
#include "ratchet/net/cert_capture.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/clock.h"
#include "ratchet/server/cert_rules.h"
#include "ratchet/server/cert_set.h"
#include "ratchet/server/server.h"
#include "ratchet/storage/metafile.h"
#include "ratchet/txn/apply.h"
#include "server_state_internal.h"

/* A guess: one frame of typical 128-byte rows. A full set leaves records in the ring. */
#define PENDING_ROWS 256u
/* The whole set fits one CERT_SIGHTING. */
#define PENDING_BYTES (RR_CERT_SEEN_MAX_BYTES - RR_CERT_SEEN_FIXED)
/* A guess: about three entries of typical rows. Rows that do not fit come again from the nodes. */
#define MERGE_ROWS RR_CERT_RULES_MERGE_MAX
#define MERGE_BYTES (4u * PENDING_BYTES)
/* The most rows and row bytes of one sighting record. */
#define RECORD_ROWS (RR_NET_CERT_CHAIN_MAX - 1u)
#define RECORD_ROW_BYTES (RR_NET_CERT_RECORD_MAX - 1u)
#define TAKE_MAX 64u
#define SEND_US 5000000ull
#define RESEND_US 60000000ull
#define WARN_US 60000000ull

_Static_assert(PENDING_BYTES >= RECORD_ROW_BYTES, "one record fits an empty pending set");

static const rr_apply_t *cluster_apply(const struct rr_server *srv)
{
	return srv->cluster.replay.apply;
}

/* True when the applied table holds the key of r with a last-seen day not older. */
static bool applied_has(const struct rr_server *srv, const rr_cert_row_t *r)
{
	const rr_apply_t *a = cluster_apply(srv);

	if (a == NULL) {
		return false;
	}

	size_t n = 0;
	uint64_t version = 0;
	const rr_cert_row_t *rows = rr_apply_certs(a, &n, &version);
	size_t lo = 0;
	size_t hi = n;

	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		int c = rr_meta_cert_cmp(&rows[mid], r);

		if (c == 0) {
			return rows[mid].last_day >= r->last_day;
		}

		if (c < 0) {
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}

	return false;
}

static bool warn_due(struct rr_server *srv)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) != RR_OK ||
	    (srv->cert_warn_us != 0 && now - srv->cert_warn_us < WARN_US)) {
		return false;
	}

	srv->cert_warn_us = now;
	return true;
}

static bool is_leader(const struct rr_server *srv)
{
	return rr_consensus_is_leader(srv->cluster.consensus) != 0;
}

/* Add a row the leader got to the merge set. False when it does not fit. */
static bool merge_put(struct rr_server *srv, const rr_cert_row_t *r)
{
	if (applied_has(srv, r)) {
		return true;
	}

	if (srv->cert_merge == NULL &&
	    rr_cert_set_create(MERGE_ROWS, MERGE_BYTES, &srv->cert_merge) != RR_OK) {
		return false;
	}

	return rr_cert_set_put(srv->cert_merge, r) == RR_OK;
}

static void merge_dropped(struct rr_server *srv, int32_t from, size_t dropped)
{
	if (dropped != 0 && warn_due(srv)) {
		RR_LOG_WARN("%zu certificate sightings of node %d wait for its next send: the leader's "
		            "merge set is full or has no memory",
		            dropped, (int) from);
	}
}

/* The rows of a record, checked whole first: a bad record adds nothing. */
static bool record_rows(const uint8_t *rec, size_t len, rr_cert_row_t *rows, size_t *count)
{
	size_t pos = 1;

	if (len == 0 || rec[0] == 0 || rec[0] > RECORD_ROWS) {
		return false;
	}

	for (size_t i = 0; i < rec[0]; i++) {
		size_t used = 0;

		if (rr_cert_row_decode(rec + pos, len - pos, &rows[i], &used) != RR_OK) {
			return false;
		}

		pos += used;
	}

	*count = rec[0];
	return pos == len;
}

static rr_status_t take_record(void *ctx, const uint8_t *rec, size_t len)
{
	struct rr_server *srv = ctx;
	rr_cert_row_t rows[RECORD_ROWS];
	size_t count = 0;

	if (!record_rows(rec, len, rows, &count)) {
		RR_LOG_ERROR("a certificate sighting record of the client listener does not decode "
		             "(%zu bytes); its rows come back at the next connect after today",
		             len);
		return RR_OK;
	}

	for (size_t i = 0; i < count; i++) {
		const rr_cert_row_t *had = rr_cert_set_find(srv->cert_pending, rows[i].kind, rows[i].fp);

		if (applied_has(srv, &rows[i]) || (had != NULL && had->last_day >= rows[i].last_day)) {
			continue;
		}

		/* The caller checked room for a largest record. */
		if (rr_cert_set_put(srv->cert_pending, &rows[i]) == RR_OK) {
			srv->cert_dirty = true;
		}
	}

	return RR_OK;
}

static void drain(struct rr_server *srv)
{
	if (srv->net == NULL || !rr_net_peers_certs_waiting(srv->net)) {
		return;
	}

	if (srv->cert_pending == NULL) {
		rr_status_t st = rr_cert_set_create(PENDING_ROWS, PENDING_BYTES, &srv->cert_pending);

		if (st != RR_OK) {
			if (warn_due(srv)) {
				RR_LOG_WARN("cannot keep client certificate sightings, status %d: they wait in "
				            "the client listener",
				            (int) st);
			}

			return;
		}
	}

	for (size_t i = 0; i < TAKE_MAX && rr_net_peers_certs_waiting(srv->net) &&
	                   rr_cert_set_room(srv->cert_pending, RECORD_ROWS, RECORD_ROW_BYTES);
	     i++) {
		/* take_record returns RR_OK, so the take does too. */
		if (rr_net_peers_take_certs(srv->net, 1, take_record, srv) != RR_OK) {
			return;
		}
	}
}

static bool not_applied(void *ctx, const rr_cert_row_t *r)
{
	return !applied_has(ctx, r);
}

static void send_pending(struct rr_server *srv)
{
	int32_t self = (int32_t) srv->cfg.global.node_id;
	int32_t target = is_leader(srv) ? self : rr_consensus_leader_id(srv->cluster.consensus);
	uint64_t now = 0;

	if (srv->cert_pending == NULL || target <= 0 || rr_clock_monotonic_us(&now) != RR_OK) {
		return;
	}

	uint64_t since = now - srv->cert_sent_us;
	uint64_t send_us = srv->cert_send_us != 0 ? srv->cert_send_us : SEND_US;
	uint64_t resend_us = srv->cert_resend_us != 0 ? srv->cert_resend_us : RESEND_US;
	bool due = srv->cert_sent_us == 0 || target != srv->cert_sent_to || since >= resend_us ||
	           (srv->cert_dirty && since >= send_us);

	if (!due) {
		return;
	}

	rr_cert_set_filter(srv->cert_pending, not_applied, srv);

	size_t count = 0;
	const rr_cert_row_t *rows = rr_cert_set_rows(srv->cert_pending, &count);

	if (count == 0) {
		return;
	}

	srv->cert_sent_us = now;
	srv->cert_sent_to = target;
	srv->cert_dirty = false;

	if (target == self) {
		size_t dropped = 0;

		for (size_t i = 0; i < count; i++) {
			dropped += merge_put(srv, &rows[i]) ? 0u : 1u;
		}

		merge_dropped(srv, self, dropped);
		return;
	}

	rr_cert_seen_t seen = {.puts = rows, .put_count = count};
	size_t len = 0;
	rr_status_t st = srv->cur_buf == NULL
	                     ? RR_ERR_NOMEM
	                     : rr_cert_seen_encode(&seen, srv->cur_buf, RR_NET_AUX_BODY_MAX, &len);

	if (st == RR_OK) {
		st = rr_net_peers_send_aux(srv->net, 0, target, RR_NET_FRAME_CERT_SIGHTING, srv->cur_buf,
		                           len);
	}

	if (st != RR_OK && warn_due(srv)) {
		RR_LOG_WARN("cannot send %zu certificate sightings to node %d, status %d", count,
		            (int) target, (int) st);
	}
}

void rr_srvcert_tick(struct rr_server *srv)
{
	if (srv->cert_merge != NULL && !is_leader(srv)) {
		rr_cert_set_clear(srv->cert_merge);
	}

	drain(srv);
	send_pending(srv);
}

void rr_srvcert_destroy(struct rr_server *srv)
{
	rr_cert_set_destroy(srv->cert_pending);
	rr_cert_set_destroy(srv->cert_merge);
	srv->cert_pending = NULL;
	srv->cert_merge = NULL;
}

rr_status_t rr_srvcert_on_frame(struct rr_server *srv, uint32_t group_id, int32_t from,
                                const uint8_t *body, size_t len)
{
	rr_cert_seen_view_t v;

	if (group_id != RR_SERVER_CLUSTER_GROUP_ID || rr_cert_seen_decode(body, len, &v) != RR_OK ||
	    v.del_count != 0) {
		RR_LOG_WARN("node %d sent a bad certificate sighting frame (group = %u, %zu bytes)",
		            (int) from, (unsigned) group_id, len);
		return RR_ERR_INVALID;
	}

	if (!is_leader(srv)) {
		RR_LOG_DEBUG("certificate sightings of node %d dropped: this node does not lead the "
		             "cluster group",
		             (int) from);
		return RR_OK;
	}

	rr_cert_row_t row;
	size_t pos = 0;
	size_t dropped = 0;

	while (rr_cert_seen_next_put(&v, &pos, &row)) {
		dropped += merge_put(srv, &row) ? 0u : 1u;
	}

	merge_dropped(srv, from, dropped);
	return RR_OK;
}

#ifdef RR_TEST_HOOKS
void rr_server_test_cert_periods(rr_server_t *srv, uint64_t send_us, uint64_t resend_us)
{
	srv->cert_send_us = send_us;
	srv->cert_resend_us = resend_us;
}

rr_status_t rr_server_test_cert_record(rr_server_t *srv, const uint8_t *rec, size_t len)
{
	if (srv->cert_pending == NULL &&
	    rr_cert_set_create(PENDING_ROWS, PENDING_BYTES, &srv->cert_pending) != RR_OK) {
		return RR_ERR_NOMEM;
	}

	if (!rr_cert_set_room(srv->cert_pending, RECORD_ROWS, RECORD_ROW_BYTES)) {
		return RR_ERR_LIMIT;
	}

	return take_record(srv, rec, len);
}

void rr_server_test_cert_counts(const rr_server_t *srv, size_t *pending, size_t *merge)
{
	*pending = 0;
	*merge = 0;

	if (srv->cert_pending != NULL && rr_cert_set_rows(srv->cert_pending, pending) == NULL) {
		*pending = 0;
	}

	if (srv->cert_merge != NULL && rr_cert_set_rows(srv->cert_merge, merge) == NULL) {
		*merge = 0;
	}
}
#endif
