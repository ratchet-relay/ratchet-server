/* SPDX-License-Identifier: AGPL-3.0-only */

/* One source, built several ways. The variant macros pick what the module gets wrong. */
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/abi/rr_ext.h"

static _Atomic int g_lines;
static _Atomic int g_shutdown_called;
static char g_last[256];
static const rr_ext_host_t *g_host;
static _Atomic int g_before;
static _Atomic int g_after;
static _Atomic int g_disc;
static _Atomic int g_last_result = -1;
static _Atomic uint32_t g_last_connections;
static _Atomic uint32_t g_last_established;
static _Atomic int g_second_register = 1;
static _Atomic int
    g_n[8]; /* publish before and after, commit before and after, txn begin and abort */
static _Atomic int g_last_publish;
static _Atomic int g_last_commit;
static _Atomic int g_last_kind;
static _Atomic int g_last_reason;
static _Atomic int g_last_index;
static _Atomic int g_last_timing;
static _Atomic int g_store[4]; /* flush, apply, checkpoint and compact calls */
static _Atomic int g_flush_synced;
static _Atomic int g_apply_kind;
static _Atomic int g_apply_messages;
static _Atomic int g_compact_floor;

RR_EXT_EXPORT int rr_test_ext_lines(void);
RR_EXT_EXPORT int rr_test_ext_shutdown_called(void);
RR_EXT_EXPORT const char *rr_test_ext_last_line(void);
RR_EXT_EXPORT int rr_test_ext_late_register(void);
RR_EXT_EXPORT int rr_test_ext_late_hooks(void);
RR_EXT_EXPORT int rr_test_ext_hook_count(int which);
RR_EXT_EXPORT int rr_test_ext_second_register(void);

int rr_test_ext_lines(void)
{
	return g_lines;
}

int rr_test_ext_shutdown_called(void)
{
	return g_shutdown_called;
}

const char *rr_test_ext_last_line(void)
{
	return g_last;
}

static void sink(void *sink_ctx, int level, const char *line, size_t len)
{
	(void) sink_ctx;
	(void) level;

	g_lines++;
	size_t n = len < sizeof(g_last) - 1 ? len : sizeof(g_last) - 1;

	memcpy(g_last, line, n);
	g_last[n] = '\0';

#ifdef VARIANT_SINK_LOGS
	g_host->log(g_host->host_ctx, RR_EXT_LOG_WARN, "from inside the sink");
#endif
}

int rr_test_ext_late_register(void)
{
	return g_host->register_log_sink(g_host->host_ctx, sink, NULL);
}

static int before_accept(void *ext_ctx, rr_ext_accept_event_t *ev)
{
	(void) ext_ctx;

	g_before++;
	g_last_connections = ev->connections;
#ifdef VARIANT_REJECT
	return RR_EXT_REJECT;
#else
	return RR_EXT_CONTINUE;
#endif
}

static void after_accept(void *ext_ctx, const rr_ext_accept_event_t *ev, int result,
                         uint64_t end_us)
{
	(void) ext_ctx;

	g_after++;
	g_last_result = ev->start_us != 0 && end_us >= ev->start_us ? result : -2;
}

static void on_disconnect(void *ext_ctx, const rr_ext_disconnect_event_t *ev)
{
	(void) ext_ctx;

	g_disc++;
	g_last_established = ev->end_us >= ev->start_us ? ev->established : 99u;
}

/* Events of one group by kind (0 roll, 1 apply, 2 flush, 3 publish, 4 commit) and role (0 none). */
#define ROLE_KINDS 5

static _Atomic int g_role_group = -1;
static _Atomic int g_role_n[ROLE_KINDS][4];

RR_EXT_EXPORT int rr_test_ext_role_group(int group);
RR_EXT_EXPORT int rr_test_ext_role_count(int which);

static void count_role(int kind, uint32_t group_id, uint32_t role)
{
	if ((int) group_id != g_role_group) {
		return;
	}

	int r = role == RR_EXT_ROLE_LEADER     ? 1
	        : role == RR_EXT_ROLE_FOLLOWER ? 2
	        : role == RR_EXT_ROLE_LEARNER  ? 3
	                                       : 0;

	g_role_n[kind][r]++;
}

/* Count the events of group from now on, from zero. */
int rr_test_ext_role_group(int group)
{
	g_role_group = -1;

	for (int k = 0; k < ROLE_KINDS; k++) {
		for (int r = 0; r < 4; r++) {
			g_role_n[k][r] = 0;
		}
	}

	g_role_group = group;
	return 0;
}

/* which is kind * 4 + role. */
int rr_test_ext_role_count(int which)
{
	return which >= 0 && which < ROLE_KINDS * 4 ? g_role_n[which / 4][which % 4] : -1;
}

static int before_publish(void *ext_ctx, rr_ext_publish_event_t *ev)
{
	(void) ext_ctx;

	g_n[0]++;
	count_role(3, ev->group_id, ev->group_role);
#ifdef VARIANT_VETO
	return strcmp(ev->topic, "vetoed") == 0 ? RR_EXT_REJECT : RR_EXT_CONTINUE;
#else
	(void) ev;
	return RR_EXT_CONTINUE;
#endif
}

static void after_publish(void *ext_ctx, const rr_ext_publish_event_t *ev, int result,
                          uint64_t end_us)
{
	(void) ext_ctx;

	g_n[1]++;
	g_last_publish = result;
	g_last_timing = ev->start_us != 0 && end_us >= ev->start_us ? 1 : 0;
}

static int before_commit(void *ext_ctx, rr_ext_commit_event_t *ev)
{
	(void) ext_ctx;

	g_n[2]++;
#ifdef VARIANT_VETO
	return ev->messages == 3 ? RR_EXT_REJECT : RR_EXT_CONTINUE;
#else
	(void) ev;
	return RR_EXT_CONTINUE;
#endif
}

static void after_commit(void *ext_ctx, const rr_ext_commit_event_t *ev, int result,
                         uint64_t end_us)
{
	(void) ext_ctx;

	g_n[3]++;
	count_role(4, ev->group_id, ev->group_role);
	g_last_commit = result;
	g_last_kind = (int) ev->kind;
	g_last_index = ev->log_index != 0 ? 1 : 0;
	g_last_timing = ev->start_us != 0 && end_us >= ev->start_us ? 1 : 0;
}

static void on_txn_begin(void *ext_ctx, const rr_ext_txn_event_t *ev)
{
	(void) ext_ctx;
	(void) ev;

	g_n[4]++;
}

static void on_txn_abort(void *ext_ctx, const rr_ext_txn_event_t *ev)
{
	(void) ext_ctx;

	g_n[5]++;
	g_last_reason = (int) ev->reason;
}

static void after_flush(void *ext_ctx, const rr_ext_flush_event_t *ev, int result, uint64_t end_us)
{
	(void) ext_ctx;

	g_store[0]++;
	count_role(2, ev->group_id, ev->group_role);
	g_flush_synced =
	    result == 0 && ev->appended > 0 && ev->synced_index > 0 && end_us >= ev->start_us;
}

static void after_apply(void *ext_ctx, const rr_ext_apply_event_t *ev, int result, uint64_t end_us)
{
	(void) ext_ctx;

	g_store[1]++;
	count_role(1, ev->group_id, ev->group_role);
	g_apply_kind = result == 0 && end_us >= ev->start_us ? (int) ev->kind : -1;
	g_apply_messages = (int) ev->messages;
}

static void after_checkpoint(void *ext_ctx, const rr_ext_checkpoint_event_t *ev, int result,
                             uint64_t end_us)
{
	(void) ext_ctx;
	(void) result;
	(void) ev;
	(void) end_us;

	g_store[2]++;
}

