/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/server/server.h"
#include "ratchet/storage/extblob.h"
#include "server_state_internal.h"

rr_status_t rr_server_topic_kek(const struct rr_server *srv, bool encrypted, const uint8_t **kek)
{
	*kek = encrypted ? srv->kek : NULL;
	return encrypted && !srv->has_kek ? RR_ERR_INVALID : RR_OK;
}

rr_status_t rr_server_ext_blob_write(void *ctx, uint32_t topic_id, bool encrypted,
                                     const char *ext_name, const uint8_t *blob, size_t len)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;
	const uint8_t *kek = NULL;
	rr_status_t st = rr_server_topic_kek(srv, encrypted, &kek);

	return st != RR_OK ? st : rr_extblob_write(g->files_dir, topic_id, ext_name, kek, blob, len);
}

rr_status_t rr_server_cluster_blob_write(void *ctx, uint32_t topic_id, bool encrypted,
                                         const char *ext_name, const uint8_t *blob, size_t len)
{
	struct rr_server *srv = ctx;
	const uint8_t *kek = NULL;
	rr_status_t st = rr_server_topic_kek(srv, encrypted, &kek);

	return st != RR_OK
	           ? st
			   : rr_extblob_write(srv->cluster.files_dir, topic_id, ext_name, kek, blob, len);
}

rr_status_t rr_server_cluster_blob_remove(void *ctx, uint32_t topic_id, const char *ext_name)
{
	struct rr_server *srv = ctx;

	return rr_extblob_remove(srv->cluster.files_dir, topic_id, ext_name);
}

rr_status_t rr_server_ext_blob_remove(void *ctx, uint32_t topic_id, const char *ext_name)
{
	rr_server_group_t *g = ctx;

	return rr_extblob_remove(g->files_dir, topic_id, ext_name);
}

rr_status_t rr_server_ext_blob_read(void *ctx, uint32_t topic_id, bool encrypted,
                                    const char *ext_name, uint8_t **blob, size_t *len)
{
	rr_server_group_t *g = ctx;
	struct rr_server *srv = g->srv;
	const uint8_t *kek = NULL;
	rr_status_t st = rr_server_topic_kek(srv, encrypted, &kek);

	return st != RR_OK ? st : rr_extblob_read(g->files_dir, topic_id, ext_name, kek, blob, len);
}
