/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "net_peers_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/frame.h"
#include "ratchet/platform/wakeup.h"

rr_net_link_t *rr_net_find_link(rr_net_peers_t *p, int32_t id)
{
	for (size_t i = 0; i < p->link_count; i++) {
		if (p->links[i].in_use && p->links[i].active && p->links[i].id == id) {
			return &p->links[i];
		}
	}

	return NULL;
}

static rr_status_t validate(const rr_net_peers_config_t *cfg)
{
	if (cfg->node_id <= 0 || cfg->cert_path == NULL || cfg->key_path == NULL ||
	    cfg->ca_path == NULL || cfg->listen_addr == NULL || cfg->peer_count > RR_NET_LINKS_MAX ||
	    cfg->threads > RR_NET_LINKS_MAX || (cfg->peer_count > 0 && cfg->peers == NULL)) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < cfg->peer_count; i++) {
		const rr_net_peer_t *a = &cfg->peers[i];

		if (a->id <= 0 || a->id == cfg->node_id || a->host == NULL || a->host[0] == '\0' ||
		    strlen(a->host) > RR_NODE_HOST_MAX || a->port == 0) {
			return RR_ERR_INVALID;
		}

		for (size_t j = 0; j < i; j++) {
			if (cfg->peers[j].id == a->id ||
			    (cfg->peers[j].port == a->port && strcmp(cfg->peers[j].host, a->host) == 0)) {
				return RR_ERR_INVALID;
			}
		}
	}

	return RR_OK;
}

rr_status_t rr_net_link_init(rr_net_peers_t *p, rr_net_link_t *l, const rr_net_peer_t *peer)
{
	l->owner = p;
	l->id = peer->id;
	l->port = peer->port;
	l->dial = peer->id > p->node_id;
	snprintf(l->host, sizeof(l->host), "%s", peer->host);
	atomic_init(&l->kill, false);
	l->loop = &p->loops[(size_t) (l - p->links) % p->loop_count];
	l->dial_sock.fd = -1;

	rr_status_t st = rr_mutex_init(&l->mu);

	l->mu_ready = st == RR_OK;
	return st;
}

void rr_net_link_destroy(rr_net_link_t *l)
{
	rr_net_conn_free(l->pending);
	l->pending = NULL;
	rr_net_out_free_all(l);

	if (l->mu_ready) {
		rr_mutex_destroy(&l->mu);
		l->mu_ready = false;
	}
}

void rr_net_peers_stop(rr_net_peers_t *p)
{
	if (p == NULL) {
		return;
	}

	atomic_store(&p->stopping, true);
	rr_net_loop_wake_all(p);

	if (p->accept_ev_ready) {
		rr_evloop_wake(&p->accept_ev);
	}

	rr_net_resolve_stop(p);

	for (size_t i = 0; i < p->loop_count; i++) {
		rr_net_loop_join(&p->loops[i]);
	}

	/* The resolver may finish one lookup first, as a dial to that host did before. */
	if (p->res_started) {
		rr_status_t st = rr_thread_join(&p->res_thread, NULL);

		if (st != RR_OK) {
			RR_LOG_ERROR("cannot join the resolver thread, status %d", (int) st);
		}
	}

	if (p->accept_started) {
		rr_status_t st = rr_thread_join(&p->accept_thread, NULL);

		if (st != RR_OK) {
			RR_LOG_ERROR("cannot join the listener thread, status %d", (int) st);
		}
	}

	if (p->accept_ev_ready) {
		rr_evloop_destroy(&p->accept_ev);
	}

	rr_free(p->accepting);

	rr_net_clients_destroy(p->clients);

	for (size_t i = 0; i < p->link_count; i++) {
		if (p->links[i].in_use) {
			rr_net_link_destroy(&p->links[i]);
		}
	}

	while (p->in_head != NULL) {
		rr_net_in_t *item = p->in_head;

		p->in_head = item->next;
		rr_net_in_free(item);
	}

	for (size_t i = 0; i < p->loop_count; i++) {
		rr_net_loop_destroy(&p->loops[i]);
	}

	if (p->res_ready) {
		rr_cond_destroy(&p->res_cv);
		rr_mutex_destroy(&p->res_mu);
	}

	rr_socket_close(&p->listener);

	rr_net_peers_tls_free(p);

	if (p->in_mu_ready) {
		rr_mutex_destroy(&p->in_mu);
	}

	if (p->links_mu_ready) {
		rr_mutex_destroy(&p->links_mu);
	}

	rr_free(p->links);
	rr_free(p->loops);
	rr_free(p);
}