static void after_compact(void *ext_ctx, const rr_ext_compact_event_t *ev, int result,
                          uint64_t end_us)
{
	(void) ext_ctx;
	(void) result;
	(void) end_us;

	g_store[3]++;
	g_compact_floor = (int) ev->floor_index;
}

static _Atomic int g_roll_count;
static _Atomic int g_roll_base;
static _Atomic int g_detach_count;
static _Atomic int g_detach_files;

static void after_roll(void *ext_ctx, const rr_ext_roll_event_t *ev, int result, uint64_t end_us)
{
	(void) ext_ctx;
	(void) result;
	(void) end_us;

	g_roll_base = (int) ev->base_offset;
	g_roll_count++;
	count_role(0, ev->group_id, ev->group_role);
}

static void after_detach(void *ext_ctx, const rr_ext_detach_event_t *ev, int result,
                         uint64_t end_us)
{
	(void) ext_ctx;
	(void) result;
	(void) end_us;

	g_detach_files += (int) ev->files;
	g_detach_count++;
}

static _Atomic int g_drop_count;
static _Atomic int g_drop_files;

static void after_drop(void *ext_ctx, const rr_ext_drop_event_t *ev, int result, uint64_t end_us)
{
	(void) ext_ctx;
	(void) result;
	(void) end_us;

	g_drop_files += (int) ev->files;
	g_drop_count++;
}

static _Atomic int g_alter_count;
static _Atomic int g_alter_version;

static void after_alter(void *ext_ctx, const rr_ext_alter_event_t *ev, int result, uint64_t end_us)
{
	(void) ext_ctx;
	(void) result;
	(void) end_us;

	g_alter_version = (int) ev->settings_version;
	g_alter_count++;
}

static _Atomic int g_sample[3]; /* count, last sequence, last value size */

static void after_sample(void *ext_ctx, const rr_ext_sample_event_t *ev, int result,
                         uint64_t end_us)
{
	(void) ext_ctx;
	(void) result;
	(void) end_us;

	g_sample[1] = (int) ev->sequence;
	g_sample[2] = (int) ev->value_size;
	g_sample[0]++;
}

static _Atomic int g_tce[5]; /* count, flags, blob bytes, versions, topic id */

static _Atomic int g_tce_result;

RR_EXT_EXPORT void rr_test_ext_tce_result(int result);

void rr_test_ext_tce_result(int result)
{
	g_tce_result = result;
}

static int on_topic_ext_changed(void *ext_ctx, const rr_ext_topic_change_event_t *ev)
{
	(void) ext_ctx;

	g_tce[1] = (int) (ev->was_enabled | ev->now_enabled << 1 | ev->blob_changed << 2 |
	                  (ev->blob != NULL ? 8u : 0u));
	g_tce[2] = (int) ev->blob_bytes;
	g_tce[3] = (int) (ev->old_version * 100u + ev->new_version);
	g_tce[4] = (int) ev->topic_id;
	g_tce[0]++;
	return g_tce_result;
}

static _Atomic int g_sc[4]; /* calls, lcount seen in the hook, item count, lmode letter */

static _Atomic int g_sc_result;

RR_EXT_EXPORT void rr_test_ext_sc_result(int result);
RR_EXT_EXPORT uint64_t rr_test_ext_sc(int idx);
RR_EXT_EXPORT uint64_t rr_test_ext_live_read(int idx);

void rr_test_ext_sc_result(int result)
{
	g_sc_result = result;
}

uint64_t rr_test_ext_sc(int idx)
{
	return (uint64_t) g_sc[idx];
}

/* The live values now: idx 0 is lcount, idx 1 is the first letter of lmode. */
uint64_t rr_test_ext_live_read(int idx)
{
	uint64_t n = 0;
	const char *t = "?";

	if (idx == 0) {
		return g_host->get_u64(g_host->host_ctx, "lcount", &n) == 0 ? n : 0;
	}

	return g_host->get_string(g_host->host_ctx, "lmode", &t) == 0 ? (uint64_t) t[0] : 0;
}

static int on_settings_changed(void *ext_ctx, const rr_ext_settings_change_event_t *ev)
{
	(void) ext_ctx;

	g_sc[1] = (int) rr_test_ext_live_read(0);
	g_sc[2] = (int) ev->count;
	g_sc[3] = (int) rr_test_ext_live_read(1);
	g_sc[0]++;
	return g_sc_result;
}

#ifdef VARIANT_CHECK
RR_EXT_EXPORT int rr_test_ext_check_calls(int unused);

static _Atomic int g_check_calls;

int rr_test_ext_check_calls(int unused)
{
	(void) unused;
	return g_check_calls;
}

static int on_load_check(void *ext_ctx, const rr_ext_load_check_event_t *ev)
{
	(void) ext_ctx;

	g_check_calls++;

	if (g_host->ext_loaded(g_host->host_ctx, "test_good") == 0) {
		snprintf(ev->reason, ev->reason_cap, "needs test_good\nand more");
		return 7;
	}

	return 0;
}
#endif

static const rr_ext_hooks_t g_hooks = {.size = sizeof(rr_ext_hooks_t),
                                       .on_settings_changed = on_settings_changed,
#ifdef VARIANT_CHECK
                                       .on_load_check = on_load_check,
#endif
                                       .on_topic_ext_changed = on_topic_ext_changed,
                                       .before_accept = before_accept,
                                       .after_accept = after_accept,
                                       .on_disconnect = on_disconnect,
                                       .before_publish = before_publish,
                                       .after_publish = after_publish,
                                       .before_commit = before_commit,
                                       .after_commit = after_commit,
                                       .on_txn_begin = on_txn_begin,
                                       .on_txn_abort = on_txn_abort,
                                       .after_flush = after_flush,
                                       .after_apply = after_apply,
                                       .after_checkpoint = after_checkpoint,
                                       .after_compact = after_compact,
                                       .after_roll = after_roll,
                                       .after_detach = after_detach,
                                       .after_drop = after_drop,
                                       .after_alter = after_alter,
                                       .after_sample = after_sample,
#ifdef VARIANT_SCOPED
                                       .flags = RR_EXT_HOOKS_TOPIC_SCOPED
#endif
};

#if defined(VARIANT_VALIDATE) || defined(VARIANT_VALIDATE_B)
static int value_is(const rr_ext_validate_event_t *ev, const char *text)
{
	return ev->value_bytes == strlen(text) && memcmp(ev->value, text, ev->value_bytes) == 0;
}

static int validate_publish(void *ext_ctx, const rr_ext_validate_event_t *ev,
                            rr_ext_verdict_t *verdict)
{
	(void) ext_ctx;

#ifdef VARIANT_VALIDATE
	if (value_is(ev, "bad")) {
		verdict->code = 5;
		snprintf(verdict->text, sizeof(verdict->text), "no\nway %s", ev->topic);
		return RR_EXT_REJECT;
	}

	if (value_is(ev, "full")) {
		verdict->code = 2;
		memset(verdict->text, 'x', sizeof(verdict->text));
		return RR_EXT_REJECT;
	}

	if (value_is(ev, "tag7") || value_is(ev, "both")) {
		verdict->payload_tag = 7;
	}

	if (value_is(ev, "none")) {
		return ev->key == NULL && ev->key_bytes == 0 && ev->value_bytes == 4 ? RR_EXT_CONTINUE
		                                                                     : RR_EXT_REJECT;
	}
#else
	if (value_is(ev, "zero") || value_is(ev, "both")) {
		snprintf(verdict->text, sizeof(verdict->text), "late");
		return RR_EXT_REJECT;
	}

	if (value_is(ev, "tag9")) {
		verdict->payload_tag = 9;
	}

	if (value_is(ev, "tag7")) {
		verdict->payload_tag = 0;
	}
#endif

	return RR_EXT_CONTINUE;
}

