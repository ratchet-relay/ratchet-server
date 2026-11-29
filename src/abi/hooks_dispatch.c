#include <string.h>

#include "abi/hooks.h"
#include "core/endian.h"
#include "crypto/crypto.h"
#include "ext_manager_internal.h"
#include "platform/clock.h"

/* Set at startup before other threads run and cleared after they stop, so no lock is needed. */
static const struct rr_ext_manager *g_manager;
static bool g_active;

static uint64_t now_us(void)
{
	uint64_t t = 0;

	return rr_clock_monotonic_us(&t) == RR_OK ? t : 0;
}

void rr_hooks_set_manager(const struct rr_ext_manager *m)
{
	bool any = false;

	for (size_t i = 0; m != NULL && i < m->count; i++) {
		any = any || m->slots[i].has_hooks;
	}

	g_manager = any ? m : NULL;
	g_active = any;
}

bool rr_hooks_active(void)
{
	return g_active;
}

int rr_hooks_before_accept(rr_ext_accept_event_t *ev)
{
	if (!g_active) {
		return RR_EXT_CONTINUE;
	}

	ev->size = (uint32_t) sizeof(*ev);
	ev->start_us = now_us();

	for (size_t i = 0; i < g_manager->count; i++) {
		const ext_slot_t *s = &g_manager->slots[i];

		if (s->has_hooks && s->hooks.before_accept != NULL &&
		    s->hooks.before_accept(s->hooks.ctx, ev) == RR_EXT_REJECT) {
			return RR_EXT_REJECT;
		}
	}

	return RR_EXT_CONTINUE;
}

void rr_hooks_after_accept(const rr_ext_accept_event_t *ev, int result)
{
	if (!g_active) {
		return;
	}

	uint64_t end_us = now_us();

	for (size_t i = 0; i < g_manager->count; i++) {
		const ext_slot_t *s = &g_manager->slots[i];

		if (s->has_hooks && s->hooks.after_accept != NULL) {
			s->hooks.after_accept(s->hooks.ctx, ev, result, end_us);
		}
	}
}

void rr_hooks_on_disconnect(rr_ext_disconnect_event_t *ev)
{
	if (!g_active) {
		return;
	}

	ev->size = (uint32_t) sizeof(*ev);
	ev->end_us = now_us();

	for (size_t i = 0; i < g_manager->count; i++) {
		const ext_slot_t *s = &g_manager->slots[i];

		if (s->has_hooks && s->hooks.on_disconnect != NULL) {
			s->hooks.on_disconnect(s->hooks.ctx, ev);
		}
	}
}

/* A before hook that decides: the first reject stops the chain. */
#define RR_DEFINE_BEFORE(fn_name, type, field)                                                     \
	int fn_name(type *ev)                                                                          \
	{                                                                                              \
		if (!g_active) {                                                                           \
			return RR_EXT_CONTINUE;                                                                \
		}                                                                                          \
                                                                                                   \
		ev->size = (uint32_t) sizeof(*ev);                                                         \
		ev->start_us = now_us();                                                                   \
                                                                                                   \
		for (size_t i = 0; i < g_manager->count; i++) {                                            \
			const ext_slot_t *s = &g_manager->slots[i];                                            \
                                                                                                   \
			if (s->has_hooks && s->hooks.field != NULL &&                                          \
			    s->hooks.field(s->hooks.ctx, ev) == RR_EXT_REJECT) {                               \
				return RR_EXT_REJECT;                                                              \
			}                                                                                      \
		}                                                                                          \
                                                                                                   \
		return RR_EXT_CONTINUE;                                                                    \
	}

/* An after hook: every extension sees it. */
#define RR_DEFINE_AFTER(fn_name, type, field)                                                      \
	void fn_name(const type *ev, int result)                                                       \
	{                                                                                              \
		if (!g_active) {                                                                           \
			return;                                                                                \
		}                                                                                          \
                                                                                                   \
		uint64_t end_us = now_us();                                                                \
                                                                                                   \
		for (size_t i = 0; i < g_manager->count; i++) {                                            \
			const ext_slot_t *s = &g_manager->slots[i];                                            \
                                                                                                   \
			if (s->has_hooks && s->hooks.field != NULL) {                                          \
				s->hooks.field(s->hooks.ctx, ev, result, end_us);                                  \
			}                                                                                      \
		}                                                                                          \
	}

RR_DEFINE_BEFORE(rr_hooks_before_publish, rr_ext_publish_event_t, before_publish)
RR_DEFINE_AFTER(rr_hooks_after_publish, rr_ext_publish_event_t, after_publish)
RR_DEFINE_BEFORE(rr_hooks_before_commit, rr_ext_commit_event_t, before_commit)
RR_DEFINE_AFTER(rr_hooks_after_commit, rr_ext_commit_event_t, after_commit)

RR_DEFINE_AFTER(rr_hooks_after_flush, rr_ext_flush_event_t, after_flush)
RR_DEFINE_AFTER(rr_hooks_after_apply, rr_ext_apply_event_t, after_apply)
RR_DEFINE_AFTER(rr_hooks_after_checkpoint, rr_ext_checkpoint_event_t, after_checkpoint)
RR_DEFINE_AFTER(rr_hooks_after_compact, rr_ext_compact_event_t, after_compact)
RR_DEFINE_AFTER(rr_hooks_after_roll, rr_ext_roll_event_t, after_roll)
RR_DEFINE_AFTER(rr_hooks_after_detach, rr_ext_detach_event_t, after_detach)
RR_DEFINE_AFTER(rr_hooks_after_drop, rr_ext_drop_event_t, after_drop)
RR_DEFINE_AFTER(rr_hooks_after_alter, rr_ext_alter_event_t, after_alter)

uint64_t rr_hooks_now_us(void)
{
	return now_us();
}

void rr_hooks_on_txn_begin(rr_ext_txn_event_t *ev)
{
	if (!g_active) {
		return;
	}

	ev->size = (uint32_t) sizeof(*ev);
	ev->start_us = now_us();

	for (size_t i = 0; i < g_manager->count; i++) {
		const ext_slot_t *s = &g_manager->slots[i];

		if (s->has_hooks && s->hooks.on_txn_begin != NULL) {
			s->hooks.on_txn_begin(s->hooks.ctx, ev);
		}
	}
}

void rr_hooks_on_txn_abort(rr_ext_txn_event_t *ev)
{
	if (!g_active) {
		return;
	}

	ev->size = (uint32_t) sizeof(*ev);
	ev->end_us = now_us();

	for (size_t i = 0; i < g_manager->count; i++) {
		const ext_slot_t *s = &g_manager->slots[i];

		if (s->has_hooks && s->hooks.on_txn_abort != NULL) {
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
