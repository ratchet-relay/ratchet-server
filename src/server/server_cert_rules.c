#include <stdlib.h>
#include <string.h>

#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/server/cert_rules.h"
#include "ratchet/storage/metafile.h"

#define WORK_MAX (RR_CERT_ROWS_MAX + RR_CERT_RULES_MERGE_MAX)
#define PUT_MAX ((RR_CERT_SEEN_MAX_BYTES - RR_CERT_SEEN_FIXED) / RR_CERT_ROW_FIXED)
#define DEL_MAX ((RR_CERT_SEEN_MAX_BYTES - RR_CERT_SEEN_FIXED) / RR_CERT_DELETE_BYTES)
#define NONE UINT16_MAX

_Static_assert(WORK_MAX < NONE, "indexes fit 16 bits");

enum { KEEP, RULE, EVICT_PRINCIPAL, EVICT_TABLE };

typedef struct work_row {
	const rr_cert_row_t *row; /* the table row, or the merge row put over it */
	uint16_t merge;           /* index in merge, NONE for a table row the merge set lacks */
	uint16_t group;           /* rows with one kind and name share a group */
	uint16_t next;            /* the next principal eviction of the group, in eviction order */
	uint8_t in_table;
	uint8_t state;
} work_row_t;

struct rr_cert_rules {
	work_row_t work[WORK_MAX];
	uint16_t order[WORK_MAX];                 /* work rows in eviction order */
	uint16_t scratch[WORK_MAX];               /* table rows by key, then the rule deletes by key */
	uint16_t count[WORK_MAX];                 /* kept rows of a group */
	uint16_t head[WORK_MAX];                  /* the first unused principal eviction of a group */
	uint16_t lookup[RR_CERT_RULES_MERGE_MAX]; /* the work row of a merge row, NONE for none */
	uint16_t settled[RR_CERT_RULES_MERGE_MAX];
	rr_cert_row_t puts[PUT_MAX];
	rr_cert_del_t dels[DEL_MAX];
#ifdef RR_TEST_HOOKS
	bool test_lose_evictions;
#endif
};

rr_status_t rr_cert_rules_create(rr_cert_rules_t **out)
{
	*out = RR_NEW(RR_MEM_NET, rr_cert_rules_t);
	return *out == NULL ? RR_ERR_NOMEM : RR_OK;
}

void rr_cert_rules_destroy(rr_cert_rules_t *w)
{
	rr_free(w);
}

#ifdef RR_TEST_HOOKS
void rr_cert_rules_test_lose_evictions(rr_cert_rules_t *w)
{
	w->test_lose_evictions = true;
}
#endif

typedef int (*index_cmp_fn)(const void *ctx, uint16_t a, uint16_t b);

static void sift_down(uint16_t *v, size_t root, size_t n, index_cmp_fn cmp, const void *ctx)
{
	for (;;) {
		size_t child = 2 * root + 1;

		if (child >= n) {
			return;
		}

		if (child + 1 < n && cmp(ctx, v[child], v[child + 1]) < 0) {
			child++;
		}

		if (cmp(ctx, v[root], v[child]) >= 0) {
			return;
		}

		uint16_t t = v[root];

		v[root] = v[child];
		v[child] = t;
		root = child;
	}
}

/* Heapsort of indexes: qsort has no context argument. */
static void sort_indexes(uint16_t *v, size_t n, index_cmp_fn cmp, const void *ctx)
{
	for (size_t i = n / 2; i-- > 0;) {
		sift_down(v, i, n, cmp, ctx);
	}

	for (size_t end = n; end > 1; end--) {
		uint16_t t = v[0];

		v[0] = v[end - 1];
		v[end - 1] = t;
		sift_down(v, 0, end - 1, cmp, ctx);
	}
}

static int row_key_cmp(const rr_cert_row_t *a, const rr_cert_row_t *b)
{
	return rr_cert_key_cmp(a->kind, a->fp, b->kind, b->fp);
}

static int table_key_cmp(const void *ctx, uint16_t a, uint16_t b)
{
	const rr_cert_row_t *t = ctx;

	return row_key_cmp(&t[a], &t[b]);
}

static int work_key_cmp(const void *ctx, uint16_t a, uint16_t b)
{
	const work_row_t *w = ctx;

	return row_key_cmp(w[a].row, w[b].row);
}

static int work_meta_cmp(const void *x, const void *y)
{
	return rr_meta_cert_cmp(((const work_row_t *) x)->row, ((const work_row_t *) y)->row);
}

