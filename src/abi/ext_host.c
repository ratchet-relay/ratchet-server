/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ext_manager_internal.h"
#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"

/* Control characters become blanks, so a message cannot forge a second log line. */
static void clean_message(char *dst, size_t cap, const char *msg)
{
	size_t i = 0;

	for (; i + 1 < cap && msg[i] != '\0'; i++) {
		unsigned char c = (unsigned char) msg[i];

		dst[i] = (c < 0x20u || c == 0x7Fu) ? ' ' : (char) c;
	}

	dst[i] = '\0';
}

static const char *base_of(const char *path)
{
	const char *slash = strrchr(path, '/');

	return slash != NULL ? slash + 1 : path;
}

static void host_log(void *host_ctx, int level, const char *message)
{
	ext_slot_t *s = host_ctx;
	char text[RR_EXT_LOG_MAX];

	if (level < RR_EXT_LOG_TRACE || level > RR_EXT_LOG_ERROR || message == NULL) {
		return;
	}

	clean_message(text, sizeof(text), message);
	rr_log_write((rr_log_level_t) level, s->name, 0, "%s", text);
}

static int host_log_enabled(void *host_ctx, int level)
{
	RR_UNUSED(host_ctx);

	return level >= RR_EXT_LOG_TRACE && level <= RR_EXT_LOG_ERROR &&
	       rr_log_enabled((rr_log_level_t) level);
}

static void host_log_write(void *host_ctx, int level, const char *file, int line,
                           const char *message)
{
	ext_slot_t *s = host_ctx;
	char tag[96];
	char text[RR_EXT_LOG_MAX];

	if (level < RR_EXT_LOG_TRACE || level > RR_EXT_LOG_ERROR || message == NULL) {
		return;
	}

	clean_message(text, sizeof(text), message);
	snprintf(tag, sizeof(tag), "%s/%s", s->name, file != NULL ? base_of(file) : "");
	rr_log_write_tagged((rr_log_level_t) level, tag, line, "%s", text);
}

static int host_register_log_sink(void *host_ctx, rr_ext_log_sink_fn fn, void *sink_ctx)
{
	ext_slot_t *s = host_ctx;
	struct rr_ext_manager *m = s->owner;

	if (!m->registering || m->late || fn == NULL || m->sink_count == RR_EXT_SINKS_MAX) {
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
	ext_slot_t *s = host_ctx;
	void *p = rr_alloc(RR_MEM_EXT, size);

	if (p == NULL) {
		if (size != 0) {
			rr_ext_mem_denied(s, size);
		}

		return NULL;
	}

	uint64_t bytes = (uint64_t) size + RR_MEM_HEADER_BYTES;

	rr_ext_mem_add(s, bytes, 1, bytes >= RR_EXT_CHUNK_BYTES);
	return p;
}

static void host_release(void *host_ctx, void *p)
{
	ext_slot_t *s = host_ctx;

	if (p == NULL) {
		return;
	}

	uint64_t bytes = (uint64_t) rr_mem_size(p) + RR_MEM_HEADER_BYTES;

	rr_free(p);
	rr_ext_mem_sub(s, bytes, bytes >= RR_EXT_CHUNK_BYTES);
}

static int host_ext_loaded(void *host_ctx, const char *name)
{
	const ext_slot_t *s = host_ctx;
	const struct rr_ext_manager *m = s->owner;

	for (size_t i = 0; name != NULL && i < m->count; i++) {
		if (!m->slots[i].check_failed && strcmp(m->slots[i].name, name) == 0) {
			return 1;
		}
	}

	return 0;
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
	slot->host.register_settings = rr_ext_setting_register_table;
	slot->host.log_enabled = host_log_enabled;
	slot->host.log_write = host_log_write;
	rr_ext_files_fill(&slot->host);
	slot->host.register_command = rr_ext_command_register;
	slot->host.propose_blob = rr_ext_propose_blob;
	slot->host.blob_get = rr_ext_blob_get;
	rr_ext_group_fill(&slot->host);
	rr_ext_thread_fill(&slot->host);
	rr_ext_cell_fill(&slot->host);
	rr_ext_gfiles_fill(&slot->host);
	rr_ext_gcache_fill(&slot->host);
	slot->host.ext_loaded = host_ext_loaded;
}
