/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "rr_bench.h"

_Static_assert((BENCH_CONS_SOURCES_MAX & (BENCH_CONS_SOURCES_MAX - 1u)) == 0,
               "the source table masks its hash");

rr_status_t bench_cons_check_init(bench_cons_check_t *k)
{
	memset(k, 0, sizeof(*k));
	k->sources = rr_zalloc(RR_MEM_MISC, BENCH_CONS_SOURCES_MAX, sizeof(bench_source_t));
	return k->sources == NULL ? RR_ERR_NOMEM : RR_OK;
}

void bench_cons_check_free(bench_cons_check_t *k)
{
	rr_free(k->sources);
	k->sources = NULL;
}

uint64_t bench_cons_failures(const bench_cons_report_t *c)
{
	return c->topic_gaps + c->topic_repeats + c->time_back + c->txn_breaks + c->foreign +
	       c->source_gaps + c->source_back + c->sources_full + c->ended + c->lost + c->stalls;
}

/* The slot of a source, or NULL when the table is full and the source is not in it. */
static bench_source_t *find_source(bench_cons_check_t *k, uint64_t run_id, uint32_t conn)
{
	uint64_t h =
	    (run_id ^ ((uint64_t) conn * UINT64_C(0x9e3779b97f4a7c15))) * UINT64_C(0xff51afd7ed558ccd);

	for (uint32_t i = 0; i < BENCH_CONS_SOURCES_MAX; i++) {
		bench_source_t *s = &k->sources[(h + i) & (BENCH_CONS_SOURCES_MAX - 1u)];

		if (!s->used) {
			s->used = true;
			s->run_id = run_id;
			s->conn = conn;
			s->next_seq = 0;
			k->source_count++;
			return s;
		}

		if (s->run_id == run_id && s->conn == conn) {
			return s;
		}
	}

	return NULL;
}

/* The topic sequence rises by one, commit times do not fall, transactions do not overlap. */
static void check_topic(bench_cons_check_t *k, const rrc_message_t *m)
{
	bench_cons_report_t *c = &k->counts;

	if (k->any) {
		if (m->sequence <= k->last_seq) {
			c->topic_repeats++;
		} else if (m->sequence > k->last_seq + 1u) {
			c->topic_gaps += m->sequence - k->last_seq - 1u;
		}

		if (m->commit_time_us < k->last_commit_us) {
			c->time_back++;
		}
	}

	if (k->in_txn == (m->txn_first != 0)) {
		c->txn_breaks++;
	}

	c->redelivered += m->redelivered != 0 ? 1u : 0u;
	k->in_txn = m->txn_last == 0;
	k->last_seq = m->sequence;
	k->last_commit_us = m->commit_time_us;
	k->any = true;
}

bool bench_cons_check_message(bench_cons_check_t *k, const rrc_message_t *m,
                              uint64_t *planned_wall_us)
{
	bench_cons_report_t *c = &k->counts;

	check_topic(k, m);

	if (m->value_len < BENCH_PUB_HEADER_BYTES || memcmp(m->value, BENCH_PUB_MARKER, 4) != 0) {
		c->foreign++;
		return false;
	}

	uint64_t run_id = rr_get_le64(m->value + 4);
	uint32_t conn = rr_get_le32(m->value + 12);
	uint64_t seq = rr_get_le64(m->value + 16);
	uint64_t id_seq = rr_get_le16(m->message_id + 10) | (uint64_t) rr_get_le32(m->message_id + 12)
	                                                        << 16;

	if (conn >= BENCH_CONNECTIONS_MAX || seq >= BENCH_PUB_SEQ_MAX ||
	    rr_get_le64(m->message_id) != run_id || rr_get_le16(m->message_id + 8) != conn ||
	    id_seq != seq) {
		c->foreign++;
		return false;
	}

	bench_source_t *s = find_source(k, run_id, conn);

	if (s == NULL) {
		c->sources_full++;
	} else if (s->next_seq != 0 && seq < s->next_seq) {
		c->source_back++;
	} else {
		/* The first message of a source sets where it starts. */
		if (s->next_seq != 0 && seq > s->next_seq) {
			c->source_gaps += seq - s->next_seq;
		}

		s->next_seq = seq + 1u;
	}

	c->sources = k->source_count;
	*planned_wall_us = rr_get_le64(m->value + 24);
	return true;
}
