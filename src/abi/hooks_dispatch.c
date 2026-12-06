/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ext_manager_internal.h"
#include "ratchet/abi/hooks.h"
#include "ratchet/core/endian.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/platform/clock.h"

/* Set before other threads run or published with release stores, and read with acquire loads. */
static _Atomic(const struct rr_ext_manager *) g_manager;
static atomic_bool g_active;
static atomic_bool g_leader;
static atomic_bool g_scoped; /* a loaded extension is topic-scoped */

static uint64_t now_us(void)
{
	uint64_t t = 0;

	return rr_clock_monotonic_us(&t) == RR_OK ? t : 0;
}

void rr_hooks_set_manager(const struct rr_ext_manager *m)
{
	bool any = false;
	bool cmds = false;
	bool scoped = false;

	for (size_t i = 0; m != NULL && i < m->count; i++) {
		any = any || m->slots[i].has_hooks;
		cmds = cmds || m->slots[i].command_count > 0;
		scoped = scoped || (m->slots[i].has_hooks &&
		                    (m->slots[i].hooks.flags & RR_EXT_HOOKS_TOPIC_SCOPED) != 0);
	}

	atomic_store_explicit(&g_scoped, scoped, memory_order_release);

	if (any || cmds) {
		atomic_store_explicit(&g_manager, m, memory_order_release);
		atomic_store_explicit(&g_active, any, memory_order_release);
	} else {
		atomic_store_explicit(&g_active, false, memory_order_release);
		atomic_store_explicit(&g_manager, NULL, memory_order_release);
	}
}

void rr_hooks_set_leader(bool leader)
{
	atomic_store_explicit(&g_leader, leader, memory_order_release);
}

bool rr_hooks_active(void)
{
	return atomic_load_explicit(&g_active, memory_order_acquire);
}

/* The slots that a reader may see: a late add publishes a slot after it is whole. */
static size_t slot_count(const struct rr_ext_manager *m)
{
	return atomic_load_explicit(&m->published, memory_order_acquire);
}

bool rr_hooks_has_scoped(void)
{
	return atomic_load_explicit(&g_scoped, memory_order_acquire);
}

uint32_t rr_hooks_ext_bit(const char *name)
{
	if (!rr_hooks_active()) {
		return 0;
	}

	const struct rr_ext_manager *m = atomic_load_explicit(&g_manager, memory_order_acquire);

	for (size_t i = 0; m != NULL && i < slot_count(m); i++) {
		if (strcmp(m->slots[i].name, name) == 0) {
			return 1u << i;
		}
	}

	return 0;
}

bool rr_hooks_ext_loaded(const char *name, bool *apply_hooks)
{
	const struct rr_ext_manager *m = atomic_load_explicit(&g_manager, memory_order_acquire);

	for (size_t i = 0; m != NULL && i < slot_count(m); i++) {
		const ext_slot_t *s = &m->slots[i];

		if (strcmp(s->name, name) == 0) {
			const rr_ext_hooks_t *h = &s->hooks;

			*apply_hooks =
			    s->has_hooks &&
			    (h->after_apply != NULL || h->after_roll != NULL || h->after_detach != NULL ||
				 h->after_drop != NULL || h->after_alter != NULL ||
				 h->on_topic_ext_changed != NULL || h->on_file_changed != NULL);
			return true;
		}
	}

	return false;
}

size_t rr_hooks_ext_names(const char **names, size_t max)
{
	const struct rr_ext_manager *m = atomic_load_explicit(&g_manager, memory_order_acquire);
	size_t n = 0;

	for (size_t i = 0; m != NULL && i < slot_count(m) && n < max; i++) {
		names[n++] = m->slots[i].name;
	}

	return n;
}

const struct rr_ext_manager *rr_hooks_manager(void)
{
	return atomic_load_explicit(&g_manager, memory_order_acquire);
}

/* A leader hook runs only while this node leads. */
static bool runs(const ext_slot_t *s, rr_ext_hook_t hook)
{
	return s->has_hooks && ((s->hooks.leader_only & RR_EXT_HOOK_BIT(hook)) == 0 ||
	                        atomic_load_explicit(&g_leader, memory_order_acquire));
}

/* The manager that a call reads. Call it only after the active flag was seen. */
static const struct rr_ext_manager *manager(void)
{
	return atomic_load_explicit(&g_manager, memory_order_acquire);
}