static const rr_ext_hooks_t g_validate_hooks = {.size = sizeof(rr_ext_hooks_t),
                                                .validate_publish = validate_publish
#ifdef VARIANT_VALIDATE
                                                ,
                                                .flags = RR_EXT_HOOKS_TOPIC_SCOPED
#endif
};
#endif

int rr_test_ext_late_hooks(void)
{
	return g_host->register_hooks(g_host->host_ctx, &g_hooks);
}

RR_EXT_EXPORT int rr_test_ext_log_macros(int which);

int rr_test_ext_log_macros(int which)
{
	static char big[700];

	switch (which) {
		case 0:
			RR_EXT_INFO(g_host, "macro %d ok", 7);
			break;
		case 1:
			RR_EXT_TRACE(g_host, "hidden");
			break;
		case 2:
			RR_EXT_WARN(g_host, "two\nlines\r");
			break;
		case 3:
			memset(big, 'x', sizeof(big) - 1);
			big[sizeof(big) - 1] = '\0';
			RR_EXT_ERROR(g_host, "%s", big);
			break;
		default:
			return -1;
	}

	return 0;
}

/*
 * 0 accept before, 1 accept after, 2 disconnect, 3 last accept result, 4 last connections, 5 last
 * established, 6 to 11 counts of publish before and after, commit before and after, txn begin and
 * abort, 12 last publish result, 13 last commit result, 14 last commit kind, 15 last abort reason,
 * 16 last commit index set, 17 last event timing sane, 18 to 21 counts of flush, apply, checkpoint
 * and compact, 22 last flush sane, 23 last apply kind, 24 last apply messages, 25 last compact
 * floor, 26 and 27 counts of roll and detach, 28 base offset of the last roll, 29 files deleted, 30
 * count of drop, 31 files deleted by drop, 32 count of alter, 33 settings version of the last
 * alter, 39 count of sample, 40 sequence of the last sample, 41 value size of the last sample
 */
int rr_test_ext_hook_count(int which)
{
	switch (which) {
		case 0:
			return g_before;
		case 1:
			return g_after;
		case 2:
			return g_disc;
		case 3:
			return g_last_result;
		case 4:
			return (int) g_last_connections;
		case 5:
			return (int) g_last_established;
		case 12:
			return g_last_publish;
		case 13:
			return g_last_commit;
		case 14:
			return g_last_kind;
		case 15:
			return g_last_reason;
		case 16:
			return g_last_index;
		case 17:
			return g_last_timing;
		case 18:
		case 19:
		case 20:
		case 21:
			return g_store[which - 18];
		case 22:
			return g_flush_synced;
		case 23:
			return g_apply_kind;
		case 24:
			return g_apply_messages;
		case 25:
			return g_compact_floor;
		case 26:
			return g_roll_count;
		case 27:
			return g_detach_count;
		case 28:
			return g_roll_base;
		case 29:
			return g_detach_files;
		case 30:
			return g_drop_count;
		case 31:
			return g_drop_files;
		case 32:
			return g_alter_count;
		case 33:
			return g_alter_version;
		case 34:
		case 35:
		case 36:
		case 37:
		case 38:
			return g_tce[which - 34];
		case 39:
		case 40:
		case 41:
			return g_sample[which - 39];
		default:
			return which >= 6 && which <= 11 ? g_n[which - 6] : -1;
	}
}

int rr_test_ext_second_register(void)
{
	return g_second_register;
}

#ifdef VARIANT_GROUPS
#include <stdint.h>

#define GROUPS_MAX 4
#define PTRS_MAX 64

static rr_ext_group_t *g_grp[GROUPS_MAX];
static struct {
	unsigned char *p;
	size_t n;
	unsigned char fill;
	int group;
} g_ptr[PTRS_MAX];
static int g_ptr_count;
static void *g_legacy;

RR_EXT_EXPORT int rr_test_group(int op, int g, size_t n);

/* Each pointer that an alloc returns is filled with its own byte, so op 4 can find an overlap. */
static int group_alloc_check(int op, int g, size_t n)
{
	const rr_ext_host_t *h = g_host;
	unsigned char *p = op == 1 ? h->group_alloc(h->host_ctx, g_grp[g], n)
	                           : h->group_zalloc(h->host_ctx, g_grp[g], n);

	if (p == NULL) {
		return 0;
	}

	if (((uintptr_t) p & 15u) != 0) {
		return 1;
	}

	for (size_t i = 0; op == 2 && i < n; i++) {
		if (p[i] != 0) {
			return 3;
		}
	}

	if (g_ptr_count < PTRS_MAX) {
		g_ptr[g_ptr_count].p = p;
		g_ptr[g_ptr_count].n = n;
		g_ptr[g_ptr_count].fill = (unsigned char) (0x10 + g_ptr_count);
		g_ptr[g_ptr_count].group = g;
		memset(p, g_ptr[g_ptr_count].fill, n);
		g_ptr_count++;
	}

	return 2;
}

/* The pointers of a destroyed group are gone from the list. */
static void forget_group(int g)
{
	int kept = 0;

	for (int i = 0; i < g_ptr_count; i++) {
		if (g_ptr[i].group != g) {
			g_ptr[kept++] = g_ptr[i];
		}
	}

	g_ptr_count = kept;
}

/* Returns the number of listed pointers whose bytes are intact, or -1 at the first damaged one. */
static int group_verify(void)
{
	for (int i = 0; i < g_ptr_count; i++) {
		for (size_t k = 0; k < g_ptr[i].n; k++) {
			if (g_ptr[i].p[k] != g_ptr[i].fill) {
				return -1;
			}
		}
	}

	return g_ptr_count;
}

/*
 * 0 create group g (1 when made), 1 alloc n and 2 zalloc n in group g (0 NULL, 1 not aligned, 2 ok,
 * 3 not zero), 3 destroy group g, 4 verify the listed pointers, 5 pass a pointer that is not a
 * group to the three group calls (1 when all are refused), 6 host alloc of n bytes (1 when it
 * worked), 7 release that block.
 */
int rr_test_group(int op, int g, size_t n)
{
	const rr_ext_host_t *h = g_host;
	int local = 0;

	switch (op) {
		case 0:
			g_grp[g] = h->group_create(h->host_ctx);
			return g_grp[g] != NULL;
		case 1:
		case 2:
			return group_alloc_check(op, g, n);
		case 3:
			h->group_destroy(h->host_ctx, g_grp[g]);
			g_grp[g] = NULL;
			forget_group(g);
			return 0;
		case 4:
			return group_verify();
		case 5:
			h->group_destroy(h->host_ctx, (rr_ext_group_t *) &local);
			return h->group_alloc(h->host_ctx, (rr_ext_group_t *) &local, 8) == NULL &&
			       h->group_zalloc(h->host_ctx, NULL, 8) == NULL;
		case 6:
			g_legacy = h->alloc(h->host_ctx, n);
			return g_legacy != NULL;
		case 7:
			h->release(h->host_ctx, g_legacy);
			g_legacy = NULL;
			return 0;
		default:
			return -1;
	}
}
#endif

#ifdef VARIANT_THREADS
#include <stdint.h>

#define THREADS_MAX 20

static rr_ext_mutex_t *g_mu;
static rr_ext_cond_t *g_cv;
static int g_value;
static int g_stop;
static rr_ext_thread_t *g_th[THREADS_MAX];

