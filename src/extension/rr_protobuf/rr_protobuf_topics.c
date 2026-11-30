#include <stdint.h>
#include <string.h>

#include "rr_protobuf_topics.h"

#define BUCKETS 1024u

typedef struct entry {
	struct entry *next;
	rr_ext_cell_t *cell;
	uint32_t topic_id;
	char name[];
} entry_t;

struct rr_pb_topics {
	const rr_ext_host_t *host;
	rr_ext_mutex_t *mu;
	entry_t *buckets[BUCKETS];
};

typedef struct {
	const rr_ext_host_t *host;
	rr_ext_group_t *group;
} group_alloc_t;

static void *group_alloc_fn(void *ctx, size_t size)
{
	const group_alloc_t *a = ctx;

	return a->host->group_alloc(a->host->host_ctx, a->group, size);
}

static size_t hash_of(const char *name)
{
	uint32_t h = 2166136261u;

	for (; *name != '\0'; name++) {
		h = (h ^ (uint8_t) *name) * 16777619u;
	}

	return h % BUCKETS;
}

rr_pb_topics_t *rr_pb_topics_new(const rr_ext_host_t *host)
{
	rr_pb_topics_t *t = host->alloc(host->host_ctx, sizeof(*t));

	if (t == NULL) {
		return NULL;
	}

	memset(t, 0, sizeof(*t));
	t->host = host;
	t->mu = host->mutex_create(host->host_ctx);

	if (t->mu == NULL) {
		host->release(host->host_ctx, t);
		return NULL;
	}

	return t;
}

static void entry_free(rr_pb_topics_t *t, entry_t *e)
{
	t->host->cell_destroy(t->host->host_ctx, e->cell);
	t->host->release(t->host->host_ctx, e);
}

void rr_pb_topics_free(rr_pb_topics_t *t)
{
	for (size_t i = 0; i < BUCKETS; i++) {
		while (t->buckets[i] != NULL) {
			entry_t *e = t->buckets[i];

			t->buckets[i] = e->next;
			entry_free(t, e);
		}
	}

	t->host->mutex_destroy(t->host->host_ctx, t->mu);
	t->host->release(t->host->host_ctx, t);
}

/* The apply thread is the only writer, so it may read the chains without the lock. */
static entry_t *find(const rr_pb_topics_t *t, const char *name)
{
	for (entry_t *e = t->buckets[hash_of(name)]; e != NULL; e = e->next) {
		if (strcmp(e->name, name) == 0) {
			return e;
		}
	}

	return NULL;
}

static entry_t *add(rr_pb_topics_t *t, const char *name, uint32_t topic_id)
{
	size_t len = strlen(name) + 1u;
	entry_t *e = t->host->alloc(t->host->host_ctx, sizeof(*e) + len);

	if (e == NULL) {
		return NULL;
	}

	e->cell = t->host->cell_create(t->host->host_ctx);

	if (e->cell == NULL) {
		t->host->release(t->host->host_ctx, e);
		return NULL;
	}

	e->topic_id = topic_id;
	memcpy(e->name, name, len);

	if (t->host->mutex_lock(t->host->host_ctx, t->mu) != 0) {
		entry_free(t, e);
		return NULL;
	}

	size_t b = hash_of(name);

	e->next = t->buckets[b];
	t->buckets[b] = e;
	t->host->mutex_unlock(t->host->host_ctx, t->mu);
	return e;
}

static void unlink_entry(rr_pb_topics_t *t, entry_t *gone)
{
	entry_t **link = &t->buckets[hash_of(gone->name)];

	if (t->host->mutex_lock(t->host->host_ctx, t->mu) != 0) {
		return;
	}

	while (*link != NULL && *link != gone) {
		link = &(*link)->next;
	}

	if (*link == gone) {
		*link = gone->next;
	}

	t->host->mutex_unlock(t->host->host_ctx, t->mu);
	entry_free(t, gone);
}

static int code_of(rr_pb_perr_t rc)
{
	switch (rc) {
		case RR_PB_PERR_NOMEM:
			return RR_PB_EXT_NOMEM;
		case RR_PB_PERR_COMPAT:
			return RR_PB_EXT_COMPAT;
		case RR_PB_PERR_LIMIT:
			return RR_PB_EXT_LIMIT;
		default:
			return RR_PB_EXT_COMPILE;
	}
}

