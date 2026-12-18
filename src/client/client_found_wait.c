/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/platform/clock.h"

#define POLL_MS 500u
#define CONNECT_MS_MAX 2000u

static int row_is_node(const rrc_node_t *r, const rrc_found_node_t *n, int answered_here)
{
	if (r->port == 0) {
		return r->self && answered_here;
	}

	return r->port == n->port && strcmp(r->host, n->host) == 0;
}

/* Only the list of the leader says whether it lists and has a report of every node. */
static void read_view(const rrc_node_t *rows, size_t row_count, const rrc_found_node_t *nodes,
                      size_t count, size_t from, rrc_found_wait_t *out)
{
	int is_leader = 0;

	for (size_t r = 0; r < row_count; r++) {
		if (rows[r].leader) {
			out->leader_known = 1;
			is_leader = is_leader || rows[r].self;
		}
	}

	if (!is_leader) {
		return;
	}

	out->leader_view = 1;

	for (size_t r = 0; r < row_count; r++) {
		if (rows[r].self) {
			out->founded = rows[r].founded;
		}
	}

	for (size_t j = 0; j < count; j++) {
		for (size_t r = 0; r < row_count; r++) {
			if (row_is_node(&rows[r], &nodes[j], j == from)) {
				out->node[j].listed = 1;
				out->node[j].reported = rows[r].state != RRC_HEALTH_UNKNOWN;
			}
		}
	}
}

static void ask_node(const rrc_options_t *base, const rrc_found_node_t *nodes, size_t count,
                     size_t i, rrc_found_wait_t *out)
{
	rrc_options_t o = *base;
	rrc_conn_t *c = NULL;
	rrc_node_t *rows = NULL;
	size_t row_count = 0;
	char host[sizeof(nodes[i].host)];

	memcpy(host, nodes[i].host, sizeof(host));
	o.host = host;
	o.port = nodes[i].port;
	o.timeout_ms = base->timeout_ms == 0 || base->timeout_ms > CONNECT_MS_MAX ? CONNECT_MS_MAX
	                                                                          : base->timeout_ms;

	if (rrc_connect(&o, &c) != RRC_OK) {
		return;
	}

	if (rrc_node_list(c, &rows, &row_count) == RRC_OK) {
		out->node[i].answered = 1;
		read_view(rows, row_count, nodes, count, i, out);
		rrc_node_free(rows);
	}

	rrc_close(c);
}

static int is_healthy(const rrc_found_wait_t *w, size_t count)
{
	if (!w->leader_view || !w->founded) {
		return 0;
	}

	for (size_t i = 0; i < count; i++) {
		if (!w->node[i].listed || !w->node[i].reported) {
			return 0;
		}
	}

	return 1;
}

rrc_status_t rrc_found_wait(const rrc_options_t *base, const rrc_found_node_t *nodes, size_t count,
                            uint32_t wait_ms, rrc_found_wait_t *out)
{
	uint64_t start = 0;
	uint64_t now = 0;

	if (base == NULL || nodes == NULL || out == NULL || count < RRC_FOUND_NODES_MIN ||
	    count > RRC_FOUND_NODES_MAX) {
		return RRC_ERR_ARG;
	}

	if (rr_clock_monotonic_us(&start) != RR_OK) {
		return RRC_ERR_IO;
	}

	for (;;) {
		memset(out, 0, sizeof(*out));

		for (size_t i = 0; i < count; i++) {
			ask_node(base, nodes, count, i, out);
		}

		if (is_healthy(out, count)) {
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