RR_EXT_EXPORT int rr_test_thr(int op, int a);

static void *worker(void *arg)
{
	const rr_ext_host_t *h = g_host;

	h->mutex_lock(h->host_ctx, g_mu);

	while (g_value == 0 && g_stop == 0) {
		h->cond_timedwait(h->host_ctx, g_cv, g_mu, 50);
	}

	h->mutex_unlock(h->host_ctx, g_mu);
	return (void *) (intptr_t) (100 + (int) (intptr_t) arg);
}

/*
 * 0 create the mutex and condition (1 when made), 1 start worker a (the status, 0 when started),
 * 2 set the value to a and wake every worker, 3 join worker a (100 + a, or the status), 4 wait
 * 20 ms on the condition (1 for a timeout), 5 bad calls are refused (1 when all are), 6 destroy
 * the mutex and condition.
 */
int rr_test_thr(int op, int a)
{
	const rr_ext_host_t *h = g_host;
	void *res = NULL;
	int rc = 0;

	switch (op) {
		case 0:
			g_mu = h->mutex_create(h->host_ctx);
			g_cv = h->cond_create(h->host_ctx);
			return g_mu != NULL && g_cv != NULL;
		case 1:
			return h->thread_start(h->host_ctx, worker, (void *) (intptr_t) a, &g_th[a]);
		case 2:
			h->mutex_lock(h->host_ctx, g_mu);
			g_value = a;
			h->mutex_unlock(h->host_ctx, g_mu);
			return h->cond_broadcast(h->host_ctx, g_cv);
		case 3:
			rc = h->thread_join(h->host_ctx, g_th[a], &res);
			return rc == 0 ? (int) (intptr_t) res : rc;
		case 4:
			h->mutex_lock(h->host_ctx, g_mu);
			rc = h->cond_timedwait(h->host_ctx, g_cv, g_mu, 20);
			h->mutex_unlock(h->host_ctx, g_mu);
			return rc;
		case 5:
			return h->mutex_lock(h->host_ctx, NULL) == -1 &&
			       h->mutex_unlock(h->host_ctx, NULL) == -1 &&
			       h->cond_signal(h->host_ctx, NULL) == -1 &&
			       h->cond_wait(h->host_ctx, g_cv, NULL) == -1 &&
			       h->thread_join(h->host_ctx, NULL, NULL) == RR_EXT_THREAD_INVALID &&
			       h->thread_join(h->host_ctx, g_th[a], NULL) == RR_EXT_THREAD_INVALID &&
			       h->thread_start(h->host_ctx, NULL, NULL, &g_th[a]) == RR_EXT_THREAD_INVALID;
		case 6:
			h->mutex_destroy(h->host_ctx, g_mu);
			h->cond_destroy(h->host_ctx, g_cv);
			g_mu = NULL;
			g_cv = NULL;
			return 0;
		default:
			return -1;
	}
}

/* A worker that is left must end when the host shuts the extension down. */
static void threads_shutdown(void)
{
	const rr_ext_host_t *h = g_host;

	if (g_mu == NULL) {
		g_stop = 1;
		return;
	}

	h->mutex_lock(h->host_ctx, g_mu);
	g_stop = 1;
	h->mutex_unlock(h->host_ctx, g_mu);
	h->cond_broadcast(h->host_ctx, g_cv);
}
#endif

#ifdef VARIANT_CELLS
#include <stdint.h>

#define CELLS_MAX 4
#define CELL_BYTES 64
#define READERS_MAX 4

static rr_ext_cell_t *g_cell[CELLS_MAX];
static rr_ext_version_t *g_pin[CELLS_MAX];
static const unsigned char *g_pin_data[CELLS_MAX];
static rr_ext_thread_t *g_reader[READERS_MAX];
static _Atomic int g_reader_stop;
static _Atomic int g_reader_bad;
static _Atomic int g_reader_reads;

RR_EXT_EXPORT int rr_test_cell(int op, int a, int b);

static int publish_value(int cell, int value)
{
	const rr_ext_host_t *h = g_host;
	rr_ext_group_t *g = h->group_create(h->host_ctx);
	unsigned char *p = g != NULL ? h->group_alloc(h->host_ctx, g, CELL_BYTES) : NULL;

	if (p == NULL) {
		h->group_destroy(h->host_ctx, g);
		return -100;
	}

	memset(p, value, CELL_BYTES);

	int rc = h->cell_publish(h->host_ctx, g_cell[cell], g, p, CELL_BYTES);

	if (rc != 0) {
		h->group_destroy(h->host_ctx, g);
	}

	return rc;
}

static void *cell_reader(void *arg)
{
	const rr_ext_host_t *h = g_host;

	(void) arg;

	while (atomic_load(&g_reader_stop) == 0) {
		const void *d = NULL;
		size_t n = 0;
		rr_ext_version_t *v = h->cell_pin(h->host_ctx, g_cell[0], &d, &n);

		if (v != NULL) {
			const unsigned char *c = d;

			for (size_t i = 1; i < n; i++) {
				if (c[i] != c[0]) {
					atomic_fetch_add(&g_reader_bad, 1);
					break;
				}
			}

			atomic_fetch_add(&g_reader_reads, 1);
			h->cell_unpin(h->host_ctx, v);
		}
	}

	return NULL;
}

static int cell_misuse(void)
{
	const rr_ext_host_t *h = g_host;
	static unsigned char outside[CELL_BYTES];
	const void *d = NULL;
	size_t n = 0;
	rr_ext_group_t *g = h->group_create(h->host_ctx);
	unsigned char *p = h->group_alloc(h->host_ctx, g, CELL_BYTES);
	rr_ext_cell_t *c = h->cell_create(h->host_ctx);
	int ok = c != NULL && p != NULL;

	memset(p, 7, CELL_BYTES);
	ok = ok && h->cell_pin(h->host_ctx, c, &d, &n) == NULL;
	ok = ok && h->cell_publish(h->host_ctx, NULL, g, p, CELL_BYTES) == RR_EXT_CELL_INVALID;
	ok = ok && h->cell_publish(h->host_ctx, c, g, outside, CELL_BYTES) == RR_EXT_CELL_INVALID;
	ok = ok && h->cell_publish(h->host_ctx, c, g, p, 0) == RR_EXT_CELL_INVALID;
	ok = ok && h->cell_publish(h->host_ctx, c, g, p, CELL_BYTES) == 0;
	ok = ok && h->cell_publish(h->host_ctx, c, g, p, CELL_BYTES) == RR_EXT_CELL_INVALID;
	ok = ok && h->group_alloc(h->host_ctx, g, 8) == NULL;
	h->group_destroy(h->host_ctx, g);

	rr_ext_version_t *v = h->cell_pin(h->host_ctx, c, &d, &n);

	ok = ok && v != NULL && n == CELL_BYTES && ((const unsigned char *) d)[0] == 7;
	h->cell_unpin(h->host_ctx, v);
	h->cell_destroy(h->host_ctx, c);
	return ok;
}

static int cell_stop_readers(void)
{
	const rr_ext_host_t *h = g_host;
	void *r = NULL;

	atomic_store(&g_reader_stop, 1);

	for (int i = 0; i < READERS_MAX; i++) {
		if (g_reader[i] != NULL) {
			h->thread_join(h->host_ctx, g_reader[i], &r);
			g_reader[i] = NULL;
		}
	}

	return (atomic_load(&g_reader_reads) > 0 ? 1 << 16 : 0) | atomic_load(&g_reader_bad);
}

