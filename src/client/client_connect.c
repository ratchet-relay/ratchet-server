/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"

char *rrci_str_copy(const char *s)
{
	if (s == NULL) {
		return NULL;
	}

	size_t n = strlen(s) + 1;
	char *out = rr_alloc(RR_MEM_CLIENT, n);

	if (out != NULL) {
		memcpy(out, s, n);
	}

	return out;
}

/* The setters check each value: what is left is whether the node and the TLS files were set. */
static int options_valid(const rrc_options_t *o)
{
	return o != NULL && o->host != NULL && o->cert_file != NULL;
}

void rrc_close(rrc_conn_t *c)
{
	if (c == NULL) {
		return;
	}

	rrci_link_end(c);
	rr_free(c->pub_ring);
	rrci_buf_free(&c->pub_buf);
	SSL_CTX_free(c->ctx);
	rr_free(c->host);
	rr_free(c->cert_file);
	rr_free(c->key_file);
	rr_free(c->ca_file);
	rr_free(c->server_id);
	rr_free(c);
}

rrc_status_t rrc_connect(const rrc_options_t *opts, rrc_conn_t **out)
{
	return rrc_connect_ex(opts, out, NULL, NULL);
}

rrc_status_t rrc_connect_ex(const rrc_options_t *opts, rrc_conn_t **out, int *server_error,
                            rrc_versions_t *node_versions)
{
	if (server_error != NULL) {
		*server_error = RRC_SRV_NONE;
	}

	if (node_versions != NULL) {
		*node_versions = (rrc_versions_t) {0, 0};
	}

	if (!options_valid(opts) || out == NULL) {
		return RRC_ERR_ARG;
	}

	rrc_conn_t *c = RR_NEW(RR_MEM_CLIENT, rrc_conn_t);

	if (c == NULL) {
		return RRC_ERR_NOMEM;
	}

	c->sock.fd = -1;
	c->rejection.ext = c->rej_ext;
	c->rejection.text = c->rej_text;
	c->host = rrci_str_copy(opts->host);
	c->port = opts->port;
	c->cert_file = rrci_str_copy(opts->cert_file);
	c->key_file = rrci_str_copy(opts->key_file);
	c->ca_file = rrci_str_copy(opts->ca_file);
	c->server_id = rrci_str_copy(opts->server_id);
	c->timeout_ms = opts->timeout_ms != 0 ? opts->timeout_ms : RRC_TIMEOUT_MS_DEFAULT;
	c->max_redirects = opts->max_redirects;
	c->redirect_group = RRC_GROUP_NONE;
	c->next_id = 1;

	rrc_status_t rc = RRC_OK;

	if (c->host == NULL || c->cert_file == NULL || c->key_file == NULL || c->ca_file == NULL ||
	    (opts->server_id != NULL && c->server_id == NULL)) {
		rc = RRC_ERR_NOMEM;
	} else {
		rc = rrci_link_open(c);
	}

	if (rc != RRC_OK) {
		if (rc == RRC_ERR_SERVER && server_error != NULL) {
			*server_error = c->server_error;
		}

		if (rc == RRC_ERR_VERSION && node_versions != NULL) {
			*node_versions = c->node_versions;
		}

		rrc_close(c);
		return rc;
	}

	*out = c;
	return RRC_OK;
}

rrc_status_t rrc_set_timeout(rrc_conn_t *c, uint32_t timeout_ms)
{
	if (c == NULL) {
		return RRC_ERR_ARG;
	}

	c->timeout_ms = timeout_ms != 0 ? timeout_ms : RRC_TIMEOUT_MS_DEFAULT;

	if (c->sock.fd >= 0 && rr_socket_set_timeout(&c->sock, c->timeout_ms) != RR_OK) {
		return RRC_ERR_IO;
	}

	return RRC_OK;
}

const rrc_server_info_t *rrc_server_info(const rrc_conn_t *c)
{
	return &c->info;
}

int rrc_last_server_error(const rrc_conn_t *c)
{
	return c->server_error;
}

void rrc_last_node_versions(const rrc_conn_t *c, rrc_versions_t *out)
{
	if (out != NULL) {
		*out = c->node_versions;
	}
}

int rrc_conn_deprecated(const rrc_conn_t *c, uint16_t *last_version)
{
	if (last_version != NULL) {
		*last_version = c->last_version;
	}

	return c->last_version != 0 ? 1 : 0;
}

void rrc_protocol_versions(rrc_versions_t *out)
{
	if (out != NULL) {
		*out = (rrc_versions_t) {RR_NET_CLIENT_VERSION_MIN, RR_NET_CLIENT_VERSION};
	}
}

const rrc_rejection_t *rrc_last_rejection(const rrc_conn_t *c)
{
	return &c->rejection;
}

void rrci_redirect_keep(rrc_conn_t *c, const rr_net_redirect_t *r)
{
	snprintf(c->redirect_host, sizeof(c->redirect_host), "%s", r->host);
	c->redirect_port = r->port;
	c->redirect_group = r->group_id;
	c->redirect_term = r->term;
	c->redirect_leads = r->role == RR_NET_REDIRECT_LEADER;
}

uint32_t rrc_redirect_group(const rrc_conn_t *c)
{
	return c != NULL ? c->redirect_group : RRC_GROUP_NONE;
}

uint64_t rrc_redirect_term(const rrc_conn_t *c)
{
	return c != NULL && c->redirect_group != RRC_GROUP_NONE ? c->redirect_term : 0;
}

int rrc_redirect_leads(const rrc_conn_t *c)
{
	return c != NULL && c->redirect_group != RRC_GROUP_NONE && c->redirect_leads ? 1 : 0;
}

rrc_status_t rrc_redirect_target(const rrc_conn_t *c, const char **host, uint16_t *port)
{
	if (c == NULL || host == NULL || port == NULL || c->redirect_host[0] == '\0') {
		return RRC_ERR_ARG;
	}

	*host = c->redirect_host;
	*port = c->redirect_port;
	return RRC_OK;
}

const char *rrc_peer_host(const rrc_conn_t *c)
{
	return c->host;
}

uint16_t rrc_peer_port(const rrc_conn_t *c)
{
	return c->port;
}
