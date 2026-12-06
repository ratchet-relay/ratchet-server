/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdint.h>
#include <stdio.h>

#include "ratchet/abi/rr_ext.h"
#include "ratchet/abi/rr_ext_hooks.h"
#include "rr_protobuf_ops.h"
#include "rr_protobuf_topics.h"
#include "rr_protobuf_validate.h"
#include "rr_protobuf_verdict.h"

typedef struct {
	const rr_ext_host_t *host;
	rr_pb_topics_t *topics;
} rr_protobuf_ctx_t;

RR_EXT_EXPORT const char *rr_ext_name(void)
{
	return "rr_protobuf";
}

RR_EXT_EXPORT uint32_t rr_ext_abi_version(void)
{
	return RR_EXT_ABI_VERSION;
}

static int topic_ext_changed(void *ext_ctx, const rr_ext_topic_change_event_t *ev)
{
	rr_protobuf_ctx_t *self = ext_ctx;

	return rr_pb_topics_changed(self->topics, ev);
}

static int reject(rr_ext_verdict_t *verdict, rr_pb_vcode_t code, const char *text)
{
	size_t n = 0;

	verdict->code = (uint32_t) code;

	for (; text[n] != '\0' && n + 1u < sizeof(verdict->text); n++) {
		verdict->text[n] = text[n];
	}

	verdict->text[n] = '\0';
	return RR_EXT_REJECT;
}

static int validate_publish(void *ext_ctx, const rr_ext_validate_event_t *ev,
                            rr_ext_verdict_t *verdict)
{
	rr_protobuf_ctx_t *self = ext_ctx;
	rr_ext_version_t *pin = NULL;
	const rr_pb_state_t *state = rr_pb_topics_pin(self->topics, ev->topic, &pin);
	int result = RR_EXT_CONTINUE;

	if (state == NULL) {
		result = reject(verdict, RR_PB_V_NO_VERSION, "the schema of the topic is not loaded");
	} else if (state->set.table == NULL) {
		result = reject(verdict, RR_PB_V_NO_VERSION, "no schema version is registered");
	} else {
		static const uint8_t none[1] = {0};
		rr_pb_verdict_t v;
		rr_pb_vcode_t code = rr_pb_validate(state->set.table, ev->value != NULL ? ev->value : none,
		                                    ev->value_bytes, &v);

		if (code == RR_PB_V_OK) {
			verdict->payload_tag = state->set.versions[v.version];
		} else {
			verdict->code = (uint32_t) code;
			rr_pb_verdict_text(&v, verdict->text, sizeof(verdict->text));
			result = RR_EXT_REJECT;
		}
	}

	rr_pb_topics_unpin(self->topics, pin);
	return result;
}

static int backend_code(int rc)
{
	switch (rc) {
		case 0:
			return 0;
		case RR_EXT_PROPOSE_NOT_LEADER:
			return RR_PB_BE_NOT_LEADER;
		case RR_EXT_PROPOSE_CONFLICT:
			return RR_PB_BE_CONFLICT;
		case RR_EXT_PROPOSE_BUSY:
			return RR_PB_BE_BUSY;
		case RR_EXT_PROPOSE_TOO_BIG:
			return RR_PB_BE_TOO_BIG;
		default:
			return RR_PB_BE_OTHER;
	}
}

static int backend_blob_get(void *ctx, void **blob, size_t *len, uint32_t *version)
{
	const rr_protobuf_ctx_t *self = ctx;

	return backend_code(self->host->blob_get(self->host->host_ctx, blob, len, version));
}

static int backend_propose(void *ctx, uint32_t expected_version, const void *blob, size_t len,
                           uint32_t *new_version)
{
	const rr_protobuf_ctx_t *self = ctx;

	return backend_code(
	    self->host->propose_blob(self->host->host_ctx, expected_version, blob, len, new_version));
}

static void backend_release(void *ctx, void *p)
{
	const rr_protobuf_ctx_t *self = ctx;

	self->host->release(self->host->host_ctx, p);
}

typedef int (*op_fn)(const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch, const uint8_t *body,
                     size_t len, rr_pb_reply_t *reply);

