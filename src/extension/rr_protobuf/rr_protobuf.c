#include <stdint.h>

#include "ratchet/abi/rr_ext.h"
#include "ratchet/abi/rr_ext_hooks.h"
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

	if (host->register_hooks(host->host_ctx, &hooks) != 0) {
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