/* The eviction order: the oldest last-seen day first, then the earlier not-after, then the key. */
static int evict_cmp(const void *ctx, uint16_t x, uint16_t y)
{
	const work_row_t *w = ctx;
	const rr_cert_row_t *a = w[x].row;
	const rr_cert_row_t *b = w[y].row;

	if (a->last_day != b->last_day) {
		return a->last_day < b->last_day ? -1 : 1;
	}

	if (a->not_after != b->not_after) {
		return a->not_after < b->not_after ? -1 : 1;
	}

	return row_key_cmp(a, b);
}

static int del_cmp(const void *x, const void *y)
{
	const rr_cert_del_t *a = x;
	const rr_cert_del_t *b = y;

	return rr_cert_key_cmp(a->kind, a->fp, b->kind, b->fp);
}

static bool same_name(const rr_cert_row_t *a, const rr_cert_row_t *b)
{
	return a->kind == b->kind && a->name_len == b->name_len &&
	       memcmp(a->name, b->name, a->name_len) == 0;
}

static uint32_t age(uint32_t today, const rr_cert_row_t *r)
{
	return today > r->last_day ? today - r->last_day : 0;
}

static bool table_ok(const rr_cert_row_t *t, size_t n)
{
	if (n > RR_CERT_ROWS_MAX || (n > 0 && t == NULL)) {
		return false;
	}

	size_t same = 0;

	for (size_t i = 0; i < n; i++) {
		if (i > 0 && rr_meta_cert_cmp(&t[i - 1], &t[i]) >= 0) {
			return false;
		}

		same =
		    i > 0 && t[i].kind == RR_CERT_KIND_LEAF && same_name(&t[i - 1], &t[i]) ? same + 1u : 1u;

		if (same > RR_CERT_PER_PRINCIPAL_MAX) {
			return false;
		}
	}

	return true;
}

static bool merge_ok(const rr_cert_row_t *m, size_t n)
{
	if (n > RR_CERT_RULES_MERGE_MAX || (n > 0 && m == NULL)) {
		return false;
	}

	for (size_t i = 0; i < n; i++) {
		if (!rr_cert_row_valid(&m[i]) || (i > 0 && row_key_cmp(&m[i - 1], &m[i]) >= 0)) {
			return false;
		}
	}

	return true;
}

/* The table rows, with each newer merge row put over its own; the others settle or are new. */
static size_t load(rr_cert_rules_t *w, const rr_cert_row_t *table, size_t table_count,
                   const rr_cert_row_t *merge, size_t merge_count, size_t *settled)
{
	for (size_t i = 0; i < table_count; i++) {
		w->work[i] = (work_row_t) {&table[i], NONE, 0, NONE, 1, KEEP};
		w->scratch[i] = (uint16_t) i;
	}

	sort_indexes(w->scratch, table_count, table_key_cmp, table);

	size_t n = table_count;

	for (size_t j = 0; j < merge_count; j++) {
		size_t lo = 0;
		size_t hi = table_count;

		while (lo < hi) {
			size_t mid = lo + (hi - lo) / 2;

			if (row_key_cmp(&table[w->scratch[mid]], &merge[j]) < 0) {
				lo = mid + 1;
			} else {
				hi = mid;
			}
		}

		if (lo < table_count && row_key_cmp(&table[w->scratch[lo]], &merge[j]) == 0) {
			work_row_t *t = &w->work[w->scratch[lo]];

			if (merge[j].last_day > t->row->last_day) {
				t->row = &merge[j];
				t->merge = (uint16_t) j;
			} else {
				w->settled[(*settled)++] = (uint16_t) j;
			}

			continue;
		}

		w->work[n++] = (work_row_t) {&merge[j], (uint16_t) j, 0, NONE, 0, KEEP};
	}

	qsort(w->work, n, sizeof(w->work[0]), work_meta_cmp);
	return n;
}

