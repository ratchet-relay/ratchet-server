/* SPDX-License-Identifier: AGPL-3.0-only */

#include <openssl/rand.h>
#include <string.h>

#include "net_client_internal.h"
#include "ratchet/abi/hooks.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"

/* A flood of refused connections logs one line per this many microseconds. */
#define WARN_INTERVAL_US 1000000u

rr_net_clients_t *rr_net_clients_create(const rr_net_client_hooks_t *hooks,
                                        const _Atomic bool *stopping)
{
	if (hooks == NULL || hooks->handle == NULL || hooks->max_connections == 0 || stopping == NULL ||
	    (hooks->feed_next == NULL) != (hooks->feed_release == NULL)) {
		return NULL;
	}

	rr_net_clients_t *cl = RR_NEW(RR_MEM_NET, rr_net_clients_t);

	if (cl == NULL) {
		return NULL;
	}

	uint64_t base = 0;

	/* A random start keeps the session id, which is the producer id, unique across restarts. */
	if (RAND_bytes((unsigned char *) &base, (int) sizeof(base)) != 1) {
		rr_free(cl);
		return NULL;
	}

	cl->hooks = *hooks;
	cl->caps[RR_NET_POOL_NORMAL] = hooks->max_connections;
	cl->caps[RR_NET_POOL_MONITOR] = hooks->reserved_monitor;
	cl->caps[RR_NET_POOL_ADMIN] = hooks->reserved_admin;
	cl->cap = (size_t) hooks->max_connections + hooks->reserved_monitor + hooks->reserved_admin;

	rr_net_client_limits_t lim = {
	    hooks->keepalive_ms,     hooks->max_connections, hooks->txn_max_bytes,
	    hooks->txn_max_messages, hooks->txn_timeout_ms,  hooks->restricted,
	    hooks->reserved_monitor, hooks->reserved_admin,  hooks->max_in_flight};

	rr_net_clients_set_limits(cl, &lim);
	atomic_init(&cl->large_free, hooks->large_memory);
	atomic_init(&cl->large_waiters, 0u);
	cl->stopping = stopping;
	atomic_init(&cl->halt, false);
	cl->next_session = base | 1u;
	cl->send_buffer_bytes = hooks->send_buffer_bytes != 0 ? hooks->send_buffer_bytes
	                                                      : RR_NET_CLIENT_SEND_BUFFER_DEFAULT;
	cl->send_stall_us =
	    (uint64_t) (hooks->send_stall_ms != 0 ? hooks->send_stall_ms
		                                      : RR_NET_CLIENT_SEND_STALL_MS_DEFAULT) *
	    1000u;
	cl->slots = rr_zalloc(RR_MEM_NET, cl->cap, sizeof(*cl->slots));

	if (cl->slots == NULL) {
		rr_free(cl);
		return NULL;
	}

	RR_LOG_DEBUG("client connections: %zu loops, %zu bytes per connection",
	             (size_t) (hooks->threads != 0 ? hooks->threads : 1u),
	             sizeof(rr_net_client_slot_t));

	if (rr_net_client_loops_start(cl) != RR_OK) {
		RR_LOG_ERROR("cannot start the client connection loops (network_threads = %u)",
		             (unsigned) hooks->threads);
		rr_net_clients_destroy(cl);
		return NULL;
	}

	return cl;
}

void rr_net_clients_set_limits(rr_net_clients_t *cl, const rr_net_client_limits_t *lim)
{
	uint32_t max = lim->max_connections;

	if (max == 0 || max > cl->caps[RR_NET_POOL_NORMAL]) {
		max = cl->caps[RR_NET_POOL_NORMAL];
	}

	atomic_store(&cl->keepalive_ms, lim->keepalive_ms);
	atomic_store(&cl->limits[RR_NET_POOL_NORMAL], max);
	atomic_store(&cl->limits[RR_NET_POOL_MONITOR],
	             lim->reserved_monitor > cl->caps[RR_NET_POOL_MONITOR]
	                 ? cl->caps[RR_NET_POOL_MONITOR]
					 : lim->reserved_monitor);
	atomic_store(&cl->limits[RR_NET_POOL_ADMIN], lim->reserved_admin > cl->caps[RR_NET_POOL_ADMIN]
	                                                 ? cl->caps[RR_NET_POOL_ADMIN]
													 : lim->reserved_admin);
	atomic_store(&cl->txn_max_bytes, lim->txn_max_bytes);
	atomic_store(&cl->txn_max_messages, lim->txn_max_messages);
	atomic_store(&cl->txn_timeout_ms, lim->txn_timeout_ms);
	atomic_store(&cl->restricted, lim->restricted);
	atomic_store(&cl->max_in_flight, lim->max_in_flight != 0 ? lim->max_in_flight : 1u);
}