/*
 * 0 create cell a (1 when made), 1 publish 64 bytes of value b into cell a (the status), 2 pin
 * cell a into pin slot b and return its first byte (-1 for an empty cell, -2 for a wrong length),
 * 3 last byte of pin slot a, read again, 4 unpin slot a, 5 destroy cell a, 6 misuse is refused
 * (1 when all of it is), 7 start reader a, 8 stop the readers: bit 16 is set when they read, the
 * low bits count the torn reads, 9 the reads so far.
 */
int rr_test_cell(int op, int a, int b)
{
	const rr_ext_host_t *h = g_host;
	const void *d = NULL;
	size_t n = 0;

	switch (op) {
		case 0:
			g_cell[a] = h->cell_create(h->host_ctx);
			return g_cell[a] != NULL;
		case 1:
			return publish_value(a, b);
		case 2:
			g_pin[b] = h->cell_pin(h->host_ctx, g_cell[a], &d, &n);
			g_pin_data[b] = d;
			return g_pin[b] == NULL ? -1 : (n != CELL_BYTES ? -2 : g_pin_data[b][0]);
		case 3:
			return g_pin_data[a][CELL_BYTES - 1];
		case 4:
			h->cell_unpin(h->host_ctx, g_pin[a]);
			g_pin[a] = NULL;
			return 0;
		case 5:
			h->cell_destroy(h->host_ctx, g_cell[a]);
			g_cell[a] = NULL;
			return 0;
		case 6:
			return cell_misuse();
		case 7:
			return h->thread_start(h->host_ctx, cell_reader, NULL, &g_reader[a]);
		case 8:
			return cell_stop_readers();
		case 9:
			return atomic_load(&g_reader_reads);
		default:
			return -1;
	}
}

static void cells_shutdown(void)
{
	atomic_store(&g_reader_stop, 1);
}
#endif

#if defined(VARIANT_SETTINGS) || defined(VARIANT_SETTINGS_REQ) || defined(VARIANT_SETTINGS_TABLE)
#define HAS_SETTINGS 1
#endif

#ifdef HAS_SETTINGS
static uint64_t g_num[5];
static char g_text[4][256];
static int g_wrong_type;

RR_EXT_EXPORT uint64_t rr_test_ext_num(int idx);
RR_EXT_EXPORT const char *rr_test_ext_text(int idx);
RR_EXT_EXPORT int rr_test_ext_wrong_type(void);
RR_EXT_EXPORT int rr_test_ext_late_setting(void);
RR_EXT_EXPORT int rr_test_ext_late_table(void);

uint64_t rr_test_ext_num(int idx)
{
	return g_num[idx];
}

const char *rr_test_ext_text(int idx)
{
	return g_text[idx];
}

int rr_test_ext_wrong_type(void)
{
	return g_wrong_type;
}

int rr_test_ext_late_setting(void)
{
	rr_ext_setting_def_t d = {sizeof(d), RR_EXT_SETTING_U32, 0, "late", "1", 0, 0, NULL};

	return g_host->register_setting(g_host->host_ctx, &d);
}

int rr_test_ext_late_table(void)
{
	static const rr_ext_setting_def_t late[] = {RR_EXT_U32("late", "1", 0, 0)};

	return g_host->register_settings(g_host->host_ctx, late, 1);
}

static void copy_text(int idx, const char *p)
{
	snprintf(g_text[idx], sizeof(g_text[idx]), "%s", p);
}

static int declare(const rr_ext_host_t *h)
{
	void *c = h->host_ctx;
#ifdef VARIANT_SETTINGS_TABLE
	static const rr_ext_setting_def_t table[] = {
	    RR_EXT_U32("count", "5", 1, 100),
	    RR_EXT_SIZE("cache", "1MB", 1024, 1ull << 30),
	    RR_EXT_DURATION("every", "10s", 1000, 3600000),
	    RR_EXT_BOOL("on", "false"),
	    RR_EXT_ENUM("mode", "fast", "off,fast,full"),
	    RR_EXT_PATH("file", "stats/x.dat", 100),
	    RR_EXT_SECRET("token", "default-token", 0),
	    RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_U32, RR_EXT_SETTING_LIVE, "lcount", "5", 1, 100, NULL),
	    RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_ENUM, RR_EXT_SETTING_LIVE, "lmode", "fast", 0, 0,
		                     "off,fast,full"),
	};
#else
	rr_ext_setting_def_t count = {sizeof(count), RR_EXT_SETTING_U32, 0, "count", "5", 1, 100, NULL};
	rr_ext_setting_def_t cache = {sizeof(cache), RR_EXT_SETTING_SIZE, 0,   "cache", "1MB",
	                              1024,          1ull << 30,          NULL};
	rr_ext_setting_def_t every = {
	    sizeof(every), RR_EXT_SETTING_DURATION, 0, "every", "10s", 1000, 3600000, NULL};
	rr_ext_setting_def_t on = {sizeof(on), RR_EXT_SETTING_BOOL, 0, "on", "false", 0, 0, NULL};
	rr_ext_setting_def_t mode = {sizeof(mode),   RR_EXT_SETTING_ENUM, 0, "mode", "fast", 0, 0,
	                             "off,fast,full"};
	rr_ext_setting_def_t file = {
	    sizeof(file), RR_EXT_SETTING_PATH, 0, "file", "stats/x.dat", 0, 100, NULL};
	rr_ext_setting_def_t token = {
	    sizeof(token), RR_EXT_SETTING_STRING, RR_EXT_SETTING_SECRET, "token", "default-token", 0, 0,
	    NULL};
	rr_ext_setting_def_t lcount = {
	    sizeof(lcount), RR_EXT_SETTING_U32, RR_EXT_SETTING_LIVE, "lcount", "5", 1, 100, NULL};
	rr_ext_setting_def_t lmode = {
	    sizeof(lmode),  RR_EXT_SETTING_ENUM, RR_EXT_SETTING_LIVE, "lmode", "fast", 0, 0,
	    "off,fast,full"};
#endif
	const char *p = NULL;
	uint64_t scratch = 0;

#ifdef VARIANT_SETTINGS_TABLE
	if (!RR_EXT_HOST_HAS(h, register_settings) ||
	    h->register_settings(c, table, sizeof(table) / sizeof(table[0])) != 0) {
		return 1;
	}
#else
	if (h->register_setting(c, &count) != 0 || h->register_setting(c, &cache) != 0 ||
	    h->register_setting(c, &every) != 0 || h->register_setting(c, &on) != 0 ||
	    h->register_setting(c, &mode) != 0 || h->register_setting(c, &file) != 0 ||
	    h->register_setting(c, &token) != 0 || h->register_setting(c, &lcount) != 0 ||
	    h->register_setting(c, &lmode) != 0) {
		return 1;
	}
#endif

#ifdef VARIANT_SETTINGS_REQ
	rr_ext_setting_def_t must = {sizeof(must), RR_EXT_SETTING_STRING, 0, "must", NULL, 0, 0, NULL};

	if (h->register_setting(c, &must) != 0 || h->get_string(c, "must", &p) != 0) {
		return 1;
	}

	copy_text(3, p);
#endif

	if (h->get_u64(c, "count", &g_num[0]) != 0 || h->get_u64(c, "cache", &g_num[1]) != 0 ||
	    h->get_u64(c, "every", &g_num[2]) != 0 || h->get_u64(c, "on", &g_num[3]) != 0 ||
	    h->get_u64(c, "mode", &g_num[4]) != 0 || h->get_string(c, "mode", &p) != 0) {
		return 1;
	}

	copy_text(0, p);

	if (h->get_string(c, "file", &p) != 0) {
		return 1;
	}

	copy_text(1, p);

	if (h->get_string(c, "token", &p) != 0) {
		return 1;
	}

	copy_text(2, p);
	g_wrong_type = (h->get_u64(c, "file", &scratch) == -1 ? 1 : 0) +
	               (h->get_string(c, "count", &p) == -1 ? 1 : 0) +
	               (h->get_u64(c, "nokey", &scratch) == -1 ? 1 : 0);
	return 0;
}
#endif