/* Age and renewal, one name group at a time; rows sorted by rr_meta_cert_cmp. */
static size_t rule_pass(rr_cert_rules_t *w, size_t n, uint32_t today)
{
	size_t groups = 0;

	for (size_t start = 0; start < n;) {
		size_t end = start + 1;

		while (end < n && same_name(w->work[start].row, w->work[end].row)) {
			end++;
		}

		/* The latest not-after of the rows the age rule keeps, by NAME_CUT flag. */
		int64_t latest[2] = {INT64_MIN, INT64_MIN};

		for (size_t i = start; i < end; i++) {
			work_row_t *r = &w->work[i];

			r->group = (uint16_t) groups;

			if (age(today, r->row) >= RR_CERT_RULES_AGE_DAYS) {
				r->state = RULE;
				continue;
			}

			size_t cut = r->row->flags & RR_CERT_FLAG_NAME_CUT;

			if (r->row->not_after > latest[cut]) {
				latest[cut] = r->row->not_after;
			}
		}

		for (size_t i = start; i < end; i++) {
			work_row_t *r = &w->work[i];
			size_t cut = r->row->flags & RR_CERT_FLAG_NAME_CUT;

			if (r->state == KEEP && r->row->not_after < latest[cut] &&
			    age(today, r->row) >= RR_CERT_RULES_RENEW_DAYS) {
				r->state = RULE;
			}
		}

		groups++;
		start = end;
	}

	return groups;
}

/* The principal cap, then the table cap, in eviction order. Builds the principal eviction lists. */
static void cap_pass(rr_cert_rules_t *w, size_t n, size_t groups)
{
	memset(w->count, 0, groups * sizeof(w->count[0]));

	size_t kept = 0;

	for (size_t i = 0; i < n; i++) {
		w->order[i] = (uint16_t) i;

		if (w->work[i].state == KEEP) {
			w->count[w->work[i].group]++;
			kept++;
		}
	}

	sort_indexes(w->order, n, evict_cmp, w->work);

	for (size_t i = 0; i < n; i++) {
		work_row_t *r = &w->work[w->order[i]];

		if (r->state == KEEP && r->row->kind == RR_CERT_KIND_LEAF &&
		    w->count[r->group] > RR_CERT_PER_PRINCIPAL_MAX) {
			r->state = EVICT_PRINCIPAL;
			w->count[r->group]--;
			kept--;
		}
	}

	for (size_t i = 0; i < n && kept > RR_CERT_ROWS_MAX; i++) {
		work_row_t *r = &w->work[w->order[i]];

		if (r->state == KEEP) {
			r->state = EVICT_TABLE;
			kept--;
		}
	}

	for (size_t g = 0; g < groups; g++) {
		w->head[g] = NONE;
	}

	for (size_t i = n; i-- > 0;) {
		work_row_t *r = &w->work[w->order[i]];

		if (r->state == EVICT_PRINCIPAL && r->in_table) {
			r->next = w->head[r->group];
			w->head[r->group] = w->order[i];
		}
	}
}

typedef struct cut {
	size_t bytes;
	size_t puts;
	size_t dels;
	size_t table_rows;  /* the rows after the entry so far */
	size_t evict_at;    /* the next place in order to look for a table eviction */
	const char *broken; /* a rule the cut broke, for the ERROR line; NULL while it holds */
} cut_t;

static bool add_del(rr_cert_rules_t *w, cut_t *c, const rr_cert_row_t *r)
{
	if (c->dels >= DEL_MAX) {
		c->broken = "more deletes than an entry holds";
		return false;
	}

	w->dels[c->dels].kind = r->kind;
	memcpy(w->dels[c->dels].fp, r->fp, RR_CERT_FP_BYTES);
	c->dels++;
	c->bytes += RR_CERT_DELETE_BYTES;
	return true;
}

/* The age and renewal deletes in key order while they fit. False when one did not or broke. */
static bool take_rule_deletes(rr_cert_rules_t *w, size_t n, cut_t *c)
{
	size_t count = 0;

	for (size_t i = 0; i < n; i++) {
		if (w->work[i].in_table && w->work[i].state == RULE) {
			w->scratch[count++] = (uint16_t) i;
		}
	}

	sort_indexes(w->scratch, count, work_key_cmp, w->work);

	for (size_t i = 0; i < count; i++) {
		if (c->bytes + RR_CERT_DELETE_BYTES > RR_CERT_SEEN_MAX_BYTES) {
			return false;
		}

		work_row_t *r = &w->work[w->scratch[i]];

		if (!add_del(w, c, r->row)) {
			return false;
		}

		w->count[r->group] = (uint16_t) (w->count[r->group] - 1u);
		c->table_rows--;
	}

	return true;
}

/* The next unused table eviction of a table row; a dropped put needs no delete. */
static size_t next_table_eviction(const rr_cert_rules_t *w, size_t n, size_t at)
{
	while (at < n &&
	       (w->work[w->order[at]].state != EVICT_TABLE || !w->work[w->order[at]].in_table)) {
		at++;
	}

	return at;
}

/* The puts in key order, each with the evictions its caps need, until one does not fit or breaks.
 */
