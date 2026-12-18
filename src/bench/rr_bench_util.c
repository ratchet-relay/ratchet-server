/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>

#include "ratchet/core/macros.h"
#include "ratchet/platform/dir.h"
#include "rr_bench.h"

rr_status_t bench_join(char *out, size_t cap, const char *dir, const char *name)
{
	int n = snprintf(out, cap, "%s/%s", dir, name);

	return n > 0 && (size_t) n < cap ? RR_OK : RR_ERR_INVALID;
}

static rr_status_t not_empty(const char *name, void *ctx)
{
	RR_UNUSED(name);
	RR_UNUSED(ctx);
	return RR_ERR_EXISTS;
}

rr_status_t bench_make_dir(const char *dir)
{
	rr_status_t st = rr_dir_list(dir, not_empty, NULL);

	if (st == RR_ERR_NOT_FOUND) {
		st = rr_dir_create_all(dir);
	}

	return st;
}

uint32_t bench_txn_batch(uint32_t message_bytes, uint32_t batch, uint64_t txn_max_bytes)
{
	uint64_t fit = txn_max_bytes / ((uint64_t) message_bytes + BENCH_MESSAGE_OVERHEAD);

	if (fit == 0) {
		return 1;
	}

	return fit < batch ? (uint32_t) fit : batch;
}

rr_status_t bench_node_options(const bench_node_t *n, rrc_options_t **out)
{
	rrc_options_t *o = NULL;
	rrc_status_t rc = rrc_options_new(&o);

	if (rc == RRC_OK) {
		rc = rrc_options_set_node(o, n->host, n->port);
	}

	if (rc == RRC_OK) {
		rc = rrc_options_set_tls(o, n->cert_file, n->key_file, n->ca_file);
	}

	if (rc == RRC_OK) {
		rc = rrc_options_set_server_id(o, n->server_id);
	}

	if (rc == RRC_OK) {
		rc = rrc_options_set_timeout_ms(o, n->timeout_ms);
	}

	if (rc != RRC_OK) {
		rrc_options_free(o);
		*out = NULL;
		return rc == RRC_ERR_NOMEM ? RR_ERR_NOMEM : RR_ERR_INVALID;
	}

	*out = o;
	return RR_OK;
}
