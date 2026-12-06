/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ext_manager_internal.h"
#include "ratchet/config/config_value.h"
#include "ratchet/core/log.h"

#define TEXT_LIMIT 255u

static bool key_valid(const char *key)
{
	size_t len = key != NULL ? strnlen(key, RR_EXT_KEY_BYTES) : 0;

	if (len == 0 || len >= RR_EXT_KEY_BYTES) {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		bool ok =
		    (key[i] >= 'a' && key[i] <= 'z') || (key[i] >= '0' && key[i] <= '9') || key[i] == '_';

		if (!ok) {
			return false;
		}
	}

	return true;
}

static ext_setting_t *find(ext_slot_t *s, const char *key)
{
	for (size_t i = 0; key != NULL && i < s->setting_count; i++) {
		if (strcmp(s->settings[i].key, key) == 0) {
			return &s->settings[i];
		}
	}

	return NULL;
}

/* The index of word in a comma list, or -1. */
static int enum_index(const char *choices, const char *word)
{
	size_t wlen = strlen(word);
	int index = 0;

	while (choices != NULL && *choices != '\0') {
		const char *comma = strchr(choices, ',');
		size_t len = comma != NULL ? (size_t) (comma - choices) : strlen(choices);

		if (len == wlen && memcmp(choices, word, len) == 0) {
			return index;
		}

		index++;
		choices += len + (comma != NULL ? 1 : 0);
	}

	return -1;
}

static bool parse_number(const rr_ext_setting_def_t *d, const char *text, uint64_t *out)
{
	rr_status_t st = RR_ERR_INVALID;
	uint64_t cap = d->type == RR_EXT_SETTING_U32 ? 0xFFFFFFFFull : UINT64_MAX;

	if (d->type == RR_EXT_SETTING_U32 || d->type == RR_EXT_SETTING_U64) {
		st = rr_config_parse_u64(text, out);
	} else if (d->type == RR_EXT_SETTING_SIZE) {
		st = rr_config_parse_size(text, out);
	} else if (d->type == RR_EXT_SETTING_DURATION) {
		st = rr_config_parse_duration_ms(text, out);
	}

	uint64_t max = d->max != 0 && d->max < cap ? d->max : cap;

	return st == RR_OK && *out >= d->min && *out <= max;
}

static bool parse_path(const char *base, const char *text, char *out)
{
	if (text[0] == '/') {
		return snprintf(out, RR_EXT_TEXT_BYTES, "%s", text) < (int) RR_EXT_TEXT_BYTES;
	}

	return base != NULL && base[0] != '\0' &&
	       snprintf(out, RR_EXT_TEXT_BYTES, "%s/%s", base, text) < (int) RR_EXT_TEXT_BYTES;
}

/* Parse text into the setting. False when it is not valid for the definition. */
static bool parse_value(const char *base, const rr_ext_setting_def_t *d, const char *text,
                        ext_value_t *out)
{
	bool b = false;
	size_t max = d->max != 0 && d->max < TEXT_LIMIT ? (size_t) d->max : TEXT_LIMIT;

	switch (d->type) {
		case RR_EXT_SETTING_U32:
		case RR_EXT_SETTING_U64:
		case RR_EXT_SETTING_SIZE:
		case RR_EXT_SETTING_DURATION:
			return parse_number(d, text, &out->num);
		case RR_EXT_SETTING_BOOL:
			if (rr_config_parse_bool(text, &b) != RR_OK) {
				return false;
			}

			out->num = b ? 1u : 0u;
			return true;
		case RR_EXT_SETTING_STRING:
			return strlen(text) <= max && snprintf(out->text, sizeof(out->text), "%s", text) > 0;
		case RR_EXT_SETTING_PATH:
			return strlen(text) <= max && text[0] != '\0' && parse_path(base, text, out->text);
		case RR_EXT_SETTING_ENUM: {
			int idx = enum_index(d->choices, text);

			out->num = idx < 0 ? 0u : (uint64_t) idx;
			return idx >= 0 && snprintf(out->text, sizeof(out->text), "%s", text) > 0;
		}
		default:
			return false;
	}
}

static const char *base_dir_of(const ext_slot_t *s)
{
	return s->owner->config != NULL ? s->owner->config->base_dir : NULL;
}

static const rr_ext_item_t *find_item(const ext_slot_t *s, const char *key, size_t *index)
{
	for (size_t i = 0; s->section != NULL && i < s->section->count; i++) {
		if (strcmp(s->section->items[i].key, key) == 0) {
			*index = i;
			return &s->section->items[i];
		}
	}

	return NULL;
}

