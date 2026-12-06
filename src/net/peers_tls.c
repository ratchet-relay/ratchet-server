/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "net_peers_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"

static rr_net_tls_ref_t *ref_new(const char *cert, const char *key, const char *ca,
                                 const char *node_ca, rr_status_t *st)
{
	rr_net_tls_ref_t *r = RR_NEW(RR_MEM_NET, rr_net_tls_ref_t);

	if (r == NULL) {
		*st = RR_ERR_NOMEM;
		return NULL;
	}

	*st = rr_net_tls_create(cert, key, ca, node_ca, &r->tls);

	if (*st != RR_OK) {
		rr_free(r);
		return NULL;
	}

	atomic_init(&r->refs, 1);
	return r;
}

void rr_net_tls_ref_release(rr_net_tls_ref_t *r)
{
	if (r != NULL && atomic_fetch_sub(&r->refs, 1) == 1) {
		rr_net_tls_destroy(&r->tls);
		rr_free(r);
	}
}

rr_net_tls_ref_t *rr_net_peers_tls_acquire(rr_net_peers_t *p)
{
	rr_net_tls_ref_t *r = NULL;

	if (rr_mutex_lock(&p->tls_mu) != RR_OK) {
		return NULL;
	}

	r = p->tls;

	if (r != NULL) {
		atomic_fetch_add(&r->refs, 1);
	}

	rr_status_t st = rr_mutex_unlock(&p->tls_mu);

	RR_UNUSED(st);
	return r;
}

rr_status_t rr_net_peers_tls_init(rr_net_peers_t *p, const rr_net_peers_config_t *cfg)
{
	rr_status_t st = rr_mutex_init(&p->tls_mu);

	if (st != RR_OK) {
		return st;
	}

	p->tls_mu_ready = true;
	p->tls = ref_new(cfg->cert_path, cfg->key_path, cfg->ca_path, cfg->peer_ca_path, &st);

	if (p->tls != NULL) {
		atomic_store(&p->tls_loads, 1);

		if (rr_net_cert_node_address(cfg->cert_path, p->self_host, &p->self_port) != RR_OK) {
			p->self_host[0] = '\0';
			p->self_port = 0;
		}
	}

	return st;
}

void rr_net_peers_tls_free(rr_net_peers_t *p)
{
	rr_net_tls_ref_release(p->tls);
	p->tls = NULL;

	if (p->tls_mu_ready) {
		rr_mutex_destroy(&p->tls_mu);
		p->tls_mu_ready = false;
	}
}

rr_status_t rr_net_peers_reload_tls(rr_net_peers_t *p, const char *cert, const char *key,
                                    const char *ca, const char *peer_ca)
{
	rr_net_tls_ref_t *cur = rr_net_peers_tls_acquire(p);

	if (cur == NULL) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = RR_OK;
	rr_net_tls_ref_t *fresh = ref_new(cert, key, ca, peer_ca, &st);

	rr_net_tls_ref_release(cur);

	if (fresh == NULL) {
		return st;
	}

	char host[RR_NODE_HOST_MAX + 1] = "";
	uint16_t port = 0;
	rr_status_t ast = rr_net_cert_node_address(cert, host, &port);

	if (ast != RR_OK && ast != RR_ERR_NOT_FOUND) {
		port = 0;
		host[0] = '\0';
	}

	if (ast == RR_ERR_INVALID || port != p->self_port || strcmp(host, p->self_host) != 0) {
		RR_LOG_ERROR("reload: the node address of the new certificate is not the address of this "
		             "node, restart to change it (tls_cert = %s, new %s:%u, running %s:%u)",
		             cert, host, (unsigned) port, p->self_host, (unsigned) p->self_port);
		rr_net_tls_ref_release(fresh);
		return RR_ERR_INVALID;
	}

	if (rr_mutex_lock(&p->tls_mu) != RR_OK) {
		rr_net_tls_ref_release(fresh);
		return RR_ERR_IO;
	}

	rr_net_tls_ref_t *old = p->tls;

	p->tls = fresh;
	atomic_fetch_add(&p->tls_loads, 1);
	st = rr_mutex_unlock(&p->tls_mu);
	RR_UNUSED(st);
	rr_net_tls_ref_release(old);
	return RR_OK;
}

uint64_t rr_net_peers_tls_loads(const rr_net_peers_t *p)
{
	return atomic_load(&p->tls_loads);
}
