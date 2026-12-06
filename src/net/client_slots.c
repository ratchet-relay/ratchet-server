#include <openssl/rand.h>
#include <string.h>

#include "net_cert_internal.h"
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

	rr_net_client_limits_t lim = {hooks->keepalive_ms,     hooks->max_connections,
	                              hooks->txn_max_bytes,    hooks->txn_max_messages,
	                              hooks->txn_timeout_ms,   hooks->restricted,
	                              hooks->reserved_monitor, hooks->reserved_admin};

	rr_net_clients_set_limits(cl, &lim);
	cl->stopping = stopping;
	cl->next_session = base | 1u;
	cl->slots = rr_zalloc(RR_MEM_NET, cl->cap, sizeof(*cl->slots));
	cl->wakes = rr_zalloc(RR_MEM_NET, cl->cap, sizeof(*cl->wakes));

	if (cl->slots == NULL || cl->wakes == NULL || rr_net_cert_seen_create(&cl->certs) != RR_OK) {
		rr_net_cert_seen_destroy(cl->certs);
		rr_free(cl->slots);
		rr_free(cl->wakes);
		rr_free(cl);
		return NULL;
	}

	if (rr_mutex_init(&cl->wake_mu) != RR_OK) {
		rr_net_cert_seen_destroy(cl->certs);
		rr_free(cl->slots);
		rr_free(cl->wakes);
		rr_free(cl);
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
}

static void reap(rr_net_clients_t *cl)
{
	for (size_t i = 0; i < cl->cap; i++) {
		rr_net_client_slot_t *s = &cl->slots[i];

		if (s->in_use && atomic_load(&s->done)) {
			rr_status_t st = rr_thread_join(&s->thread, NULL);

			if (st != RR_OK) {
				RR_LOG_ERROR("cannot join a client thread, status %d", (int) st);
			}

			s->in_use = false;
		}
	}
}

/* One best-effort write: the accept thread must not wait for a client that is refused. */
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

	slot->owner = cl;
	slot->conn = a->conn;
	slot->hello = a->client;
	memcpy(slot->principal, a->principal, sizeof(slot->principal));
	slot->session_id = cl->next_session++;
	slot->principal_hash = hooked ? ev.principal_hash : 0;
	slot->start_us = hooked ? ev.start_us : 0;
	slot->pool = -1;
	atomic_store(&slot->done, false);
	a->conn = NULL;

	if (rr_thread_create(&slot->thread, rr_net_client_main, slot) != RR_OK) {
		RR_LOG_ERROR("cannot start a client thread, closing the connection");
		rr_net_conn_free(slot->conn);
		slot->conn = NULL;

		if (hooked) {
			rr_hooks_after_accept(&ev, RR_EXT_ACCEPT_FAILED);
		}

		return;
	}

	slot->in_use = true;

	if (hooked) {
		ev.session_id = slot->session_id;
		rr_hooks_after_accept(&ev, RR_EXT_ACCEPT_OK);
	}
}

void rr_net_clients_destroy(rr_net_clients_t *cl)
{
	if (cl == NULL) {
		return;
	}

	for (size_t i = 0; i < cl->cap; i++) {
		if (cl->slots[i].in_use) {
			rr_status_t st = rr_thread_join(&cl->slots[i].thread, NULL);

			if (st != RR_OK) {
				RR_LOG_ERROR("cannot join a client thread, status %d", (int) st);
			}
		}
	}

	rr_mutex_destroy(&cl->wake_mu);
	rr_net_cert_seen_destroy(cl->certs);
	rr_free(cl->wakes);
	rr_free(cl->slots);
	rr_free(cl);
}
