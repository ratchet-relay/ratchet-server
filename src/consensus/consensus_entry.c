/* SPDX-License-Identifier: AGPL-3.0-only */

#include "consensus_internal.h"
#include "ratchet/format/txlog_entry.h"

bool rr_cons_entry_view(const raft_entry_t *e, uint64_t index, rr_consensus_entry_t *out)
{
	out->index = index;
	out->term = (uint64_t) e->term;
	out->payload = (const uint8_t *) e->data;
	out->payload_len = (uint32_t) e->data_len;

	if (e->type == RAFT_LOGTYPE_NO_OP) {
		out->kind = RR_TXLOG_NOOP;
		return true;
	}

	if (e->type == RAFT_LOGTYPE_ADD_NONVOTING_NODE || e->type == RAFT_LOGTYPE_ADD_NODE ||
	    e->type == RAFT_LOGTYPE_REMOVE_NODE) {
		out->kind = RR_TXLOG_CONFIG;
		return true;
	}

	int kind = e->type - RAFT_LOGTYPE_NUM;

	if (kind != RR_TXLOG_PREPARE && kind != RR_TXLOG_COMMIT && kind != RR_TXLOG_ABORT &&
	    kind != RR_TXLOG_TOPIC_CREATE && kind != RR_TXLOG_ACL && kind != RR_TXLOG_CURSOR &&
	    kind != RR_TXLOG_LEASE && kind != RR_TXLOG_DETACH && kind != RR_TXLOG_TOPIC_DROP &&
	    kind != RR_TXLOG_TOPIC_ALTER && kind != RR_TXLOG_TOPIC_EXT && kind != RR_TXLOG_EXT_FILE &&
	    kind != RR_TXLOG_SETTING && kind != RR_TXLOG_TOPIC_ATTACH &&
	    kind != RR_TXLOG_TOPIC_DETACH && kind != RR_TXLOG_GROUP_SET &&
	    kind != RR_TXLOG_FOUNDING_LIST) {
		return false;
	}

	out->kind = (uint8_t) kind;

	return true;
}

int rr_cons_type_for_kind(uint8_t kind)
{
	if (kind != RR_TXLOG_PREPARE && kind != RR_TXLOG_COMMIT && kind != RR_TXLOG_ABORT &&
	    kind != RR_TXLOG_TOPIC_CREATE && kind != RR_TXLOG_ACL && kind != RR_TXLOG_CURSOR &&
	    kind != RR_TXLOG_LEASE && kind != RR_TXLOG_DETACH && kind != RR_TXLOG_TOPIC_DROP &&
	    kind != RR_TXLOG_TOPIC_ALTER && kind != RR_TXLOG_TOPIC_EXT && kind != RR_TXLOG_EXT_FILE &&
	    kind != RR_TXLOG_SETTING && kind != RR_TXLOG_TOPIC_ATTACH &&
	    kind != RR_TXLOG_TOPIC_DETACH && kind != RR_TXLOG_GROUP_SET &&
	    kind != RR_TXLOG_FOUNDING_LIST) {
		return -1;
	}

	return RAFT_LOGTYPE_NUM + (int) kind;
}

int rr_cons_type_for_config(const uint8_t *payload, size_t len)
{
	rr_config_change_t ch;

	if (rr_config_payload_decode(payload, len, &ch) != RR_OK) {
		return -1;
	}

	switch (ch.op) {
		case RR_CONFIG_ADD_NONVOTING:
			return RAFT_LOGTYPE_ADD_NONVOTING_NODE;
		case RR_CONFIG_PROMOTE:
			return RAFT_LOGTYPE_ADD_NODE;
		default:
			return RAFT_LOGTYPE_REMOVE_NODE;
	}
}

int rr_cons_type_for_entry(uint8_t kind, const uint8_t *payload, size_t len)
{
	if (kind == RR_TXLOG_NOOP) {
		return RAFT_LOGTYPE_NO_OP;
	}

	if (kind == RR_TXLOG_CONFIG) {
		return rr_cons_type_for_config(payload, len);
	}

	return rr_cons_type_for_kind(kind);
}