static bool def_valid(const rr_ext_setting_def_t *d)
{
	return d != NULL && d->size >= sizeof(*d) && key_valid(d->key) &&
	       d->type >= RR_EXT_SETTING_U32 && d->type <= RR_EXT_SETTING_PATH &&
	       ((d->flags & (RR_EXT_SETTING_DISK | RR_EXT_SETTING_DISK_GLOBAL)) == 0 ||
	        d->type == RR_EXT_SETTING_SIZE) &&
	       ((d->flags & RR_EXT_SETTING_LIVE) == 0 ||
	        (d->flags & (RR_EXT_SETTING_DISK | RR_EXT_SETTING_DISK_GLOBAL)) == 0) &&
	       (d->type != RR_EXT_SETTING_ENUM || (d->choices != NULL && d->choices[0] != '\0')) &&
	       (d->choices == NULL || strlen(d->choices) < RR_EXT_CHOICES_BYTES);
}

bool rr_ext_setting_check(const rr_ext_setting_def_t *def, const char *value, const char *base_dir)
{
	ext_value_t scratch;

	memset(&scratch, 0, sizeof(scratch));

	return def_valid(def) && value != NULL && parse_value(base_dir, def, value, &scratch);
}

int rr_ext_setting_register(void *host_ctx, const rr_ext_setting_def_t *def)
{
	ext_slot_t *s = host_ctx;
	size_t at = 0;

	if (!s->owner->registering || !def_valid(def) || find(s, def->key) != NULL ||
	    s->setting_count == RR_EXT_SETTINGS_MAX) {
		s->settings_failed = true;
		RR_LOG_ERROR("extension %s declares a bad or repeated setting", s->name);
		return -1;
	}

	const rr_ext_item_t *item = find_item(s, def->key, &at);
	const char *text = item != NULL ? item->value : def->default_value;
	ext_setting_t *out = &s->settings[s->setting_count];
	bool secret = (def->flags & RR_EXT_SETTING_SECRET) != 0;

	memset(out, 0, sizeof(*out));

	if (text == NULL) {
		s->settings_failed = true;
		RR_LOG_ERROR("extension %s needs the setting %s in [ext.%s]", s->name, def->key, s->name);
		return -1;
	}

	ext_value_t v;

	memset(&v, 0, sizeof(v));

	if (!parse_value(base_dir_of(s), def, text, &v)) {
		s->settings_failed = true;
		RR_LOG_ERROR("extension %s: invalid value (line %u, [ext.%s] %s = %s)", s->name,
		             item != NULL ? item->line : 0u, s->name, def->key, secret ? "<hidden>" : text);
		return -1;
	}

	snprintf(out->key, sizeof(out->key), "%s", def->key);
	atomic_store(&out->num, v.num);
	memcpy(out->text[0], v.text, sizeof(v.text));
	snprintf(out->choices, sizeof(out->choices), "%s", def->choices != NULL ? def->choices : "");
	out->type = def->type;
	out->flags = def->flags;
	out->min = def->min;
	out->max = def->max;
	s->setting_count++;

	if (item != NULL) {
		s->item_used[at] = true;
	}

	return 0;
}

int rr_ext_setting_register_table(void *host_ctx, const rr_ext_setting_def_t *defs, size_t count)
{
	ext_slot_t *s = host_ctx;

	if (defs == NULL || count == 0) {
		s->settings_failed = true;
		RR_LOG_ERROR("extension %s passes an empty settings table", s->name);
		return -1;
	}

	for (size_t i = 0; i < count; i++) {
		if (rr_ext_setting_register(host_ctx, &defs[i]) != 0) {
			return -1;
		}
	}

	return 0;
}

int rr_ext_setting_get_u64(void *host_ctx, const char *key, uint64_t *out)
{
	const ext_setting_t *t = find(host_ctx, key);

	if (t == NULL || out == NULL || t->type == RR_EXT_SETTING_STRING ||
	    t->type == RR_EXT_SETTING_PATH) {
		return -1;
	}

	*out = t->num;
	return 0;
}

int rr_ext_setting_get_string(void *host_ctx, const char *key, const char **out)
{
	const ext_setting_t *t = find(host_ctx, key);

	if (t == NULL || out == NULL ||
	    (t->type != RR_EXT_SETTING_STRING && t->type != RR_EXT_SETTING_PATH &&
	     t->type != RR_EXT_SETTING_ENUM)) {
		return -1;
	}

	*out = t->text[atomic_load_explicit(&t->cur, memory_order_acquire)];
	return 0;
}