void rr_net_peers_set_handshake_timeout(rr_net_peers_t *p, uint32_t ms)
{
	atomic_store(&p->handshake_ms, ms != 0 ? ms : RR_NET_HANDSHAKE_MS_DEFAULT);
}

#ifdef RR_TEST_HOOKS
void rr_net_peers_test_set_idle_ms(rr_net_peers_t *p, uint32_t ms)
{
	atomic_store(&p->test_idle_ms, ms != 0 ? ms : RR_NET_IDLE_MS);

	/* Each live link sets its deadline again from the new limit. */
	if (rr_mutex_lock(&p->links_mu) != RR_OK) {
		return;
	}

	for (size_t i = 0; i < p->link_count; i++) {
		if (p->links[i].in_use && p->links[i].active) {
			rr_net_loop_post(&p->links[i]);
		}
	}

	rr_status_t st = rr_mutex_unlock(&p->links_mu);

	RR_UNUSED(st);
}

size_t rr_net_peers_test_park(rr_net_peers_t *p, uint32_t at)
{
	if (at > RR_NET_TEST_PARK_RAN) {
		at = RR_NET_TEST_PARK_OFF;
	}

	atomic_store(&p->test_park_at, at);
	return at == RR_NET_TEST_PARK_OFF ? 0 : atomic_load(&p->test_parked[at]);
}
#endif

uint16_t rr_net_peers_port(const rr_net_peers_t *p)
{
	uint16_t port = 0;
	rr_status_t st = rr_socket_port(&p->listener, &port);

	return st == RR_OK ? port : 0;
}

static rr_status_t start_threads(rr_net_peers_t *p)
{
	for (size_t i = 0; i < p->link_count; i++) {
		rr_net_loop_post(&p->links[i]);
	}

	for (size_t i = 0; i < p->loop_count; i++) {
		rr_status_t st = rr_net_loop_start(&p->loops[i]);

		if (st != RR_OK) {
			return st;
		}
	}

	rr_status_t st = rr_thread_create(&p->res_thread, rr_net_resolve_main, p);

	if (st != RR_OK) {
		return st;
	}

	p->res_started = true;
	st = rr_thread_create(&p->accept_thread, rr_net_accept_main, p);
	p->accept_started = st == RR_OK;
	return st;
}

/* The loop of the listener and its handshake places: one per connection the limits allow. */
static rr_status_t build_listener(rr_net_peers_t *p, const rr_net_peers_config_t *cfg)
{
	rr_status_t st = rr_socket_set_nonblocking(&p->listener, true);

	if (st != RR_OK) {
		return st;
	}

	st = rr_evloop_create(&p->accept_ev);
	p->accept_ev_ready = st == RR_OK;

	if (st != RR_OK) {
		return st;
	}

	p->accept_cap = RR_NET_LINKS_MAX;

	if (cfg->clients != NULL) {
		p->accept_cap += (size_t) cfg->clients->max_connections + cfg->clients->reserved_monitor +
		                 cfg->clients->reserved_admin;
	}

	p->accepting = rr_zalloc(RR_MEM_NET, p->accept_cap, sizeof(*p->accepting));
	return p->accepting != NULL ? RR_OK : RR_ERR_NOMEM;
}