static bool take_puts(rr_cert_rules_t *w, size_t n, size_t merge_count, cut_t *c, size_t *settled)
{
	for (size_t j = 0; j < merge_count; j++) {
		if (w->lookup[j] == NONE) {
			continue;
		}

		work_row_t *r = &w->work[w->lookup[j]];

		if (r->state != KEEP) {
			continue;
		}

		bool principal = false;
		bool table = false;

		if (!r->in_table) {
			principal = r->row->kind == RR_CERT_KIND_LEAF &&
			            w->count[r->group] >= RR_CERT_PER_PRINCIPAL_MAX;
			table = !principal && c->table_rows >= RR_CERT_ROWS_MAX;
		}

		size_t need =
		    rr_cert_row_size(r->row) + (principal || table ? (size_t) RR_CERT_DELETE_BYTES : 0u);

		if (c->bytes + need > RR_CERT_SEEN_MAX_BYTES) {
			return false;
		}

		if (c->puts >= PUT_MAX) {
			c->broken = "more puts than an entry holds";
			return false;
		}

		if (principal) {
			uint16_t e = w->head[r->group];

			if (e == NONE) {
				c->broken = "a put found no principal eviction";
				return false;
			}

			w->head[r->group] = w->work[e].next;

			if (!add_del(w, c, w->work[e].row)) {
				return false;
			}
		} else if (table) {
			c->evict_at = next_table_eviction(w, n, c->evict_at);

			if (c->evict_at >= n) {
				c->broken = "a put found no table eviction";
				return false;
			}

			work_row_t *e = &w->work[w->order[c->evict_at++]];

			if (!add_del(w, c, e->row)) {
				return false;
			}

			w->count[e->group] = (uint16_t) (w->count[e->group] - 1u);
			w->count[r->group]++;
		} else if (!r->in_table) {
			w->count[r->group]++;
			c->table_rows++;
		}

		w->puts[c->puts++] = *r->row;
		c->bytes += rr_cert_row_size(r->row);
		w->settled[(*settled)++] = (uint16_t) j;
	}

	return true;
}

rr_status_t rr_cert_rules_build(rr_cert_rules_t *w, const rr_cert_row_t *table, size_t table_count,
                                const rr_cert_row_t *merge, size_t merge_count, uint32_t today,
                                rr_cert_rules_out_t *out)
{
	memset(out, 0, sizeof(*out));

	if (!table_ok(table, table_count) || !merge_ok(merge, merge_count)) {
		return RR_ERR_INVALID;
	}

	size_t settled = 0;
	size_t n = load(w, table, table_count, merge, merge_count, &settled);
	size_t groups = rule_pass(w, n, today);

	cap_pass(w, n, groups);

	/* Kept rows of each group as the table holds them, before the entry. */
	memset(w->count, 0, groups * sizeof(w->count[0]));

	for (size_t j = 0; j < merge_count; j++) {
		w->lookup[j] = NONE;
	}

	for (size_t i = 0; i < n; i++) {
		work_row_t *r = &w->work[i];

		if (r->in_table) {
			w->count[r->group]++;
		}

		if (r->merge != NONE) {
			w->lookup[r->merge] = (uint16_t) i;

			if (r->state != KEEP) {
				w->settled[settled++] = r->merge;
			}
		}
	}

	cut_t c = {RR_CERT_SEEN_FIXED, 0, 0, table_count, 0, NULL};

#ifdef RR_TEST_HOOKS
	if (w->test_lose_evictions) {
		w->test_lose_evictions = false;
		c.evict_at = n;

		for (size_t g = 0; g < groups; g++) {
			w->head[g] = NONE;
		}
	}
#endif

	bool done = take_rule_deletes(w, n, &c) && take_puts(w, n, merge_count, &c, &settled);

	if (c.broken != NULL) {
		RR_LOG_ERROR("certificate rules failed: %s (rows = %zu, merge rows = %zu, puts = %zu, "
		             "deletes = %zu)",
		             c.broken, table_count, merge_count, c.puts, c.dels);
		return RR_ERR_CORRUPT;
	}

	qsort(w->dels, c.dels, sizeof(w->dels[0]), del_cmp);
	out->entry.puts = w->puts;
	out->entry.put_count = c.puts;
	out->entry.dels = w->dels;
	out->entry.del_count = c.dels;
	out->bytes = c.puts + c.dels > 0 ? c.bytes : 0;
	out->settled = w->settled;
	out->settled_count = settled;
	out->more = !done;
	return RR_OK;
}
