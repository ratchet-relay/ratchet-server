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

static void add_row(rrc_node_addrs_t *list, const rrc_node_t *r, const rrc_options_t *base)
{
	rrci_addr_t *a = &list->addr[list->count++];

	a->port = r->port == 0 ? base->port : r->port;
	snprintf(a->host, sizeof(a->host), "%s", r->port == 0 ? base->host : r->host);
}

/* Voters first, then the other members, then the new node. 0 when there are too many. */
static int build_list(const rrc_node_list_t *rows, const rrc_options_t *base, const char *host,
                      uint16_t port, rrc_node_addrs_t *list, unsigned *voters)
{
	list->count = 0;

	for (int pass = 0; pass < 2; pass++) {
		for (size_t i = 0; i < rrc_node_list_count(rows); i++) {
			const rrc_node_t *r = rrc_node_list_at(rows, i);

			if ((r->voting != 0) != (pass == 0)) {
				continue;
			}

			if (list->count + 1 >= RRC_FOUND_NODES_MAX) {
				return 0;
			}

			add_row(list, r, base);
		}

		if (pass == 0) {
			*voters = (unsigned) list->count;
		}
	}

	rrci_addr_t *a = &list->addr[list->count++];

	a->port = port;
	snprintf(a->host, sizeof(a->host), "%s", host);
	return 1;
}

/* A node that answers FORMING has no saved list: only a removal that has not applied lists it. */
static rrc_status_t check_listed(const rrc_options_t *base, const char *host, uint16_t port,
                                 rrc_found_joiner_t *out)
{
	rrc_options_t o = *base;
	rrc_conn_t *c = NULL;
	rrc_node_list_t *rows = NULL;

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

	st = rrc_node_list(c, &rows);

	int error = st == RRC_ERR_SERVER ? rrc_last_server_error(c) : RRC_SRV_NONE;

	if (st == RRC_OK) {
		rrc_node_list_free(rows);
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

/* The joiner result lives in cluster: it is written last, after the requests on cluster. */
static rrc_status_t give(rrc_conn_t *cluster, const rrc_found_joiner_t *j,
                         const rrc_found_joiner_t **out, rrc_status_t st)
{
	cluster->result.u.joiner = *j;

	if (out != NULL) {
		*out = &cluster->result.u.joiner;
	}

	return st;
}

rrc_status_t rrc_found_joiner(rrc_conn_t *cluster, const rrc_options_t *base, const char *host,
                              uint16_t port, const rrc_found_joiner_t **out)
{
	rrc_node_list_t *rows = NULL;
	const rrc_cluster_settings_t *now = NULL;
	rrc_found_settings_t settings;
	rrc_node_addrs_t list;
	rrc_found_joiner_t j = {0, 0, RRC_SRV_NONE};
	rrc_options_t o;
	rrc_conn_t *c = NULL;
	uint32_t digest = 0;
	rrc_status_t st;

	if (out != NULL) {
		*out = NULL;
	}

	if (cluster == NULL || base == NULL || host == NULL || port == 0) {
		return RRC_ERR_ARG;
	}

	st = rrc_cluster_settings(cluster, &now);

	if (st == RRC_OK) {
		settings.values.max_frame_bytes = now->max_frame_bytes;
		settings.values.max_inflight_appends = now->max_inflight_appends;
		settings.values.min_voters = now->min_voters;
		settings.values.max_groups = now->max_groups;
		st = rrc_node_list(cluster, &rows);
	}

	if (st != RRC_OK) {
		return st;
	}

	for (size_t i = 0; i < rrc_node_list_count(rows); i++) {
		if (same_address(rrc_node_list_at(rows, i), base, host, port)) {
			rrc_node_list_free(rows);
			st = check_listed(base, host, port, &j);
			return give(cluster, &j, out, st);
		}
	}

	int fits = build_list(rows, base, host, port, &list, &j.voters);

	rrc_node_list_free(rows);

	if (!fits || j.voters < 2) {
		return give(cluster, &j, out, RRC_ERR_ARG);
	}

	o = *base;
	o.host = rrci_str_copy(host);
	o.port = port;

	if (o.host == NULL) {
		return give(cluster, &j, out, RRC_ERR_NOMEM);
	}

	st = rrc_connect(&o, &c);
	rr_free(o.host);

	if (st != RRC_OK) {
		return give(cluster, &j, out, st);
	}

	st = rrci_found_prepare(c, j.voters, &settings, &list, &digest);

	if (st == RRC_OK) {
		st = rrc_found_commit(c, digest);
	}

	j.server_error = st == RRC_ERR_SERVER ? rrc_last_server_error(c) : RRC_SRV_NONE;
	j.prepared = st == RRC_OK;
	rrc_close(c);
	return give(cluster, &j, out, st);
}
