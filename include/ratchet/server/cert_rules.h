#ifndef RR_CERT_RULES_H
#define RR_CERT_RULES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/cert_payload.h"

/*
 * The cluster leader's rules for the table of client certificates seen. From the applied table, the
 * merge set and today, a build makes the next CERT_SEEN entry:
 * - puts: the merge rows with a later last-seen day than the table row of their key, or no row;
 * - age: a row unseen for RR_CERT_RULES_AGE_DAYS days leaves;
 * - renewal: a row unseen for RR_CERT_RULES_RENEW_DAYS days leaves when a row of the same subject
 *   (a leaf: its principal; a CA: its name and NAME_CUT flag) with a later not-after stays after
 *   the age rule;
 * - caps: past RR_CERT_PER_PRINCIPAL_MAX leaves of a principal, then past RR_CERT_ROWS_MAX rows,
 *   the oldest last-seen day is evicted (ties: the earlier not-after, then the key). An evicted
 *   or removed put is dropped; a delete names only a table row.
 * The entry fits RR_CERT_SEEN_MAX_BYTES: the age and renewal deletes first in key order, then the
 * puts in key order, each with the evictions its caps need, until one does not fit.
 * Applying the entry keeps every rule of rr_apply_certs.
 */

#define RR_CERT_RULES_MERGE_MAX 1024u
#define RR_CERT_RULES_AGE_DAYS 90u
#define RR_CERT_RULES_RENEW_DAYS 2u

/* Scratch and output space for one build. One RR_MEM_NET allocation. One owner thread. */
typedef struct rr_cert_rules rr_cert_rules_t;

typedef struct rr_cert_rules_out {
	rr_cert_seen_t entry;    /* puts and deletes in key order; none: nothing to propose */
	size_t bytes;            /* the encoded size of the entry, 0 without one */
	const uint16_t *settled; /* indexes into merge of the rows the entry settles */
	size_t settled_count;
	bool more; /* the size cut left puts or deletes for a later entry */
} rr_cert_rules_out_t;

/* RR_ERR_NOMEM. */
rr_status_t rr_cert_rules_create(rr_cert_rules_t **out);

void rr_cert_rules_destroy(rr_cert_rules_t *w);

/*
 * table: the applied table, as rr_apply_certs gives it. merge: at most RR_CERT_RULES_MERGE_MAX
 * valid rows in strict key order. today: UTC days since 1970-01-01. The output points into w, table
 * and merge; it is valid until the next build or a change of one of them. RR_ERR_INVALID for a
 * table or merge that breaks its order or bounds. RR_ERR_CORRUPT, with one ERROR line, when the
 * cut cannot keep a rule; the output is then empty.
 */
rr_status_t rr_cert_rules_build(rr_cert_rules_t *w, const rr_cert_row_t *table, size_t table_count,
                                const rr_cert_row_t *merge, size_t merge_count, uint32_t today,
                                rr_cert_rules_out_t *out);

#ifdef RR_TEST_HOOKS
/* Tests only: the next build loses its eviction lists, as a counting bug in the cut would. */
void rr_cert_rules_test_lose_evictions(rr_cert_rules_t *w);
#endif

#endif
