/* SPDX-License-Identifier: Apache-2.0 */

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

static int options_valid(const rrc_options_t *o)
{
	return o != NULL && o->host != NULL && o->host[0] != '\0' && o->port != 0 &&
	       o->cert_file != NULL && o->key_file != NULL && o->ca_file != NULL &&
	       (o->server_id == NULL || o->server_id[0] != '\0');
}

void rrc_close(rrc_conn_t *c)
{
	if (c == NULL) {
		return;
	}

	rrci_link_close(c);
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
	if (!options_valid(opts) || out == NULL) {
		return RRC_ERR_ARG;
	}

	rrc_conn_t *c = RR_NEW(RR_MEM_CLIENT, rrc_conn_t);

	if (c == NULL) {
		return RRC_ERR_NOMEM;
	}

	c->sock.fd = -1;
	c->host = rrci_str_copy(opts->host);
	c->port = opts->port;
	c->cert_file = rrci_str_copy(opts->cert_file);
	c->key_file = rrci_str_copy(opts->key_file);
	c->ca_file = rrci_str_copy(opts->ca_file);
	c->server_id = rrci_str_copy(opts->server_id);
	c->timeout_ms = opts->timeout_ms != 0 ? opts->timeout_ms : RRC_TIMEOUT_MS_DEFAULT;
	c->max_redirects = opts->max_redirects != 0 ? opts->max_redirects : RRC_REDIRECTS_DEFAULT;
	c->next_id = 1;

	rrc_status_t rc = RRC_OK;

	if (c->host == NULL || c->cert_file == NULL || c->key_file == NULL || c->ca_file == NULL ||
	    (opts->server_id != NULL && c->server_id == NULL)) {
		rc = RRC_ERR_NOMEM;
	} else {
		rc = rrci_link_open(c);
	}

	if (rc != RRC_OK) {
		rrc_close(c);
		return rc;
	}

	*out = c;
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

const rrc_rejection_t *rrc_last_rejection(const rrc_conn_t *c)
{
	return &c->rejection;
}

const char *rrc_peer_host(const rrc_conn_t *c)
{
	return c->host;
}

uint16_t rrc_peer_port(const rrc_conn_t *c)
{
	return c->port;
}
