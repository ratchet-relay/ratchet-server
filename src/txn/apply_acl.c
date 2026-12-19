/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/acl.h"
#include "txn_apply_internal.h"

const rr_acl_table_t *rr_apply_acl(const rr_apply_t *a)
{
	return a->acl;
}

rr_status_t rr_apply_acl_load(rr_apply_t *a, uint64_t version, const rr_acl_rule_t *rules,
                              size_t count)
{
	return rr_acl_table_load(a->acl, version, rules, count);
}

rr_status_t rr_apply_acl_entry(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_acl_change_t *c = RR_NEW(RR_MEM_TXN, rr_acl_change_t);

	if (c == NULL) {
		return RR_ERR_NOMEM;
	}

	if (rr_acl_payload_decode(e->payload, e->payload_len, c) != RR_OK) {
		rr_free(c);
		return RR_ERR_CORRUPT;
	}

	rr_status_t st = rr_acl_table_change(a->acl, c);

	rr_free(c);

	if (st == RR_ERR_NOMEM) {
		return st;
	}

	if (st != RR_OK) {
		RR_LOG_WARN("ACL change at log index %llu was not applied, status %d (acl_version = %llu)",
		            (unsigned long long) e->index, (int) st,
		            (unsigned long long) rr_acl_table_version(a->acl));
	}

	a->entry_refused = st;
	return RR_OK;
}
