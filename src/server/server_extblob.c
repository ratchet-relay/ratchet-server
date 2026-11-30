#include "ratchet/server/server.h"
#include "ratchet/storage/extblob.h"
#include "server_state_internal.h"

rr_status_t rr_server_ext_blob_write(void *ctx, uint32_t topic_id, const char *ext_name,
                                     const uint8_t *blob, size_t len)
{
	struct rr_server *srv = ctx;

	return rr_extblob_write(srv->cfg.global.datadir, topic_id, ext_name, blob, len);
}

rr_status_t rr_server_ext_blob_remove(void *ctx, uint32_t topic_id, const char *ext_name)
{
	struct rr_server *srv = ctx;

	return rr_extblob_remove(srv->cfg.global.datadir, topic_id, ext_name);
}