#ifdef VARIANT_FILES
RR_EXT_EXPORT int rr_test_ext_fwrite(const char *name, size_t len);
RR_EXT_EXPORT int rr_test_ext_fread(const char *name, size_t *len);
RR_EXT_EXPORT int rr_test_ext_fremove(const char *name);
RR_EXT_EXPORT int rr_test_ext_flist(const char *must_have, int stop_after);

/* Writes len bytes of 'x'. */
int rr_test_ext_fwrite(const char *name, size_t len)
{
	char *buf = g_host->alloc(g_host->host_ctx, len + 1u);
	int rc = 0;

	if (buf == NULL) {
		return -100;
	}

	memset(buf, 'x', len);
	rc = g_host->file_write(g_host->host_ctx, name, buf, len);
	g_host->release(g_host->host_ctx, buf);
	return rc;
}

/* Returns 0 when every byte is 'x', and the length in *len. */
int rr_test_ext_fread(const char *name, size_t *len)
{
	void *data = NULL;
	int rc = g_host->file_load(g_host->host_ctx, name, &data, len);

	if (rc == 0) {
		for (size_t i = 0; i < *len; i++) {
			rc = ((const char *) data)[i] == 'x' ? rc : -100;
		}

		g_host->release(g_host->host_ctx, data);
	}

	return rc;
}

int rr_test_ext_fremove(const char *name)
{
	return g_host->file_remove(g_host->host_ctx, name);
}

typedef struct walk {
	const char *want;
	int n;
	int found;
	int stop_after;
} walk_t;

static int walk_name(void *user, const char *name)
{
	walk_t *w = user;

	w->n++;
	w->found |= w->want != NULL && strcmp(name, w->want) == 0;
	return w->stop_after > 0 && w->n >= w->stop_after ? 1 : 0;
}

/* Returns the number of files visited, or -1 when must_have was not listed. stop_after 0: no stop.
 */
int rr_test_ext_flist(const char *must_have, int stop_after)
{
	walk_t w = {must_have, 0, 0, stop_after};

	if (g_host->file_list(g_host->host_ctx, walk_name, &w) != 0) {
		return -2;
	}

	return must_have != NULL && !w.found ? -1 : w.n;
}
#endif

#ifdef VARIANT_COMMANDS
static int g_bad_regs;

RR_EXT_EXPORT int rr_test_ext_bad_regs(void);
RR_EXT_EXPORT int rr_test_ext_late_command(void);
RR_EXT_EXPORT int rr_test_ext_propose_outside(void);
RR_EXT_EXPORT int rr_test_ext_blob_get_outside(void);
RR_EXT_EXPORT int rr_test_ext_gfile_outside(void);
RR_EXT_EXPORT int rr_test_ext_gfile_worker(void);

int rr_test_ext_bad_regs(void)
{
	return g_bad_regs;
}

static int h_echo(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;

	if (in->body_len > out->cap) {
		return 1;
	}

	if (in->body_len != 0) {
		memcpy(out->data, in->body, in->body_len);
	}

	out->len = in->body_len;
	return 0;
}

static int h_fail(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;
	(void) in;
	snprintf(out->text, sizeof(out->text), "bad\nthing %s", in->principal);
	return 7;
}

static int h_over(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;
	(void) in;
	out->len = out->cap + 1u;
	return 0;
}

static int h_negative(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;
	(void) in;
	(void) out;
	return -5;
}

static uint8_t g_big[RR_EXT_BLOB_PROPOSE_MAX + 1u];

/* Body: the expected version (4 bytes, little endian), then the blob. Replies the new version. */
static int h_put(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;
	uint32_t version = 0;
	uint32_t now = 0;

	if (in->body_len < 4u || out->cap < 4u) {
		return 100;
	}

	for (int i = 3; i >= 0; i--) {
		version = (version << 8) | in->body[i];
	}

	int rc =
	    g_host->propose_blob(g_host->host_ctx, version, in->body + 4u, in->body_len - 4u, &now);

	if (rc != 0) {
		return -rc;
	}

	for (int i = 0; i < 4; i++) {
		out->data[i] = (uint8_t) (now >> (8 * i));
	}

	out->len = 4;
	return 0;
}

/* Replies the version (4 bytes), the blob length (4 bytes) and the start of the blob. */
static int h_get(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;
	(void) in;

	void *blob = NULL;
	size_t len = 0;
	uint32_t version = 0;

	if (out->cap < 8u) {
		return 100;
	}

	int rc = g_host->blob_get(g_host->host_ctx, &blob, &len, &version);

	if (rc != 0) {
		return -rc;
	}

	size_t copy = len < out->cap - 8u ? len : out->cap - 8u;

	for (int i = 0; i < 4; i++) {
		out->data[i] = (uint8_t) (version >> (8 * i));
		out->data[4 + i] = (uint8_t) ((uint32_t) len >> (8 * i));
	}

	if (copy != 0) {
		memcpy(out->data + 8, blob, copy);
	}

	g_host->release(g_host->host_ctx, blob);
	out->len = 8u + copy;
	return 0;
}

static int h_big(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;
	(void) in;
	(void) out;

	uint32_t now = 0;
	int rc = g_host->propose_blob(g_host->host_ctx, 1, g_big, sizeof(g_big), &now);

	return rc == 0 ? 100 : -rc;
}

int rr_test_ext_propose_outside(void)
{
	uint32_t now = 0;

	return g_host->propose_blob(g_host->host_ctx, 1, "x", 1, &now);
}

int rr_test_ext_blob_get_outside(void)
{
	void *blob = NULL;
	size_t len = 0;
	uint32_t version = 0;

	return g_host->blob_get(g_host->host_ctx, &blob, &len, &version);
}

int rr_test_ext_gfile_outside(void)
{
	uint32_t now = 0;

	return g_host->file_write_global(g_host->host_ctx, "g1", 0, "x", 1, &now);
}

static void *gfile_worker(void *arg)
{
	uint32_t now = 0;

	(void) arg;
	return (void *) (intptr_t) g_host->file_write_global(g_host->host_ctx, "g1", 0, "x", 1, &now);
}

/* The write from a thread that thread_start made: its result, or a code of the thread calls. */
int rr_test_ext_gfile_worker(void)
{
	rr_ext_thread_t *t = NULL;
	void *res = NULL;

	if (g_host->thread_start(g_host->host_ctx, gfile_worker, NULL, &t) != 0 ||
	    g_host->thread_join(g_host->host_ctx, t, &res) != 0) {
		return 1000;
	}

	return (int) (intptr_t) res;
}

static uint32_t read_u32(const uint8_t *p)
{
	return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) |
	       ((uint32_t) p[3] << 24);
}

static void write_u32(uint8_t *p, uint32_t v)
{
	for (int i = 0; i < 4; i++) {
		p[i] = (uint8_t) (v >> (8 * i));
	}
}

/* Body: the expected version (4), a file name of 2 bytes, the data. Replies the new version. */
static int h_gput(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;
	char name[3] = {0};
	uint32_t now = 0;

	if (in->body_len < 6u || out->cap < 4u) {
		return 100;
	}

	memcpy(name, in->body + 4, 2);

	int rc = g_host->file_write_global(g_host->host_ctx, name, read_u32(in->body), in->body + 6u,
	                                   in->body_len - 6u, &now);

	if (rc != 0) {
		return -rc;
	}

	write_u32(out->data, now);
	out->len = 4;
	return 0;
}