static void log_failure(const rr_ext_host_t *host, const rr_ext_topic_change_event_t *ev, int code,
                        const rr_pb_diag_t *diag)
{
	if (code == RR_PB_EXT_COMPAT && diag->viol.count > 0) {
		RR_EXT_WARN(host,
		            "a stored version breaks a compatibility rule: version %u, rule %d, "
		            "number %u (topic_id = %u)",
		            (unsigned) diag->version, (int) diag->viol.items[0].code,
		            (unsigned) diag->viol.items[0].number, (unsigned) ev->topic_id);
	} else {
		RR_EXT_WARN(host,
		            "cannot build the schema table, code %d, version %u, line %u: %s "
		            "(topic_id = %u)",
		            code, (unsigned) diag->version, (unsigned) diag->err.line,
		            diag->err.text != NULL ? diag->err.text : "", (unsigned) ev->topic_id);
	}
}

int rr_pb_topics_changed(rr_pb_topics_t *t, const rr_ext_topic_change_event_t *ev)
{
	const rr_ext_host_t *host = t->host;
	entry_t *e = find(t, ev->topic);

	if (!ev->now_enabled) {
		if (e != NULL) {
			unlink_entry(t, e);
		}

		return 0;
	}

	if (!ev->blob_changed && e != NULL) {
		return 0;
	}

	rr_ext_group_t *out = host->group_create(host->host_ctx);
	rr_ext_group_t *scratch = host->group_create(host->host_ctx);
	int rc = RR_PB_EXT_NOMEM;

	if (out != NULL && scratch != NULL) {
		group_alloc_t go = {host, out};
		group_alloc_t gs = {host, scratch};
		rr_pb_alloc_t out_alloc = {&go, group_alloc_fn};
		rr_pb_alloc_t scratch_alloc = {&gs, group_alloc_fn};
		rr_pb_viol_t items[4];
		rr_pb_diag_t diag = {{RR_PB_PERR_OK, 0, 0, NULL, 0, {NULL, 0}}, 0, {items, 4, 0, 0}};
		rr_pb_blob_t blob;
		rr_pb_state_t *state = group_alloc_fn(&go, sizeof(*state));
		rr_pb_blob_err_t be = rr_pb_blob_decode(&scratch_alloc, ev->blob, ev->blob_bytes, &blob);

		if (be != RR_PB_BLOB_OK) {
			RR_EXT_WARN(host, "the schema blob does not decode, code %d (topic_id = %u)", (int) be,
			            (unsigned) ev->topic_id);
			rc = be == RR_PB_BLOB_NOMEM ? RR_PB_EXT_NOMEM : RR_PB_EXT_CORRUPT;
		} else if (state != NULL) {
			rr_pb_perr_t pe =
			    rr_pb_set_build(&out_alloc, &scratch_alloc, &blob, NULL, &state->set, &diag);

			rc = pe == RR_PB_PERR_OK ? 0 : code_of(pe);

			if (rc != 0) {
				log_failure(host, ev, rc, &diag);
			}
		}

		if (rc == 0 && e == NULL) {
			e = add(t, ev->topic, ev->topic_id);
			rc = e != NULL ? 0 : RR_PB_EXT_NOMEM;
		}

		if (rc == 0 &&
		    host->cell_publish(host->host_ctx, e->cell, out, state, sizeof(*state)) != 0) {
			rc = RR_PB_EXT_HOST;
		} else if (rc == 0) {
			out = NULL;
			e->topic_id = ev->topic_id;
		}
	}

	if (scratch != NULL) {
		host->group_destroy(host->host_ctx, scratch);
	}

	if (out != NULL) {
		host->group_destroy(host->host_ctx, out);
	}

	return rc;
}

void rr_pb_topics_dropped(rr_pb_topics_t *t, uint32_t topic_id)
{
	for (size_t i = 0; i < BUCKETS; i++) {
		for (entry_t *e = t->buckets[i]; e != NULL; e = e->next) {
			if (e->topic_id == topic_id) {
				unlink_entry(t, e);
				return;
			}
		}
	}
}

const rr_pb_state_t *rr_pb_topics_pin(rr_pb_topics_t *t, const char *topic, rr_ext_version_t **pin)
{
	const void *data = NULL;
	size_t len = 0;

	*pin = NULL;

	if (t->host->mutex_lock(t->host->host_ctx, t->mu) != 0) {
		return NULL;
	}

	entry_t *e = find(t, topic);

	if (e != NULL) {
		*pin = t->host->cell_pin(t->host->host_ctx, e->cell, &data, &len);
	}

	t->host->mutex_unlock(t->host->host_ctx, t->mu);

	if (*pin != NULL && len != sizeof(rr_pb_state_t)) {
		t->host->cell_unpin(t->host->host_ctx, *pin);
		*pin = NULL;
	}

	return *pin != NULL ? data : NULL;
}

void rr_pb_topics_unpin(rr_pb_topics_t *t, rr_ext_version_t *pin)
{
	if (pin != NULL) {
		t->host->cell_unpin(t->host->host_ctx, pin);
	}
}
