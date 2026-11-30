#include <stdint.h>

#include "ratchet/abi/rr_ext.h"

typedef struct {
	const rr_ext_host_t *host;
} rr_protobuf_ctx_t;

RR_EXT_EXPORT const char *rr_ext_name(void)
{
	return "rr_protobuf";
}

RR_EXT_EXPORT uint32_t rr_ext_abi_version(void)
{
	return RR_EXT_ABI_VERSION;
}

RR_EXT_EXPORT int rr_ext_init(const rr_ext_host_t *host, void **ctx)
{
	rr_protobuf_ctx_t *self = host->alloc(host->host_ctx, sizeof(*self));

	if (self == NULL) {
		return -1;
	}

	self->host = host;
	RR_EXT_INFO(self->host, "rr_protobuf successfully loaded");

	*ctx = self;
	return 0;
}

RR_EXT_EXPORT void rr_ext_shutdown(void *ctx)
{
	rr_protobuf_ctx_t *self = ctx;

	RR_EXT_INFO(self->host, "rr_protobuf successfully unloaded");
	self->host->release(self->host->host_ctx, self);
}