/* Body: the expected version (4) and a file name of 2 bytes. Replies the new version. */
static int h_grm(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;
	char name[3] = {0};
	uint32_t now = 0;

	if (in->body_len != 6u || out->cap < 4u) {
		return 100;
	}

	memcpy(name, in->body + 4, 2);

	int rc = g_host->file_remove_global(g_host->host_ctx, name, read_u32(in->body), &now);

	if (rc != 0) {
		return -rc;
	}

	write_u32(out->data, now);
	out->len = 4;
	return 0;
}

/* Body: a file name of 2 bytes. Replies the version (4), the length (4) and the start of the data.
 */
static int h_gget(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;
	char name[3] = {0};
	void *data = NULL;
	size_t len = 0;
	uint32_t version = 0;

	if (in->body_len != 2u || out->cap < 8u) {
		return 100;
	}

	memcpy(name, in->body, 2);

	int rc = g_host->file_load_global(g_host->host_ctx, name, &data, &len, &version);

	if (rc != 0) {
		return -rc;
	}

	size_t copy = len < out->cap - 8u ? len : out->cap - 8u;

	write_u32(out->data, version);
	write_u32(out->data + 4, (uint32_t) len);

	if (copy != 0) {
		memcpy(out->data + 8, data, copy);
	}

	g_host->release(g_host->host_ctx, data);
	out->len = 8u + copy;
	return 0;
}

/* Reply the version (4), the length (4) and the start of a pinned file. */
static int reply_pin(rr_ext_reply_t *out, uint32_t version, const void *data, size_t len)
{
	size_t copy = len < out->cap - 8u ? len : out->cap - 8u;

	write_u32(out->data, version);
	write_u32(out->data + 4, (uint32_t) len);

	if (copy != 0) {
		memcpy(out->data + 8, data, copy);
	}

	out->len = 8u + copy;
	return 0;
}

/* Body: a file name of 2 bytes. Pins the file, replies it and releases the pin. */
static int h_gpin(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;
	char name[3] = {0};
	const void *data = NULL;
	size_t len = 0;
	uint32_t version = 0;
	rr_ext_version_t *pin = NULL;

	if (in->body_len != 2u || out->cap < 8u) {
		return 100;
	}

	memcpy(name, in->body, 2);

	int rc = g_host->file_pin_global(g_host->host_ctx, name, &data, &len, &version, &pin);

	if (rc != 0) {
		return -rc;
	}

	reply_pin(out, version, data, len);
	g_host->cell_unpin(g_host->host_ctx, pin);
	return 0;
}

static rr_ext_version_t *g_held;
static const void *g_held_data;
static size_t g_held_len;
static uint32_t g_held_version;

/* Body: a file name of 2 bytes. Pins the file and keeps the pin until gdrop. */
static int h_ghold(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;
	char name[3] = {0};

	if (in->body_len != 2u || out->cap < 8u || g_held != NULL) {
		return 100;
	}

	memcpy(name, in->body, 2);

	int rc = g_host->file_pin_global(g_host->host_ctx, name, &g_held_data, &g_held_len,
	                                 &g_held_version, &g_held);

	return rc != 0 ? -rc : reply_pin(out, g_held_version, g_held_data, g_held_len);
}

/* Replies the file that gdrop's pin holds, as it was when pinned. */
static int h_gheld(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;
	(void) in;

	if (g_held == NULL || out->cap < 8u) {
		return 100;
	}

	return reply_pin(out, g_held_version, g_held_data, g_held_len);
}

static int h_gdrop(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;
	(void) in;
	(void) out;

	if (g_held == NULL) {
		return 100;
	}

	g_host->cell_unpin(g_host->host_ctx, g_held);
	g_held = NULL;
	return 0;
}

int rr_test_ext_late_command(void)
{
	rr_ext_command_def_t d = {sizeof(d), "late", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN, h_echo};

	return g_host->register_command(g_host->host_ctx, &d);
}

static int declare_commands(const rr_ext_host_t *h)
{
	void *c = h->host_ctx;
	rr_ext_command_def_t echo = {sizeof(echo), "echo", RR_EXT_CMD_TOPIC, RR_EXT_ACTION_CONSUME,
	                             h_echo};
	rr_ext_command_def_t fail = {sizeof(fail), "fail", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                             h_fail};
	rr_ext_command_def_t over = {sizeof(over), "over", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                             h_over};
	rr_ext_command_def_t neg = {sizeof(neg), "neg", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                            h_negative};
	rr_ext_command_def_t put = {sizeof(put), "put", RR_EXT_CMD_TOPIC, RR_EXT_ACTION_ADMIN, h_put};
	rr_ext_command_def_t putg = {sizeof(putg), "putg", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                             h_put};
	rr_ext_command_def_t big = {sizeof(big), "big", RR_EXT_CMD_TOPIC, RR_EXT_ACTION_ADMIN, h_big};
	rr_ext_command_def_t get = {sizeof(get), "get", RR_EXT_CMD_TOPIC, RR_EXT_ACTION_ADMIN, h_get};
	rr_ext_command_def_t getg = {sizeof(getg), "getg", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                             h_get};
	rr_ext_command_def_t gput = {sizeof(gput), "gput", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                             h_gput};
	rr_ext_command_def_t grm = {sizeof(grm), "grm", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN, h_grm};
	rr_ext_command_def_t gget = {sizeof(gget), "gget", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                             h_gget};
	rr_ext_command_def_t gpin = {sizeof(gpin), "gpin", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                             h_gpin};
	rr_ext_command_def_t ghold = {sizeof(ghold), "ghold", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                              h_ghold};
	rr_ext_command_def_t gheld = {sizeof(gheld), "gheld", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                              h_gheld};
	rr_ext_command_def_t gdrop = {sizeof(gdrop), "gdrop", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                              h_gdrop};
	rr_ext_setting_def_t gquota[] = {RR_EXT_DISK_GLOBAL_SIZE("gquota", "1KB", 0, 1ull << 20)};
	rr_ext_command_def_t bad_op = {sizeof(bad_op), "Bad-Op", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                               h_echo};
	rr_ext_command_def_t bad_scope = {sizeof(bad_scope), "x1", 0, RR_EXT_ACTION_ADMIN, h_echo};
	rr_ext_command_def_t bad_action = {sizeof(bad_action), "x2", RR_EXT_CMD_GLOBAL, 1u, h_echo};
	rr_ext_command_def_t no_fn = {sizeof(no_fn), "x3", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                              NULL};
	rr_ext_command_def_t again = {sizeof(again), "echo", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                              h_echo};
	rr_ext_command_def_t too_long = {sizeof(too_long), "abcdefghijklmnopqrstuvwxyz0123456",
	                                 RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN, h_echo};

	if (h->register_settings(c, gquota, 1) != 0 || h->register_command(c, &gput) != 0 ||
	    h->register_command(c, &grm) != 0 || h->register_command(c, &gget) != 0 ||
	    h->register_command(c, &gpin) != 0 || h->register_command(c, &ghold) != 0 ||
	    h->register_command(c, &gheld) != 0 || h->register_command(c, &gdrop) != 0) {
		return 1;
	}

	if (h->register_command(c, &put) != 0 || h->register_command(c, &putg) != 0 ||
	    h->register_command(c, &big) != 0 || h->register_command(c, &get) != 0 ||
	    h->register_command(c, &getg) != 0) {
		return 1;
	}

	if (h->register_command(c, &echo) != 0 || h->register_command(c, &fail) != 0 ||
	    h->register_command(c, &over) != 0 || h->register_command(c, &neg) != 0) {
		return 1;
	}

	g_bad_regs = (h->register_command(c, &bad_op) == -1) +
	             (h->register_command(c, &bad_scope) == -1) +
	             (h->register_command(c, &bad_action) == -1) +
	             (h->register_command(c, &no_fn) == -1) + (h->register_command(c, &again) == -1) +
	             (h->register_command(c, &too_long) == -1) + (h->register_command(c, NULL) == -1);
	return 0;
}
#endif