/* A topic-scoped extension runs a hook of one topic only when the topic enabled it. */
static bool runs_topic(const ext_slot_t *s, size_t i, rr_ext_hook_t hook, uint32_t topic_mask)
{
	return runs(s, hook) && ((s->hooks.flags & RR_EXT_HOOKS_TOPIC_SCOPED) == 0 ||
	                         topic_mask == RR_EXT_MASK_ALL || (topic_mask & (1u << i)) != 0);
}

int rr_hooks_before_accept(rr_ext_accept_event_t *ev)
{
	if (!rr_hooks_active()) {
		return RR_EXT_CONTINUE;
	}

	const struct rr_ext_manager *m = manager();

	ev->size = (uint32_t) sizeof(*ev);
	ev->start_us = now_us();

	for (size_t i = 0; i < slot_count(m); i++) {
		const ext_slot_t *s = &m->slots[i];

		if (runs(s, RR_EXT_HOOK_BEFORE_ACCEPT) && s->hooks.before_accept != NULL &&
		    s->hooks.before_accept(s->hooks.ctx, ev) == RR_EXT_REJECT) {
			return RR_EXT_REJECT;
		}
	}

	return RR_EXT_CONTINUE;
}

void rr_hooks_after_accept(const rr_ext_accept_event_t *ev, int result)
{
	if (!rr_hooks_active()) {
		return;
	}

	const struct rr_ext_manager *m = manager();
	uint64_t end_us = now_us();

	for (size_t i = 0; i < slot_count(m); i++) {
		const ext_slot_t *s = &m->slots[i];

		if (runs(s, RR_EXT_HOOK_AFTER_ACCEPT) && s->hooks.after_accept != NULL) {
			s->hooks.after_accept(s->hooks.ctx, ev, result, end_us);
		}
	}
}

void rr_hooks_on_disconnect(rr_ext_disconnect_event_t *ev)
{
	if (!rr_hooks_active()) {
		return;
	}

	const struct rr_ext_manager *m = manager();

	ev->size = (uint32_t) sizeof(*ev);
	ev->end_us = now_us();

	for (size_t i = 0; i < slot_count(m); i++) {
		const ext_slot_t *s = &m->slots[i];

		if (runs(s, RR_EXT_HOOK_ON_DISCONNECT) && s->hooks.on_disconnect != NULL) {
			s->hooks.on_disconnect(s->hooks.ctx, ev);
		}
	}
}

/* A before hook that decides: the first reject stops the chain. */
#define RR_DEFINE_BEFORE(fn_name, type, field, hook)                                               \
	int fn_name(type *ev)                                                                          \
	{                                                                                              \
		if (!rr_hooks_active()) {                                                                  \
			return RR_EXT_CONTINUE;                                                                \
		}                                                                                          \
                                                                                                   \
		const struct rr_ext_manager *m = manager();                                                \
                                                                                                   \
		ev->size = (uint32_t) sizeof(*ev);                                                         \
		ev->start_us = now_us();                                                                   \
                                                                                                   \
		for (size_t i = 0; i < slot_count(m); i++) {                                               \
			const ext_slot_t *s = &m->slots[i];                                                    \
                                                                                                   \
			if (runs(s, hook) && s->hooks.field != NULL &&                                         \
			    s->hooks.field(s->hooks.ctx, ev) == RR_EXT_REJECT) {                               \
				return RR_EXT_REJECT;                                                              \
			}                                                                                      \
		}                                                                                          \
                                                                                                   \
		return RR_EXT_CONTINUE;                                                                    \
	}

/* An after hook: every extension sees it. */
#define RR_DEFINE_AFTER(fn_name, type, field, hook)                                                \
	void fn_name(const type *ev, int result)                                                       \
	{                                                                                              \
		if (!rr_hooks_active()) {                                                                  \
			return;                                                                                \
		}                                                                                          \
                                                                                                   \
		const struct rr_ext_manager *m = manager();                                                \
		uint64_t end_us = now_us();                                                                \
                                                                                                   \
		for (size_t i = 0; i < slot_count(m); i++) {                                               \
			const ext_slot_t *s = &m->slots[i];                                                    \
                                                                                                   \
			if (runs(s, hook) && s->hooks.field != NULL) {                                         \
				s->hooks.field(s->hooks.ctx, ev, result, end_us);                                  \
			}                                                                                      \
		}                                                                                          \
	}