rr_ext_setting_change_t rr_ext_setting_change(const rr_ext_manager_t *m, const char *ext,
                                              const char *key, const char *value,
                                              const char *base_dir)
{
	for (size_t i = 0; m != NULL && ext != NULL && key != NULL && value != NULL && i < m->count;
	     i++) {
		const ext_slot_t *s = &m->slots[i];

		if (strcmp(s->name, ext) != 0) {
			continue;
		}

		for (size_t j = 0; j < s->setting_count; j++) {
			const ext_setting_t *t = &s->settings[j];
			ext_value_t scratch;

			if (strcmp(t->key, key) != 0) {
				continue;
			}

			if ((t->flags & RR_EXT_SETTING_LIVE) == 0) {
				return RR_EXT_SETTING_CHANGE_RESTART;
			}

			rr_ext_setting_def_t d = {sizeof(d), t->type, t->flags, t->key,
			                          NULL,      t->min,  t->max,   t->choices};

			memset(&scratch, 0, sizeof(scratch));

			return parse_value(base_dir, &d, value, &scratch) ? RR_EXT_SETTING_CHANGE_LIVE
			                                                  : RR_EXT_SETTING_CHANGE_INVALID;
		}

		return RR_EXT_SETTING_CHANGE_UNKNOWN;
	}

	return RR_EXT_SETTING_CHANGE_NO_EXT;
}

static ext_setting_t *find_live(ext_slot_t *s, const char *key)
{
	ext_setting_t *t = find(s, key);

	return t != NULL && (t->flags & RR_EXT_SETTING_LIVE) != 0 ? t : NULL;
}

rr_status_t rr_ext_settings_apply(rr_ext_manager_t *m, const char *ext,
                                  const rr_ext_setting_change_item_t *items, size_t count,
                                  const char *base_dir)
{
	ext_slot_t *s = NULL;
	ext_setting_t *t[RR_EXT_SETTINGS_MAX];
	ext_value_t v[RR_EXT_SETTINGS_MAX];
	uint64_t old_num[RR_EXT_SETTINGS_MAX];
	unsigned old_cur[RR_EXT_SETTINGS_MAX];

	for (size_t i = 0; m != NULL && ext != NULL && i < m->count; i++) {
		if (strcmp(m->slots[i].name, ext) == 0) {
			s = &m->slots[i];
		}
	}

	if (s == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	if (items == NULL || count == 0 || count > RR_EXT_SETTINGS_MAX) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < count; i++) {
		t[i] = items[i].key != NULL ? find_live(s, items[i].key) : NULL;

		if (t[i] == NULL || items[i].new_value == NULL) {
			return RR_ERR_INVALID;
		}

		rr_ext_setting_def_t d = {sizeof(d), t[i]->type, t[i]->flags, t[i]->key,
		                          NULL,      t[i]->min,  t[i]->max,   t[i]->choices};

		memset(&v[i], 0, sizeof(v[i]));

		if (!parse_value(base_dir, &d, items[i].new_value, &v[i])) {
			return RR_ERR_INVALID;
		}
	}

	for (size_t i = 0; i < count; i++) {
		old_num[i] = atomic_load(&t[i]->num);
		old_cur[i] = atomic_load(&t[i]->cur);
		memcpy(t[i]->text[old_cur[i] ^ 1u], v[i].text, sizeof(v[i].text));
		atomic_store(&t[i]->num, v[i].num);
		atomic_store_explicit(&t[i]->cur, old_cur[i] ^ 1u, memory_order_release);
	}

	if (!s->has_hooks || s->hooks.on_settings_changed == NULL) {
		return RR_OK;
	}

	rr_ext_settings_change_event_t ev = {(uint32_t) sizeof(ev), (uint32_t) count, items, s->name,
	                                     rr_hooks_now_us()};
	int code = s->hooks.on_settings_changed(s->hooks.ctx, &ev);

	if (code == 0) {
		return RR_OK;
	}

	for (size_t i = 0; i < count; i++) {
		atomic_store(&t[i]->num, old_num[i]);
		atomic_store_explicit(&t[i]->cur, old_cur[i], memory_order_release);
	}

	RR_LOG_ERROR("extension %s refused new settings, the old values are back (code = %d)", s->name,
	             code);
	return RR_ERR_DENIED;
}

bool rr_ext_settings_all_used(const ext_slot_t *s)
{
	bool all = true;

	for (size_t i = 0; s->section != NULL && i < s->section->count; i++) {
		if (i >= RR_EXT_SETTINGS_MAX || !s->item_used[i]) {
			RR_LOG_ERROR("extension %s has no setting %s (line %u, [ext.%s])", s->name,
			             s->section->items[i].key, s->section->items[i].line, s->name);
			all = false;
		}
	}

	return all;
}
