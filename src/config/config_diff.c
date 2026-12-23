/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/config/config_diff.h"

#include <stdio.h>
#include <string.h>

#include "config_parse_internal.h"
#include "ratchet/core/log.h"

/*
 * The settings that change at run time. Every other setting needs a restart. A setting that is
 * added to the file is restart-only until it is listed here.
 */
static const struct {
	const char *section;
	const char *name;
} live_keys[] = {
    {"logging", "level"},
    {"logging", "format"},
    {"logging", "file"},
    {"storage", "checkpoint_interval"},
    {"storage", "retention_check_interval"},
    {"storage", "txlog_retain_bytes"},
    {"storage", "segment_writeback_bytes"},
    {"storage", "segment_writeback_interval"},
    {"transactions", "txn_staging_bytes"},
    {"transactions", "prepared_txn_max_age"},
    {"transactions", "decided_txn_retention"},
    {"transactions", "prepared_txn_max_count"},
    {"transactions", "prepared_txn_max_bytes"},
    {"server", "tls_cert"},
    {"server", "tls_key"},
    {"server", "tls_ca"},
    {"server", "peer_tls_ca"},
    {"server", "max_connections"},
    {"server", "reserved_monitor_connections"},
    {"server", "reserved_admin_connections"},
    {"server", "accept_clients"},
    {"server", "client_keepalive_ms"},
    {"server", "handshake_timeout"},
    {"server", "client_max_in_flight"},
    {"transactions", "txn_max_bytes"},
    {"transactions", "txn_max_messages"},
    {"transactions", "txn_timeout_ms"},
    {"consume", "ack_flush_interval"},
    {"consume", "owner_timeout"},
    {"consume", "window_messages"},
    {"consume", "batch_messages"},
    {"consume", "batch_max_messages"},
    {"consume", "batch_bytes"},
    {"consume", "batch_max_bytes"},
    {"security", "admin_principal"},
    {"extensions", "extension"},
    {"topic_defaults", "partitions"},
    {"topic_defaults", "segment_bytes"},
    {"topic_defaults", "retention"},
    {"topic_defaults", "max_message_bytes"},
    {"topic_defaults", "encryption"},
};

rr_config_reload_class_t rr_config_reload_class(const char *section, const char *name)
{
	for (size_t i = 0; i < sizeof(live_keys) / sizeof(live_keys[0]); i++) {
		if (strcmp(live_keys[i].section, section) == 0 && strcmp(live_keys[i].name, name) == 0) {
			return RR_RELOAD_LIVE;
		}
	}

	return RR_RELOAD_RESTART;
}

/* Extension values go to the extension as this text, so it must hold a whole one. */
_Static_assert(RR_EXT_VALUE_MAX <= RR_CONFIG_VALUE_TEXT_MAX, "an [ext.<name>] value fits the text");

/* A text that filled out and lost its tail ends in "...". */
static void mark_cut(char *out, size_t cap)
{
	if (cap > 3) {
		memcpy(out + cap - 4, "...", 4);
	}
}

static void format_tags(const rr_global_config_t *g, char *out, size_t cap)
{
	size_t used = 0;

	out[0] = '\0';

	for (uint32_t i = 0; i < g->tag_count; i++) {
		int n = snprintf(out + used, cap - used, "%s%s", i > 0 ? "," : "", g->tags[i]);

		if (n < 0) {
			break;
		}

		if ((size_t) n >= cap - used) {
			mark_cut(out, cap);
			break;
		}

		used += (size_t) n;
	}
}

static void format_extensions(const rr_global_config_t *g, char *out, size_t cap)
{
	size_t used = 0;

	out[0] = '\0';

	for (uint32_t i = 0; i < g->extension_count; i++) {
		int n = snprintf(out + used, cap - used, "%s%s", i > 0 ? "," : "", g->extensions[i].path);

		if (n < 0) {
			break;
		}

		if ((size_t) n >= cap - used) {
			mark_cut(out, cap);
			break;
		}

		used += (size_t) n;
	}
}

