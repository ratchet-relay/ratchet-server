#include <string.h>

#include "core/log.h"
#include "core/macros.h"
#include "core/mem.h"
#include "ext_manager_internal.h"

static void host_log(void *host_ctx, int level, const char *message)
{
	ext_slot_t *s = host_ctx;

	if (level < RR_EXT_LOG_TRACE || level > RR_EXT_LOG_ERROR || message == NULL) {
		return;
	}

	rr_log_write((rr_log_level_t) level, s->name, 0, "%s", message);
}

static int host_register_log_sink(void *host_ctx, rr_ext_log_sink_fn fn, void *sink_ctx)
{
	ext_slot_t *s = host_ctx;
	struct rr_ext_manager *m = s->owner;

	if (!m->registering || fn == NULL || m->sink_count == RR_EXT_SINKS_MAX) {
		return -1;
	}

	m->sinks[m->sink_count].fn = fn;
	m->sinks[m->sink_count].ctx = sink_ctx;
	m->sink_count++;

	return 0;
}

static int host_register_hooks(void *host_ctx, const rr_ext_hooks_t *hooks)
{
	ext_slot_t *s = host_ctx;

	if (!s->owner->registering || hooks == NULL || s->has_hooks ||
	    hooks->size < RR_EXT_HOOKS_MIN_SIZE) {
		return -1;
	}

	size_t n = hooks->size < sizeof(s->hooks) ? hooks->size : sizeof(s->hooks);

	memset(&s->hooks, 0, sizeof(s->hooks));
	memcpy(&s->hooks, hooks, n);
	s->hooks.size = (uint32_t) sizeof(s->hooks);
	s->has_hooks = true;

	return 0;
}

static void *host_alloc(void *host_ctx, size_t size)
{
	RR_UNUSED(host_ctx);

	return rr_alloc(RR_MEM_EXT, size);
}

static void host_release(void *host_ctx, void *p)
{
	RR_UNUSED(host_ctx);
	rr_free(p);
}

void rr_ext_host_fill(ext_slot_t *slot)
{
	slot->host.size = (uint32_t) sizeof(slot->host);
	slot->host.abi_version = RR_EXT_ABI_VERSION;
	slot->host.host_ctx = slot;
	slot->host.log = host_log;
	slot->host.register_log_sink = host_register_log_sink;
	slot->host.alloc = host_alloc;
	slot->host.release = host_release;
	slot->host.register_hooks = host_register_hooks;
	slot->host.register_setting = rr_ext_setting_register;
	slot->host.get_u64 = rr_ext_setting_get_u64;
	slot->host.get_string = rr_ext_setting_get_string;
}