static rr_status_t build_loops(rr_net_peers_t *p, size_t count)
{
	rr_status_t st = rr_mutex_init(&p->res_mu);

	if (st != RR_OK) {
		return st;
	}

	st = rr_cond_init(&p->res_cv);

	if (st != RR_OK) {
		rr_mutex_destroy(&p->res_mu);
		return st;
	}

	p->res_ready = true;
	p->loops = rr_zalloc(RR_MEM_NET, count, sizeof(*p->loops));

	if (p->loops == NULL) {
		return RR_ERR_NOMEM;
	}

	for (size_t i = 0; i < count; i++) {
		p->loop_count++;
		st = rr_net_loop_init(p, &p->loops[i]);

		if (st != RR_OK) {
			return st;
		}
	}

	return RR_OK;
}

static rr_status_t build(rr_net_peers_t *p, const rr_net_peers_config_t *cfg)
{
	rr_status_t st = rr_net_peers_tls_init(p, cfg);

	if (st != RR_OK) {
		return st;
	}

	st = rr_mutex_init(&p->in_mu);

	if (st != RR_OK) {
		return st;
	}

	p->in_mu_ready = true;

	st = rr_mutex_init(&p->links_mu);

	if (st != RR_OK) {
		return st;
	}

	p->links_mu_ready = true;

	st = build_loops(p, cfg->threads != 0 ? cfg->threads : 1u);

	if (st != RR_OK) {
		return st;
	}

	if (cfg->clients != NULL) {
		p->clients = rr_net_clients_create(cfg->clients, &p->stopping);

		if (p->clients == NULL) {
			return RR_ERR_INVALID;
		}
	}

	p->links = rr_zalloc(RR_MEM_NET, RR_NET_LINKS_MAX, sizeof(*p->links));

	if (p->links == NULL) {
		return RR_ERR_NOMEM;
	}

	for (size_t i = 0; i < cfg->peer_count; i++) {
		p->link_count++;
		p->links[i].in_use = true;
		p->links[i].active = true;
		st = rr_net_link_init(p, &p->links[i], &cfg->peers[i]);

		if (st != RR_OK) {
			return st;
		}
	}

	st = rr_socket_listen(cfg->listen_addr, cfg->listen_port, &p->listener);

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot listen, status %d (listen_addr = %s, listen_port = %u)", (int) st,
		             cfg->listen_addr, (unsigned) cfg->listen_port);
		return st;
	}

	st = build_listener(p, cfg);

	if (st != RR_OK) {
		return st;
	}

	return start_threads(p);
}

rr_status_t rr_net_peers_start(const rr_net_peers_config_t *cfg, rr_net_peers_t **out)
{
	rr_status_t st = validate(cfg);

	if (st != RR_OK) {
		return st;
	}

	rr_net_peers_t *p = RR_NEW(RR_MEM_NET, rr_net_peers_t);

	if (p == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_socket_init();
	p->listener.fd = -1;
	p->node_id = cfg->node_id;
	atomic_init(&p->fresh, cfg->fresh);
	p->queue_bytes = cfg->queue_bytes != 0 ? cfg->queue_bytes : RR_NET_QUEUE_BYTES_DEFAULT;
	p->frame_bytes = cfg->frame_bytes != 0 ? cfg->frame_bytes : RR_NET_FRAME_BYTES_DEFAULT;
	rr_net_peers_set_handshake_timeout(p, cfg->handshake_timeout_ms);
#ifdef RR_TEST_HOOKS
	atomic_init(&p->test_idle_ms, RR_NET_IDLE_MS);
	atomic_init(&p->test_park_at, RR_NET_TEST_PARK_OFF);

	for (size_t i = 0; i <= RR_NET_TEST_PARK_RAN; i++) {
		atomic_init(&p->test_parked[i], 0u);
	}
#endif

	if (p->frame_bytes > RR_NET_FRAME_CHUNK_MAX) {
		p->frame_bytes = RR_NET_FRAME_CHUNK_MAX;
	}
	p->wake = cfg->wake;
	p->wake_ctx = cfg->ctx;
	atomic_init(&p->stopping, false);
	atomic_init(&p->in_count, 0);

	st = build(p, cfg);

	if (st != RR_OK) {
		rr_net_peers_stop(p);
		return st;
	}

	*out = p;
	return RR_OK;
}
