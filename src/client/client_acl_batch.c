/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/acl.h"

_Static_assert(RRC_ACL_PRINCIPAL_MAX + 1u == RR_ACL_PRINCIPAL_BYTES &&
                   RRC_ACL_TOPIC_MAX + 1u == RR_ACL_TOPIC_BYTES &&
                   RRC_ACL_BATCH_MAX == RR_ACL_BATCH_MAX,
               "a batch row fits the rule of the format");

rrc_status_t rrc_acl_batch_new(rrc_acl_batch_t **out)
{
	if (out == NULL) {
		return RRC_ERR_ARG;
	}

	*out = RR_NEW(RR_MEM_CLIENT, rrc_acl_batch_t);
	return *out != NULL ? RRC_OK : RRC_ERR_NOMEM;
}

void rrc_acl_batch_free(rrc_acl_batch_t *batch)
{
	if (batch == NULL) {
		return;
	}

	for (size_t i = 0; i < batch->count; i++) {
		rr_free(batch->row[i].principal);
		rr_free(batch->row[i].topic);
	}

	rr_free(batch);
}

/* 1 when the row passes the check of the format, the same one the server runs. */
static int row_ok(uint8_t op, const char *principal, const char *topic, uint8_t actions)
{
	rr_acl_row_t row;

	if (strnlen(principal, sizeof(row.rule.principal)) >= sizeof(row.rule.principal) ||
	    strnlen(topic, sizeof(row.rule.topic)) >= sizeof(row.rule.topic)) {
		return 0;
	}

	row.op = op;
	row.rule.actions = actions;
	snprintf(row.rule.principal, sizeof(row.rule.principal), "%s", principal);
	snprintf(row.rule.topic, sizeof(row.rule.topic), "%s", topic);
	return rr_acl_row_check(&row) == RR_OK;
}

rrc_status_t rrc_acl_batch_add(rrc_acl_batch_t *batch, uint8_t op, const char *principal,
                               const char *topic, uint8_t actions)
{
	if (topic == NULL) {
		topic = "";
	}

	if (batch == NULL || principal == NULL || batch->count >= RRC_ACL_BATCH_MAX ||
	    !row_ok(op, principal, topic, actions)) {
		return RRC_ERR_ARG;
	}

	rrci_acl_row_t *r = &batch->row[batch->count];

	r->principal = rrci_str_copy(principal);
	r->topic = rrci_str_copy(topic);

	if (r->principal == NULL || r->topic == NULL) {
		rr_free(r->principal);
		rr_free(r->topic);
		r->principal = NULL;
		r->topic = NULL;
		return RRC_ERR_NOMEM;
	}

	r->op = op;
	r->actions = actions;
	batch->count++;
	return RRC_OK;
}
