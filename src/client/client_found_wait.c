/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"

_Static_assert(RRC_FOUND_NODES_MAX <= 32u, "a node is one bit of a uint32_t mask");

#define POLL_MS 500u
#define CONNECT_MS_MAX 2000u

static int row_is_node(const rrc_node_t *r, const rrci_addr_t *n, int answered_here)
{
	if (r->port == 0) {
		return r->self && answered_here;
	}

	return r->port == n->port && strcmp(r->host, n->host) == 0;
}

/* Only the list of the leader says whether it lists and has a report of every node. */
static void read_view(const rrc_node_list_t *rows, const rrc_node_addrs_t *nodes, size_t from,
                      rrc_found_wait_t *out)
{
	size_t row_count = rrc_node_list_count(rows);
	int is_leader = 0;

	for (size_t r = 0; r < row_count; r++) {
		if (rrc_node_list_at(rows, r)->leader) {
			out->leader_known = 1;
			is_leader = is_leader || rrc_node_list_at(rows, r)->self;
		}
	}

	if (!is_leader) {
		return;
	}

	out->leader_view = 1;

	for (size_t r = 0; r < row_count; r++) {
		if (rrc_node_list_at(rows, r)->self) {
			out->founded = rrc_node_list_at(rows, r)->founded;
		}
	}

	for (size_t j = 0; j < nodes->count; j++) {
		uint32_t bit = 1u << j;

		for (size_t r = 0; r < row_count; r++) {
			const rrc_node_t *row = rrc_node_list_at(rows, r);

			if (row_is_node(row, &nodes->addr[j], j == from)) {
				out->listed |= bit;
				out->reported =
				    row->state != RRC_HEALTH_UNKNOWN ? out->reported | bit : out->reported & ~bit;
			}
		}
	}
}

static void ask_node(const rrc_options_t *base, const rrc_node_addrs_t *nodes, size_t i,
                     rrc_found_wait_t *out)
{
	rrc_options_t o = *base;
	rrc_conn_t *c = NULL;
	rrc_node_list_t *rows = NULL;
	char host[sizeof(nodes->addr[i].host)];

	memcpy(host, nodes->addr[i].host, sizeof(host));
	o.host = host;
	o.port = nodes->addr[i].port;
	o.timeout_ms = base->timeout_ms == 0 || base->timeout_ms > CONNECT_MS_MAX ? CONNECT_MS_MAX
	                                                                          : base->timeout_ms;

	if (rrc_connect(&o, &c) != RRC_OK) {
		return;
	}

	if (rrc_node_list(c, &rows) == RRC_OK) {
		out->answered |= 1u << i;
		read_view(rows, nodes, i, out);
		rrc_node_list_free(rows);
	}

	rrc_close(c);
}

static int is_healthy(const rrc_found_wait_t *w, size_t count)
{
	uint32_t all = (uint32_t) ((1ull << count) - 1u);

	return w->leader_view && w->founded && (w->listed & all) == all && (w->reported & all) == all;
}

static rrc_status_t wait_passes(const rrc_options_t *base, const rrc_node_addrs_t *nodes,
                                uint32_t wait_ms, rrc_found_wait_t *w)
{
	uint64_t start = 0;
	uint64_t now = 0;

	if (rr_clock_monotonic_us(&start) != RR_OK) {
		return RRC_ERR_IO;
	}

	for (;;) {
		memset(w, 0, sizeof(*w));

		for (size_t i = 0; i < nodes->count; i++) {
			ask_node(base, nodes, i, w);
		}

		if (is_healthy(w, nodes->count)) {
			return RRC_OK;
		}

		if (rr_clock_monotonic_us(&now) != RR_OK) {
			return RRC_ERR_IO;
		}

		if (now - start >= (uint64_t) wait_ms * 1000ull) {
			return RRC_ERR_TIMEOUT;
		}

		rr_clock_sleep_ms(POLL_MS);
	}
}

rrc_status_t rrc_found_wait(const rrc_options_t *base, const rrc_node_addrs_t *nodes,
                            uint32_t wait_ms, rrc_found_wait_t **out)
{
	if (out != NULL) {
		*out = NULL;
	}

	if (base == NULL || nodes == NULL || out == NULL || nodes->count < RRC_FOUND_NODES_MIN) {
		return RRC_ERR_ARG;
	}

	rrc_found_wait_t *w = RR_NEW(RR_MEM_CLIENT, rrc_found_wait_t);

	if (w == NULL) {
		return RRC_ERR_NOMEM;
	}

	rrc_status_t st = wait_passes(base, nodes, wait_ms, w);

	if (st == RRC_OK || st == RRC_ERR_TIMEOUT) {
		*out = w;
	} else {
		rr_free(w);
	}

	return st;
}

void rrc_found_wait_free(rrc_found_wait_t *wait)
{
	rr_free(wait);
}
