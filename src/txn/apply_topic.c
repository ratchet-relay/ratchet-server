#include <string.h>

#include "core/log.h"
#include "core/mem.h"
#include "txn_apply_internal.h"

void rr_apply_set_topic_ops(rr_apply_t *a, const rr_apply_topic_ops_t *ops)
{
	a->topic_ops = *ops;
}

rr_status_t rr_apply_find_topic_name(const rr_apply_t *a, const char *name, uint32_t *id)
{
	for (size_t i = 0; i < a->topic_count; i++) {
		if (a->topics[i].has_def && strcmp(a->topics[i].def.name, name) == 0) {
			*id = a->topics[i].id;
			return RR_OK;
		}
	}

	return RR_ERR_NOT_FOUND;
}

uint32_t rr_apply_next_topic_id(const rr_apply_t *a)
{
	/* The topics are sorted by id. */
	return a->topic_count == 0 ? 1u : a->topics[a->topic_count - 1].id + 1u;
}

rr_status_t rr_apply_topic_create(rr_apply_t *a, const rr_txlog_entry_t *e)
{
	rr_topic_def_t def;

	if (rr_topic_payload_decode(e->payload, e->payload_len, &def) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	uint32_t other = 0;

	if (rr_apply_find_topic(a, def.topic_id) != SIZE_MAX ||
	    rr_apply_find_topic_name(a, def.name, &other) == RR_OK) {
		RR_LOG_WARN("topic create at log index %llu ignored: id or name in use (topic_id = %u)",
		            (unsigned long long) e->index, (unsigned) def.topic_id);
		return RR_OK;
	}

	if (a->topic_ops.open_topic == NULL) {
		return RR_ERR_UNIMPL;
	}

	rr_segment_t **segs = rr_zalloc(RR_MEM_TXN, def.partition_count, sizeof(*segs));

	if (segs == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st = a->topic_ops.open_topic(a->topic_ops.ctx, &def, segs);

	if (st == RR_OK) {
		rr_apply_topic_t t = {.topic_id = def.topic_id,
		                      .partition_count = def.partition_count,
		                      .segments = segs,
		                      .next_seq = 1,
		                      .next_offsets = NULL,
		                      .def = &def};

		st = rr_apply_add_topic(a, &t);
	}

	rr_free(segs);
	return st;
}