static const char *value_at(const rr_config_key_t *key, const rr_config_t *cfg)
{
	const char *base = key->target == RR_CFG_TARGET_GLOBAL ? (const char *) &cfg->global
	                                                       : (const char *) &cfg->topic_defaults;

	return base + key->offset;
}

static void format_value(const rr_config_key_t *key, const rr_config_t *cfg, char *out, size_t cap)
{
	const uint8_t *src = (const uint8_t *) value_at(key, cfg);
	uint16_t u16;
	uint32_t u32;
	uint64_t u64;
	bool b;
	int iv;

	switch (key->kind) {
		case RR_CFG_STR:
			snprintf(out, cap, "%s", (const char *) src);

			if (strlen((const char *) src) >= cap) {
				mark_cut(out, cap);
			}

			break;
		case RR_CFG_U16:
			memcpy(&u16, src, sizeof(u16));
			snprintf(out, cap, "%u", (unsigned) u16);
			break;
		case RR_CFG_U32:
			memcpy(&u32, src, sizeof(u32));
			snprintf(out, cap, "%u", (unsigned) u32);
			break;
		case RR_CFG_SIZE_U32:
			memcpy(&u32, src, sizeof(u32));
			snprintf(out, cap, "%u bytes", (unsigned) u32);
			break;
		case RR_CFG_U64:
			memcpy(&u64, src, sizeof(u64));
			snprintf(out, cap, "%llu", (unsigned long long) u64);
			break;
		case RR_CFG_SIZE:
			memcpy(&u64, src, sizeof(u64));
			snprintf(out, cap, "%llu bytes", (unsigned long long) u64);
			break;
		case RR_CFG_SIZE_AUTO:
			memcpy(&u64, src, sizeof(u64));

			if (u64 == 0) {
				snprintf(out, cap, "auto");
			} else {
				snprintf(out, cap, "%llu bytes", (unsigned long long) u64);
			}

			break;
		case RR_CFG_DURATION_MS:
			memcpy(&u64, src, sizeof(u64));
			snprintf(out, cap, "%llu ms", (unsigned long long) u64);
			break;
		case RR_CFG_DURATION_OFF:
			memcpy(&u64, src, sizeof(u64));

			if (u64 == RR_CONFIG_DURATION_OFF) {
				snprintf(out, cap, "off");
			} else {
				snprintf(out, cap, "%llu ms", (unsigned long long) u64);
			}

			break;
		case RR_CFG_BOOL:
			memcpy(&b, src, sizeof(b));
			snprintf(out, cap, "%s", b ? "true" : "false");
			break;
		case RR_CFG_LOGLEVEL:
			memcpy(&iv, src, sizeof(iv));
			snprintf(out, cap, "%s", rr_log_level_name((rr_log_level_t) iv));
			break;
		case RR_CFG_LOGFORMAT:
			memcpy(&iv, src, sizeof(iv));
			snprintf(out, cap, "%s", rr_log_format_name((rr_log_format_t) iv));
			break;
		case RR_CFG_ROLE:
			memcpy(&iv, src, sizeof(iv));
			snprintf(out, cap, "%s", rr_server_role_name((rr_server_role_t) iv));
			break;
		case RR_CFG_TAGS:
			format_tags(&cfg->global, out, cap);
			break;
		case RR_CFG_EXTENSION:
			format_extensions(&cfg->global, out, cap);
			break;
	}
}

/* Whether the stored values are the same, for the kinds whose text can be cut. */
static bool raw_equal(const rr_config_key_t *key, const rr_config_t *a, const rr_config_t *b)
{
	const rr_global_config_t *ga = &a->global;
	const rr_global_config_t *gb = &b->global;

	switch (key->kind) {
		case RR_CFG_STR:
			return strcmp(value_at(key, a), value_at(key, b)) == 0;
		case RR_CFG_TAGS:
			if (ga->tag_count != gb->tag_count) {
				return false;
			}

			for (uint32_t i = 0; i < ga->tag_count; i++) {
				if (strcmp(ga->tags[i], gb->tags[i]) != 0) {
					return false;
				}
			}

			return true;
		case RR_CFG_EXTENSION:
			if (ga->extension_count != gb->extension_count) {
				return false;
			}

			for (uint32_t i = 0; i < ga->extension_count; i++) {
				if (strcmp(ga->extensions[i].path, gb->extensions[i].path) != 0) {
					return false;
				}
			}

			return true;
		default:
			return true;
	}
}

