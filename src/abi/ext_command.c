#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

#include "abi/hooks.h"
#include "core/log.h"
#include "ext_manager_internal.h"

static bool op_valid(const char *op)
{
	size_t n = op != NULL ? strnlen(op, RR_EXT_CMD_OP_MAX + 1u) : 0;

	if (n == 0 || n > RR_EXT_CMD_OP_MAX) {
		return false;
	}

	for (size_t i = 0; i < n; i++) {
		char c = op[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
			return false;
		}
	}

	return true;
}

static const struct ext_command *find_op(const ext_slot_t *s, const char *op)
{
	for (size_t i = 0; i < s->command_count; i++) {
		if (strcmp(s->commands[i].op, op) == 0) {
			return &s->commands[i];
		}
	}

	return NULL;
}

int rr_ext_command_register(void *host_ctx, const rr_ext_command_def_t *def)
{
	ext_slot_t *s = host_ctx;

	if (!s->owner->registering || def == NULL || def->size < sizeof(*def) || def->fn == NULL ||
	    !op_valid(def->op) || (def->scope != RR_EXT_CMD_TOPIC && def->scope != RR_EXT_CMD_GLOBAL) ||
	    (def->action != RR_EXT_ACTION_CONSUME && def->action != RR_EXT_ACTION_ADMIN) ||
	    find_op(s, def->op) != NULL || s->command_count == RR_EXT_COMMANDS_MAX) {
		RR_LOG_WARN("extension %s declares a bad or repeated command", s->name);
		return -1;
	}

	struct ext_command *c = &s->commands[s->command_count];

	memset(c, 0, sizeof(*c));
	memcpy(c->op, def->op, strlen(def->op));
	c->scope = def->scope;
	c->action = def->action;
	c->fn = def->fn;
	s->command_count++;
	return 0;
}

static const ext_slot_t *find_slot(const char *ext)
{
	const struct rr_ext_manager *m = rr_hooks_manager();
	size_t n = m != NULL ? atomic_load_explicit(&m->published, memory_order_acquire) : 0;

	for (size_t i = 0; ext != NULL && i < n; i++) {
		if (strcmp(m->slots[i].name, ext) == 0) {
			return &m->slots[i];
		}
	}

	return NULL;
}

rr_status_t rr_hooks_command_find(const char *ext, const char *op, rr_ext_command_info_t *info)
{
	const ext_slot_t *s = find_slot(ext);
	const struct ext_command *c = s != NULL && op != NULL ? find_op(s, op) : NULL;

	if (c == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	info->scope = c->scope;
	info->action = c->action;
	return RR_OK;
}

/* Control characters become blanks, so a text cannot forge a log line or a frame. */
static void clean_text(char *text)
{
	size_t i = 0;

	for (; i + 1u < RR_EXT_VERDICT_TEXT_MAX && text[i] != '\0'; i++) {
		unsigned char c = (unsigned char) text[i];

		text[i] = (char) ((c < 0x20u || c == 0x7Fu) ? 0x20u : c);
	}

	text[i] = '\0';
	memset(text + i, 0, RR_EXT_VERDICT_TEXT_MAX - i);
}

rr_status_t rr_hooks_command_call(const char *ext, const char *op, const char *topic,
                                  const char *principal, const uint8_t *body, size_t body_len,
                                  uint8_t *reply, size_t reply_cap, rr_ext_command_result_t *result)
{
	const ext_slot_t *s = find_slot(ext);
	const struct ext_command *c = s != NULL && op != NULL ? find_op(s, op) : NULL;

	if (c == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	if (topic == NULL || principal == NULL || body_len > RR_EXT_CMD_BODY_MAX ||
	    (body_len != 0 && body == NULL) || reply_cap > RR_EXT_CMD_BODY_MAX ||
	    (reply_cap != 0 && reply == NULL) || (c->scope == RR_EXT_CMD_TOPIC) == (topic[0] == '\0')) {
		return RR_ERR_INVALID;
	}

	rr_ext_command_t in = {.size = (uint32_t) sizeof(in),
	                       .topic = topic,
	                       .principal = principal,
	                       .body = body,
	                       .body_len = body_len};
	rr_ext_reply_t out;

	memset(&out, 0, sizeof(out));
	out.size = (uint32_t) sizeof(out);
	out.data = reply;
	out.cap = reply_cap;

	int code = c->fn(s->ctx, &in, &out);

	memset(result, 0, sizeof(*result));

	if (code < 0 || out.len > reply_cap) {
		return RR_ERR_INVALID;
	}

	result->code = code;

	if (code == 0) {
		result->reply_len = out.len;
	} else {
		memcpy(result->text, out.text, sizeof(result->text));
		clean_text(result->text);
	}

	return RR_OK;
}
