#include "net_cert_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"

/* A failing capture or a full ring logs one line per this many microseconds. */
#define WARN_INTERVAL_US 60000000u

rr_status_t rr_net_cert_seen_create(rr_net_cert_seen_t **out)
{
	rr_net_cert_seen_t *s = RR_NEW(RR_MEM_NET, rr_net_cert_seen_t);

	if (s == NULL) {
		return RR_ERR_NOMEM;
	}

	s->rec = rr_alloc(RR_MEM_NET, RR_NET_CERT_RECORD_MAX);
	s->taken = rr_alloc(RR_MEM_NET, RR_NET_CERT_RECORD_MAX);

	if (s->rec == NULL || s->taken == NULL || rr_net_cert_cache_create(&s->cache) != RR_OK ||
	    rr_net_cert_ring_create(RR_NET_CERT_RING_BYTES, &s->ring) != RR_OK) {
		rr_net_cert_seen_destroy(s);
		return RR_ERR_NOMEM;
	}

	*out = s;
	return RR_OK;
}

void rr_net_cert_seen_destroy(rr_net_cert_seen_t *s)
{
	if (s == NULL) {
		return;
	}

	rr_net_cert_ring_destroy(s->ring);
	rr_net_cert_cache_destroy(s->cache);
	rr_free(s->taken);
	rr_free(s->rec);
	rr_free(s);
}

/* True when a WARN of this kind is due; the clock failing counts as due. */
static bool warn_due(uint64_t *last_us)
{
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&now) != RR_OK) {
		return true;
	}

	if (*last_us != 0 && now - *last_us < WARN_INTERVAL_US) {
		return false;
	}

	*last_us = now;
	return true;
}

static void failed(rr_net_cert_seen_t *s, const char *principal, rr_status_t st)
{
	s->failed++;

	if (warn_due(&s->fail_warn_us)) {
		RR_LOG_WARN("cannot record %llu client certificate chains, the last one with status %d "
		            "(principal = %s)",
		            (unsigned long long) s->failed, (int) st, principal);
		s->failed = 0;
	}
}

void rr_net_cert_seen_chain(rr_net_cert_seen_t *s, const STACK_OF(X509) * chain,
                            const char *principal)
{
	uint64_t now_us = 0;
	rr_net_cert_capture_t res;
	rr_status_t st = rr_clock_realtime_us(&now_us);

	if (st == RR_OK) {
		st = rr_net_cert_capture(s->cache, chain, principal, (int64_t) (now_us / 1000000u), s->rec,
		                         &res);
	}

	if (st != RR_OK) {
		failed(s, principal, st);
		return;
	}

	if (res.len == 0) {
		return;
	}

	if (rr_net_cert_ring_put(s->ring, s->rec, res.len) == RR_OK) {
		rr_net_cert_cache_commit(s->cache);
		return;
	}

	s->dropped++;

	if (warn_due(&s->drop_warn_us)) {
		RR_LOG_WARN("dropped %llu client certificate sightings: the ring to the Raft thread is "
		            "full (%u bytes); they are sent again at the next connect",
		            (unsigned long long) s->dropped, (unsigned) RR_NET_CERT_RING_BYTES);
		s->dropped = 0;
	}
}

bool rr_net_cert_seen_waiting(rr_net_cert_seen_t *s)
{
	return rr_net_cert_ring_waiting(s->ring);
}

rr_status_t rr_net_cert_seen_take(rr_net_cert_seen_t *s, size_t max, rr_net_cert_fn fn, void *ctx)
{
	size_t len = 0;

	for (size_t i = 0; i < max && rr_net_cert_ring_take(s->ring, s->taken, &len); i++) {
		rr_status_t st = fn(ctx, s->taken, len);

		if (st != RR_OK) {
			return st;
		}
	}

	return RR_OK;
}