/* Add a change when there is room. The caller counts it either way. */
static void put_change(rr_config_change_t *out, size_t max, size_t n, const char *section,
                       const char *name, rr_config_reload_class_t cls, const char *old_value,
                       const char *new_value)
{
	if (n >= max) {
		return;
	}

	snprintf(out[n].section, sizeof(out[n].section), "%s", section);
	snprintf(out[n].name, sizeof(out[n].name), "%s", name);
	out[n].cls = cls;
	snprintf(out[n].old_value, sizeof(out[n].old_value), "%s", old_value);
	snprintf(out[n].new_value, sizeof(out[n].new_value), "%s", new_value);
}

static const rr_ext_item_config_t *find_item(const rr_ext_section_config_t *s, const char *key)
{
	for (uint32_t i = 0; i < s->count; i++) {
		if (strcmp(s->items[i].key, key) == 0) {
			return &s->items[i];
		}
	}

	return NULL;
}

static const rr_ext_section_config_t *find_section(const rr_config_t *cfg, const char *name)
{
	for (uint32_t i = 0; i < cfg->ext_section_count; i++) {
		if (strcmp(cfg->ext_sections[i].name, name) == 0) {
			return &cfg->ext_sections[i];
		}
	}

	return NULL;
}

/* The [ext.<name>] items of a, compared with b. An item only in b is found when b is the first. */
static size_t diff_ext(const rr_config_t *a, const rr_config_t *b, bool a_is_old,
                       rr_config_change_t *out, size_t max, size_t n)
{
	for (uint32_t i = 0; i < a->ext_section_count; i++) {
		const rr_ext_section_config_t *sa = &a->ext_sections[i];
		const rr_ext_section_config_t *sb = find_section(b, sa->name);
		char section[RR_EXT_SECTION_NAME_MAX + 8];

		snprintf(section, sizeof(section), "ext.%s", sa->name);

		for (uint32_t j = 0; j < sa->count; j++) {
			const rr_ext_item_config_t *ib = sb != NULL ? find_item(sb, sa->items[j].key) : NULL;
			const char *other = ib != NULL ? ib->value : "";

			if (ib != NULL && strcmp(ib->value, sa->items[j].value) == 0) {
				continue;
			}

			/* An item in both is reported once, from the old side. */
			if (ib != NULL && !a_is_old) {
				continue;
			}

			put_change(out, max, n, section, sa->items[j].key, RR_RELOAD_RESTART,
			           a_is_old ? sa->items[j].value : other,
			           a_is_old ? other : sa->items[j].value);
			n++;
		}
	}

	return n;
}

size_t rr_config_diff(const rr_config_t *old_cfg, const rr_config_t *new_cfg,
                      rr_config_change_t *out, size_t max)
{
	size_t n = 0;

	for (size_t i = 0; i < rr_config_key_count(); i++) {
		const char *section;
		const char *name;
		char a[RR_CONFIG_VALUE_TEXT_MAX];
		char b[RR_CONFIG_VALUE_TEXT_MAX];

		if (!rr_config_key_name(i, &section, &name)) {
			continue;
		}

		const rr_config_key_t *key = rr_config_find_key(section, name);

		format_value(key, old_cfg, a, sizeof(a));
		format_value(key, new_cfg, b, sizeof(b));

		if (strcmp(a, b) != 0 || !raw_equal(key, old_cfg, new_cfg)) {
			put_change(out, max, n, section, name, rr_config_reload_class(section, name), a, b);
			n++;
		}
	}

	n = diff_ext(old_cfg, new_cfg, true, out, max, n);
	n = diff_ext(new_cfg, old_cfg, false, out, max, n);
	return n;
}