static void reap(rr_net_clients_t *cl)
{
	for (size_t i = 0; i < cl->cap; i++) {
		rr_net_client_slot_t *s = &cl->slots[i];

		if (s->in_use && atomic_load(&s->done)) {
			s->in_use = false;
		}
	}
}

/* One best-effort write: the listener must not wait for a client that is refused. */
static void send_refusal(rr_net_conn_t *conn, rr_net_error_code_t code)
{
	uint8_t body[RR_NET_ERROR_BYTES];
	uint8_t frame[RR_NET_FRAME_HEADER_BYTES + RR_NET_ERROR_BYTES];
	rr_net_error_t e = {0, (uint16_t) code};
	size_t n = 0;

	rr_net_error_encode(&e, body);
	size_t len = rr_net_client_frame_build(frame, RR_NET_FRAME_ERROR, body, sizeof(body));

	rr_net_io_t r = rr_net_conn_write(conn, frame, len, &n);

	RR_UNUSED(r);
	rr_net_conn_free(conn);
}

static void refuse(rr_net_clients_t *cl, rr_net_conn_t *conn)
{
	uint64_t now = 0;

	send_refusal(conn, RR_NET_ERR_TOO_MANY_CONNECTIONS);
	cl->refused++;

	if (rr_clock_monotonic_us(&now) == RR_OK && now - cl->last_warn_us >= WARN_INTERVAL_US) {
		RR_LOG_WARN("refused %llu client connections: at the limit (max_connections = %u)",
		            (unsigned long long) cl->refused,
		            (unsigned) atomic_load(&cl->limits[RR_NET_POOL_NORMAL]));
		cl->refused = 0;
		cl->last_warn_us = now;
	}
}

static uint32_t connections_in_use(const rr_net_clients_t *cl)
{
	uint32_t n = 0;

	for (size_t i = 0; i < cl->cap; i++) {
		if (cl->slots[i].in_use) {
			n++;
		}
	}

	return n;
}

void rr_net_clients_adopt(rr_net_clients_t *cl, rr_net_accepted_t *a)
{
	rr_net_client_slot_t *slot = NULL;
	rr_ext_accept_event_t ev;
	bool hooked = rr_hooks_active();

	reap(cl);

	if (hooked) {
		memset(&ev, 0, sizeof(ev));
		ev.connections = connections_in_use(cl);
		ev.max_connections = atomic_load(&cl->limits[RR_NET_POOL_NORMAL]);
		ev.principal = a->principal;
		ev.principal_hash = rr_hooks_principal_hash(a->principal);

		if (rr_hooks_before_accept(&ev) == RR_EXT_REJECT) {
			send_refusal(a->conn, RR_NET_ERR_DENIED);
			a->conn = NULL;
			rr_hooks_after_accept(&ev, RR_EXT_ACCEPT_REJECTED);
			return;
		}
	}

	uint32_t total = atomic_load(&cl->limits[RR_NET_POOL_NORMAL]) +
	                 atomic_load(&cl->limits[RR_NET_POOL_MONITOR]) +
	                 atomic_load(&cl->limits[RR_NET_POOL_ADMIN]);
	bool room = connections_in_use(cl) < total;

	for (size_t i = 0; i < cl->cap && slot == NULL && room; i++) {
		if (!cl->slots[i].in_use) {
			slot = &cl->slots[i];
		}
	}

	if (slot == NULL) {
		refuse(cl, a->conn);
		a->conn = NULL;

		if (hooked) {
			rr_hooks_after_accept(&ev, RR_EXT_ACCEPT_AT_LIMIT);
		}

		return;
	}

	memset(slot, 0, sizeof(*slot));
	slot->owner = cl;
	slot->conn = a->conn;
	slot->hello = a->client;
	memcpy(slot->principal, a->principal, sizeof(slot->principal));
	slot->session_id = cl->next_session++;
	slot->loop = &cl->loops[slot->session_id % cl->loop_count];
	slot->principal_hash = hooked ? ev.principal_hash : 0;
	slot->start_us = hooked ? ev.start_us : 0;
	slot->pool = -1;
	slot->in_use = true;
	atomic_store(&slot->done, false);
	a->conn = NULL;

	if (hooked) {
		ev.session_id = slot->session_id;
		rr_hooks_after_accept(&ev, RR_EXT_ACCEPT_OK);
	}

	rr_net_client_loop_post(slot);
}

void rr_net_clients_destroy(rr_net_clients_t *cl)
{
	if (cl == NULL) {
		return;
	}

	rr_net_client_loops_stop(cl);
	rr_free(cl->slots);
	rr_free(cl);
}
