#include "abi/hooks.h"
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