/* The same for a hook of one topic: topic_mask limits a topic-scoped extension. */
#define RR_DEFINE_TOPIC_BEFORE(fn_name, type, field, hook)                                         \
	int fn_name(type *ev, uint32_t topic_mask)                                                     \
	{                                                                                              \
		if (!rr_hooks_active()) {                                                                  \
			return RR_EXT_CONTINUE;                                                                \
		}                                                                                          \
                                                                                                   \
		const struct rr_ext_manager *m = manager();                                                \
                                                                                                   \
		ev->size = (uint32_t) sizeof(*ev);                                                         \
		ev->start_us = now_us();                                                                   \
                                                                                                   \
		for (size_t i = 0; i < slot_count(m); i++) {                                               \
			const ext_slot_t *s = &m->slots[i];                                                    \
                                                                                                   \
			if (runs_topic(s, i, hook, topic_mask) && s->hooks.field != NULL &&                    \
			    s->hooks.field(s->hooks.ctx, ev) == RR_EXT_REJECT) {                               \
				return RR_EXT_REJECT;                                                              \
			}                                                                                      \
		}                                                                                          \
                                                                                                   \
		return RR_EXT_CONTINUE;                                                                    \
	}

#define RR_DEFINE_TOPIC_AFTER(fn_name, type, field, hook)                                          \
	void fn_name(const type *ev, int result, uint32_t topic_mask)                                  \
	{                                                                                              \
		if (!rr_hooks_active()) {                                                                  \
			return;                                                                                \
		}                                                                                          \
                                                                                                   \
		const struct rr_ext_manager *m = manager();                                                \
		uint64_t end_us = now_us();                                                                \
                                                                                                   \
		for (size_t i = 0; i < slot_count(m); i++) {                                               \
			const ext_slot_t *s = &m->slots[i];                                                    \
                                                                                                   \
			if (runs_topic(s, i, hook, topic_mask) && s->hooks.field != NULL) {                    \
				s->hooks.field(s->hooks.ctx, ev, result, end_us);                                  \
			}                                                                                      \
		}                                                                                          \
	}

RR_DEFINE_TOPIC_BEFORE(rr_hooks_before_publish, rr_ext_publish_event_t, before_publish,
                       RR_EXT_HOOK_BEFORE_PUBLISH)
_Static_assert(RR_EXT_VERDICT_TEXT_BYTES == RR_EXT_VERDICT_TEXT_MAX,
               "the verdict text limit is the command text limit");

int rr_hooks_validate_publish(const rr_ext_validate_event_t *ev, uint32_t topic_mask,
                              rr_ext_verdict_t *verdict)
{
	memset(verdict, 0, sizeof(*verdict));

	if (!rr_hooks_active()) {
		return RR_EXT_CONTINUE;
	}

	const struct rr_ext_manager *m = manager();

	for (size_t i = 0; i < slot_count(m); i++) {
		const ext_slot_t *s = &m->slots[i];
		rr_ext_verdict_t v;

		if (!runs_topic(s, i, RR_EXT_HOOK_VALIDATE_PUBLISH, topic_mask) ||
		    s->hooks.validate_publish == NULL) {
			continue;
		}

		memset(&v, 0, sizeof(v));

		if (s->hooks.validate_publish(s->hooks.ctx, ev, &v) == RR_EXT_REJECT) {
			memset(verdict, 0, sizeof(*verdict));
			verdict->code = v.code != 0 ? v.code : 1u;
			memcpy(verdict->text, v.text, sizeof(verdict->text));
			rr_ext_text_clean(verdict->text, sizeof(verdict->text));
			snprintf(verdict->ext, sizeof(verdict->ext), "%s", s->name);
			return RR_EXT_REJECT;
		}

		if (v.payload_tag != 0) {
			verdict->payload_tag = v.payload_tag;
		}
	}

	return RR_EXT_CONTINUE;
}

RR_DEFINE_TOPIC_AFTER(rr_hooks_after_publish, rr_ext_publish_event_t, after_publish,
                      RR_EXT_HOOK_AFTER_PUBLISH)
RR_DEFINE_BEFORE(rr_hooks_before_commit, rr_ext_commit_event_t, before_commit,
                 RR_EXT_HOOK_BEFORE_COMMIT)
RR_DEFINE_AFTER(rr_hooks_after_commit, rr_ext_commit_event_t, after_commit,
                RR_EXT_HOOK_AFTER_COMMIT)

RR_DEFINE_AFTER(rr_hooks_after_flush, rr_ext_flush_event_t, after_flush, RR_EXT_HOOK_AFTER_FLUSH)
RR_DEFINE_AFTER(rr_hooks_after_apply, rr_ext_apply_event_t, after_apply, RR_EXT_HOOK_AFTER_APPLY)
RR_DEFINE_AFTER(rr_hooks_after_checkpoint, rr_ext_checkpoint_event_t, after_checkpoint,
                RR_EXT_HOOK_AFTER_CHECKPOINT)
