/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"

/* The own row of the answering node may carry no address: base names that node. */
static int same_address(const rrc_node_t *r, const rrc_options_t *base, const char *host,
                        uint16_t port)
{
	const char *row_host = r->port == 0 ? base->host : r->host;
	uint16_t row_port = r->port == 0 ? base->port : r->port;

	return row_port == port && strcmp(row_host, host) == 0;
}

static void add_row(rrc_found_node_t *list, size_t at, const rrc_node_t *r,
                    const rrc_options_t *base)
{
	list[at].port = r->port == 0 ? base->port : r->port;
	snprintf(list[at].host, sizeof(list[at].host), "%s", r->port == 0 ? base->host : r->host);
}

/* Voters first, then the other members, then the new node. Returns the count, 0 for too many. */
static size_t build_list(const rrc_node_t *rows, size_t n, const rrc_options_t *base,
                         const char *host, uint16_t port, rrc_found_node_t *list, unsigned *voters)
{
	size_t count = 0;

	for (int pass = 0; pass < 2; pass++) {
		for (size_t i = 0; i < n; i++) {
			if ((rows[i].voting != 0) != (pass == 0)) {
				continue;
			}

			if (count + 1 >= RRC_FOUND_NODES_MAX) {
				return 0;
			}

			add_row(list, count++, &rows[i], base);
		}

		if (pass == 0) {
			*voters = (unsigned) count;
		}
	}

	list[count].port = port;
	snprintf(list[count].host, sizeof(list[count].host), "%s", host);
	return count + 1;
}

/* A node that answers FORMING has no saved list: only a removal that has not applied lists it. */
static rrc_status_t check_listed(const rrc_options_t *base, const char *host, uint16_t port,
                                 rrc_found_joiner_t *out)
{
	rrc_options_t o = *base;
	rrc_conn_t *c = NULL;
	rrc_node_t *rows = NULL;
	size_t n = 0;

	o.host = rrci_str_copy(host);
	o.port = port;

	if (o.host == NULL) {
		return RRC_ERR_NOMEM;
	}

	rrc_status_t st = rrc_connect(&o, &c);

	rr_free(o.host);

	if (st != RRC_OK) {
		return st;
	}

	st = rrc_node_list(c, &rows, &n);

	int error = st == RRC_ERR_SERVER ? rrc_last_server_error(c) : RRC_SRV_NONE;

	if (st == RRC_OK) {
		rrc_node_free(rows);
	} else if (error == RRC_SRV_FOUNDED) {
		st = RRC_OK;
	} else if (error == RRC_SRV_FORMING) {
		out->server_error = RRC_SRV_BUSY;
	} else {
		out->server_error = error;
	}

	rrc_close(c);
	return st;
}

rrc_status_t rrc_found_joiner(rrc_conn_t *cluster, const rrc_options_t *base, const char *host,
                              uint16_t port, rrc_found_joiner_t *out)
{
	rrc_node_t *rows = NULL;
	size_t n = 0;
	rrc_cluster_settings_t settings;
	rrc_found_node_t list[RRC_FOUND_NODES_MAX];
	size_t count;
	rrc_options_t o;
	rrc_conn_t *c = NULL;
	uint32_t digest = 0;
	rrc_status_t st;

	if (cluster == NULL || base == NULL || host == NULL || port == 0 || out == NULL) {
		return RRC_ERR_ARG;
	}

	memset(out, 0, sizeof(*out));
	st = rrc_cluster_settings(cluster, &settings);

	if (st == RRC_OK) {
		st = rrc_node_list(cluster, &rows, &n);
	}

	if (st != RRC_OK) {
		return st;
	}

	for (size_t i = 0; i < n; i++) {
		if (same_address(&rows[i], base, host, port)) {
			rrc_node_free(rows);
			return check_listed(base, host, port, out);
		}
	}

	count = build_list(rows, n, base, host, port, list, &out->voters);
	rrc_node_free(rows);

	if (count == 0 || out->voters < 2) {
		return RRC_ERR_ARG;
	}

	o = *base;
	o.host = rrci_str_copy(host);
	o.port = port;

	if (o.host == NULL) {
		return RRC_ERR_NOMEM;
	}

	st = rrc_connect(&o, &c);
	rr_free(o.host);

	if (st != RRC_OK) {
		return st;
	}

	st = rrc_found_prepare(c, out->voters, &settings, list, count, &digest);

	if (st == RRC_OK) {
		st = rrc_found_commit(c, digest);
	}

	out->server_error = st == RRC_ERR_SERVER ? rrc_last_server_error(c) : RRC_SRV_NONE;
	out->prepared = st == RRC_OK;
	rrc_close(c);
	return st;
}