#ifdef VARIANT_BLOCK
RR_EXT_EXPORT int rr_test_ext_block_entered(void);
RR_EXT_EXPORT int rr_test_ext_block_hold(void);
RR_EXT_EXPORT int rr_test_ext_block_release(void);

static _Atomic int g_block_entered;
static _Atomic int g_block_open;

int rr_test_ext_block_entered(void)
{
	return atomic_load(&g_block_entered);
}

int rr_test_ext_block_hold(void)
{
	atomic_store(&g_block_open, 0);
	return 0;
}

int rr_test_ext_block_release(void)
{
	atomic_store(&g_block_open, 1);
	return 0;
}

/* Waits until released, at most the milliseconds of a 4-byte little-endian body, else 30 s. */
static int h_block(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	(void) ctx;

	uint64_t limit_ms = 30000;

	if (in->body_len == 4) {
		limit_ms = (uint64_t) in->body[0] | (uint64_t) in->body[1] << 8 |
		           (uint64_t) in->body[2] << 16 | (uint64_t) in->body[3] << 24;
	}

	rr_ext_mutex_t *m = g_host->mutex_create(g_host->host_ctx);
	rr_ext_cond_t *c = g_host->cond_create(g_host->host_ctx);
	int rc = m != NULL && c != NULL ? 0 : 1;

	atomic_fetch_add(&g_block_entered, 1);

	for (uint64_t waited = 0; rc == 0 && waited < limit_ms && atomic_load(&g_block_open) == 0;
	     waited += 5) {
		if (g_host->mutex_lock(g_host->host_ctx, m) != 0) {
			rc = 1;
		} else {
			(void) g_host->cond_timedwait(g_host->host_ctx, c, m, 5);
			rc = g_host->mutex_unlock(g_host->host_ctx, m) != 0;
		}
	}

	if (c != NULL) {
		g_host->cond_destroy(g_host->host_ctx, c);
	}

	if (m != NULL) {
		g_host->mutex_destroy(g_host->host_ctx, m);
	}

	out->len = 0;
	return rc;
}

static int declare_block(const rr_ext_host_t *h)
{
	rr_ext_command_def_t block = {sizeof(block), "block", RR_EXT_CMD_GLOBAL, RR_EXT_ACTION_ADMIN,
	                              h_block};

	return h->register_command(h->host_ctx, &block);
}
#endif

#ifdef VARIANT_COMMANDS
const char *rr_ext_name(void)
{
	return "test_cmds";
}
#elif defined(VARIANT_BLOCK)
const char *rr_ext_name(void)
{
	return "test_block";
}
#elif defined(VARIANT_VALIDATE)
const char *rr_ext_name(void)
{
	return "test_valid";
}
#elif defined(VARIANT_VALIDATE_B)
const char *rr_ext_name(void)
{
	return "test_valid_b";
}
#elif defined(VARIANT_FILES)
const char *rr_ext_name(void)
{
	return "test_files";
}
#elif defined(VARIANT_GROUPS)
const char *rr_ext_name(void)
{
	return "test_groups";
}
#elif defined(VARIANT_THREADS)
const char *rr_ext_name(void)
{
	return "test_threads";
}
#elif defined(VARIANT_CELLS)
const char *rr_ext_name(void)
{
	return "test_cells";
}
#elif defined(VARIANT_CHECK)
const char *rr_ext_name(void)
{
	return "test_check";
}
#elif defined(VARIANT_OTHER)
const char *rr_ext_name(void)
{
	return "test_other";
}
#elif defined(VARIANT_BAD_NAME)
const char *rr_ext_name(void)
{
	return "Bad-Name";
}
#elif defined(VARIANT_REJECT)
const char *rr_ext_name(void)
{
	return "test_reject";
}
#elif defined(VARIANT_VETO)
const char *rr_ext_name(void)
{
	return "test_veto";
}
#elif defined(VARIANT_LATE_A)
const char *rr_ext_name(void)
{
	return "test_late_a";
}
#elif defined(VARIANT_LATE_B)
const char *rr_ext_name(void)
{
	return "test_late_b";
}
#elif defined(VARIANT_LEADER)
const char *rr_ext_name(void)
{
	return "test_leader";
}
#elif defined(VARIANT_SCOPED)
const char *rr_ext_name(void)
{
	return "test_scoped";
}
#elif defined(HAS_SETTINGS)
const char *rr_ext_name(void)
{
	return "test_settings";
}
#elif !defined(VARIANT_NO_NAME)
const char *rr_ext_name(void)
{
	return "test_good";
}
#endif

#ifdef VARIANT_BAD_ABI
uint32_t rr_ext_abi_version(void)
{
	return RR_EXT_ABI_VERSION + 98u;
}
#else
uint32_t rr_ext_abi_version(void)
{
	return RR_EXT_ABI_VERSION;
}
#endif

#ifndef VARIANT_NO_INIT
int rr_ext_init(const rr_ext_host_t *host, void **ctx)
{
#ifdef VARIANT_INIT_FAILS
	(void) host;
	(void) ctx;
	return 3;
#else
	void *p = host->alloc(host->host_ctx, 16);

	if (p == NULL || host->size < sizeof(*host) || host->abi_version != RR_EXT_ABI_VERSION) {
		return 1;
	}

	host->release(host->host_ctx, p);
	g_host = host;
	*ctx = &g_lines;
	host->log(host->host_ctx, RR_EXT_LOG_INFO, "test extension started");

#ifdef VARIANT_COMMANDS
	if (declare_commands(host) != 0) {
		return 6;
	}

	return 0;
#elif defined(VARIANT_BLOCK)
	return declare_block(host) != 0 ? 6 : 0;
#elif defined(VARIANT_VALIDATE) || defined(VARIANT_VALIDATE_B)
	return host->register_hooks(host->host_ctx, &g_validate_hooks) != 0 ? 2 : 0;
#else
	if (host->register_hooks(host->host_ctx, &g_hooks) != 0) {
		return 2;
	}

	g_second_register = host->register_hooks(host->host_ctx, &g_hooks);

#ifdef HAS_SETTINGS
	if (declare(host) != 0) {
		return 4;
	}
#endif

#ifdef VARIANT_FILES
	{
		static const rr_ext_setting_def_t quota[] = {
		    RR_EXT_DISK_SIZE("quota", "1KB", 0, 1ull << 20)};

		if (host->register_settings(host->host_ctx, quota, 1) != 0) {
			return 5;
		}
	}
#endif

#if defined(VARIANT_LATE_A) || defined(VARIANT_LATE_B) || defined(VARIANT_LEADER) ||               \
    defined(VARIANT_FILES) || defined(VARIANT_GROUPS) || defined(VARIANT_THREADS) ||               \
    defined(VARIANT_CELLS) || defined(VARIANT_CHECK)
	return 0;
#else
	return host->register_log_sink(host->host_ctx, sink, NULL);
#endif
#endif
#endif
}
#endif

void rr_ext_shutdown(void *ctx)
{
	(void) ctx;
	g_shutdown_called = 1;
#ifdef VARIANT_THREADS
	threads_shutdown();
#endif
#ifdef VARIANT_CELLS
	cells_shutdown();
#endif
}
