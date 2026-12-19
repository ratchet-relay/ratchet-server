/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"

/* 0 unless s has 1 to max bytes; else 1 and *out is a copy, NULL when out of memory. */
static int copy_bounded(const char *s, size_t max, char **out)
{
	if (s == NULL) {
		return 0;
	}

	size_t n = strnlen(s, max + 1u);

	if (n == 0 || n > max) {
		return 0;
	}

	*out = rrci_str_copy(s);
	return 1;
}

rrc_status_t rrc_options_new(rrc_options_t **out)
{
	if (out == NULL) {
		return RRC_ERR_ARG;
	}

	*out = RR_NEW(RR_MEM_CLIENT, rrc_options_t);

	if (*out == NULL) {
		return RRC_ERR_NOMEM;
	}

	(*out)->max_redirects = RRC_REDIRECTS_DEFAULT;
	return RRC_OK;
}

void rrc_options_free(rrc_options_t *opts)
{
	if (opts == NULL) {
		return;
	}

	rr_free(opts->host);
	rr_free(opts->cert_file);
	rr_free(opts->key_file);
	rr_free(opts->ca_file);
	rr_free(opts->server_id);
	rr_free(opts);
}

rrc_status_t rrc_options_set_node(rrc_options_t *opts, const char *host, uint16_t port)
{
	char *copy = NULL;

	if (opts == NULL || port == 0 || !copy_bounded(host, RRC_NODE_HOST_MAX, &copy)) {
		return RRC_ERR_ARG;
	}

	if (copy == NULL) {
		return RRC_ERR_NOMEM;
	}

	rr_free(opts->host);
	opts->host = copy;
	opts->port = port;
	return RRC_OK;
}

rrc_status_t rrc_options_set_tls(rrc_options_t *opts, const char *cert_file, const char *key_file,
                                 const char *ca_file)
{
	if (opts == NULL || cert_file == NULL || cert_file[0] == '\0' || key_file == NULL ||
	    key_file[0] == '\0' || ca_file == NULL || ca_file[0] == '\0') {
		return RRC_ERR_ARG;
	}

	char *cert = rrci_str_copy(cert_file);
	char *key = rrci_str_copy(key_file);
	char *ca = rrci_str_copy(ca_file);

	if (cert == NULL || key == NULL || ca == NULL) {
		rr_free(cert);
		rr_free(key);
		rr_free(ca);
		return RRC_ERR_NOMEM;
	}

	rr_free(opts->cert_file);
	rr_free(opts->key_file);
	rr_free(opts->ca_file);
	opts->cert_file = cert;
	opts->key_file = key;
	opts->ca_file = ca;
	return RRC_OK;
}

rrc_status_t rrc_options_set_server_id(rrc_options_t *opts, const char *server_id)
{
	char *copy = NULL;

	if (opts == NULL ||
	    (server_id != NULL && !copy_bounded(server_id, RRC_ACL_PRINCIPAL_MAX, &copy))) {
		return RRC_ERR_ARG;
	}

	if (server_id != NULL && copy == NULL) {
		return RRC_ERR_NOMEM;
	}

	rr_free(opts->server_id);
	opts->server_id = copy;
	return RRC_OK;
}

rrc_status_t rrc_options_set_timeout_ms(rrc_options_t *opts, uint32_t timeout_ms)
{
	if (opts == NULL) {
		return RRC_ERR_ARG;
	}

	opts->timeout_ms = timeout_ms;
	return RRC_OK;
}

rrc_status_t rrc_options_set_max_redirects(rrc_options_t *opts, uint32_t max_redirects)
{
	if (opts == NULL) {
		return RRC_ERR_ARG;
	}

	opts->max_redirects = max_redirects;
	return RRC_OK;
}