/* One group per call holds everything the op builds. */
static int run_op(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out, op_fn fn)
{
	rr_protobuf_ctx_t *self = ctx;
	rr_ext_group_t *group = self->host->group_create(self->host->host_ctx);
	rr_pb_group_alloc_t ga = {self->host, group};
	rr_pb_alloc_t scratch = {&ga, rr_pb_group_alloc};
	rr_pb_backend_t be = {self, backend_blob_get, backend_propose, backend_release};
	rr_pb_reply_t reply = {out->data, out->cap, 0, out->text, sizeof(out->text)};

	if (group == NULL) {
		snprintf(out->text, sizeof(out->text), "out of memory");
		return RR_PB_OP_INTERNAL;
	}

	int rc = fn(&be, &scratch, in->body, in->body_len, &reply);

	out->len = reply.len;
	self->host->group_destroy(self->host->host_ctx, group);
	return rc;
}

static int cmd_register(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	return run_op(ctx, in, out, rr_pb_op_register);
}

static int cmd_deprecate(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	return run_op(ctx, in, out, rr_pb_op_deprecate);
}

static int cmd_retire(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	return run_op(ctx, in, out, rr_pb_op_retire);
}

static int cmd_purge(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	return run_op(ctx, in, out, rr_pb_op_purge);
}

static int cmd_show(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	return run_op(ctx, in, out, rr_pb_op_show);
}

static int cmd_list(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out)
{
	return run_op(ctx, in, out, rr_pb_op_list);
}

static int register_commands(const rr_ext_host_t *host)
{
	static const struct {
		const char *op;
		uint32_t action;
		rr_ext_command_fn fn;
	} ops[] = {{"register", RR_EXT_ACTION_ADMIN, cmd_register},
	           {"deprecate", RR_EXT_ACTION_ADMIN, cmd_deprecate},
	           {"retire", RR_EXT_ACTION_ADMIN, cmd_retire},
	           {"purge", RR_EXT_ACTION_ADMIN, cmd_purge},
	           {"show", RR_EXT_ACTION_CONSUME, cmd_show},
	           {"list", RR_EXT_ACTION_CONSUME, cmd_list}};

	for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
		rr_ext_command_def_t def = {sizeof(def), ops[i].op, RR_EXT_CMD_TOPIC, ops[i].action,
		                            ops[i].fn};

		if (host->register_command(host->host_ctx, &def) != 0) {
			return -1;
		}
	}

	return 0;
}

static void topic_dropped(void *ext_ctx, const rr_ext_drop_event_t *ev, int result, uint64_t end_us)
{
	rr_protobuf_ctx_t *self = ext_ctx;

	(void) result;
	(void) end_us;
	rr_pb_topics_dropped(self->topics, ev->topic_id);
}

RR_EXT_EXPORT int rr_ext_init(const rr_ext_host_t *host, void **ctx)
{
	rr_protobuf_ctx_t *self = host->alloc(host->host_ctx, sizeof(*self));

	if (self == NULL) {
		return -1;
	}

	self->host = host;
	self->topics = rr_pb_topics_new(host);

	if (self->topics == NULL) {
		host->release(host->host_ctx, self);
		return -1;
	}

	rr_ext_hooks_t hooks = {0};

	hooks.size = sizeof(hooks);
	hooks.ctx = self;
	hooks.flags = RR_EXT_HOOKS_TOPIC_SCOPED;
	hooks.on_topic_ext_changed = topic_ext_changed;
	hooks.validate_publish = validate_publish;
	hooks.after_drop = topic_dropped;

	if (host->register_hooks(host->host_ctx, &hooks) != 0 || register_commands(host) != 0) {
		rr_pb_topics_free(self->topics);
		host->release(host->host_ctx, self);
		return -1;
	}

	RR_EXT_INFO(self->host, "rr_protobuf successfully loaded");

	*ctx = self;
	return 0;
}

RR_EXT_EXPORT void rr_ext_shutdown(void *ctx)
{
	rr_protobuf_ctx_t *self = ctx;

	RR_EXT_INFO(self->host, "rr_protobuf successfully unloaded");
	rr_pb_topics_free(self->topics);
	self->host->release(self->host->host_ctx, self);
}