RR_DEFINE_AFTER(rr_hooks_after_compact, rr_ext_compact_event_t, after_compact,
                RR_EXT_HOOK_AFTER_COMPACT)
RR_DEFINE_TOPIC_AFTER(rr_hooks_after_roll, rr_ext_roll_event_t, after_roll, RR_EXT_HOOK_AFTER_ROLL)
RR_DEFINE_TOPIC_AFTER(rr_hooks_after_detach, rr_ext_detach_event_t, after_detach,
                      RR_EXT_HOOK_AFTER_DETACH)
RR_DEFINE_TOPIC_AFTER(rr_hooks_after_drop, rr_ext_drop_event_t, after_drop, RR_EXT_HOOK_AFTER_DROP)
RR_DEFINE_TOPIC_AFTER(rr_hooks_after_alter, rr_ext_alter_event_t, after_alter,
                      RR_EXT_HOOK_AFTER_ALTER)
RR_DEFINE_TOPIC_AFTER(rr_hooks_after_sample, rr_ext_sample_event_t, after_sample,
                      RR_EXT_HOOK_AFTER_SAMPLE)

int rr_hooks_on_topic_ext_changed(rr_ext_topic_change_event_t *ev)
{
	if (!rr_hooks_active()) {
		return 0;
	}

	const struct rr_ext_manager *m = manager();

	ev->size = (uint32_t) sizeof(*ev);
	ev->start_us = now_us();

	for (size_t i = 0; i < slot_count(m); i++) {
		const ext_slot_t *s = &m->slots[i];

		if (strcmp(s->name, ev->ext) == 0) {
			if (runs(s, RR_EXT_HOOK_ON_TOPIC_EXT_CHANGED) &&
			    s->hooks.on_topic_ext_changed != NULL) {
				return s->hooks.on_topic_ext_changed(s->hooks.ctx, ev);
			}

			return 0;
		}
	}

	return 0;
}

int rr_hooks_on_file_changed(rr_ext_file_change_event_t *ev)
{
	const struct rr_ext_manager *m = rr_hooks_manager();

	if (m == NULL) {
		return 0;
	}

	ev->size = (uint32_t) sizeof(*ev);
	ev->start_us = now_us();

	for (size_t i = 0; i < slot_count(m); i++) {
		const ext_slot_t *s = &m->slots[i];

		if (strcmp(s->name, ev->ext) == 0) {
			rr_ext_gcache_refresh((ext_slot_t *) (uintptr_t) s, ev);

			if (runs(s, RR_EXT_HOOK_ON_FILE_CHANGED) && s->hooks.on_file_changed != NULL) {
				return s->hooks.on_file_changed(s->hooks.ctx, ev);
			}

			return 0;
		}
	}

	return 0;
}

uint64_t rr_hooks_now_us(void)
{
	return now_us();
}

void rr_hooks_on_txn_begin(rr_ext_txn_event_t *ev)
{
	if (!rr_hooks_active()) {
		return;
	}

	const struct rr_ext_manager *m = manager();

	ev->size = (uint32_t) sizeof(*ev);
	ev->start_us = now_us();

	for (size_t i = 0; i < slot_count(m); i++) {
		const ext_slot_t *s = &m->slots[i];

		if (runs(s, RR_EXT_HOOK_ON_TXN_BEGIN) && s->hooks.on_txn_begin != NULL) {
			s->hooks.on_txn_begin(s->hooks.ctx, ev);
		}
	}
}

void rr_hooks_on_txn_abort(rr_ext_txn_event_t *ev)
{
	if (!rr_hooks_active()) {
		return;
	}

	const struct rr_ext_manager *m = manager();

	ev->size = (uint32_t) sizeof(*ev);
	ev->end_us = now_us();

	for (size_t i = 0; i < slot_count(m); i++) {
		const ext_slot_t *s = &m->slots[i];

		if (runs(s, RR_EXT_HOOK_ON_TXN_ABORT) && s->hooks.on_txn_abort != NULL) {
			s->hooks.on_txn_abort(s->hooks.ctx, ev);
		}
	}
}

uint64_t rr_hooks_principal_hash(const char *principal)
{
	uint8_t digest[RR_SHA256_BYTES];

	if (rr_crypto_sha256((const uint8_t *) principal, strlen(principal), digest) != RR_OK) {
		return 0;
	}

	return rr_get_le64(digest);
}
