/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SERVER_EXTLOAD_INTERNAL_H
#define RR_SERVER_EXTLOAD_INTERNAL_H

#include "ratchet/abi/ext.h"
#include "ratchet/config/config.h"
#include "ratchet/crypto/crypto.h"

struct rr_server;

/* The [ext.<name>] sections of a config as the loader reads them. */
typedef struct rr_extload {
	rr_ext_section_t sections[RR_EXTENSIONS_MAX];
	rr_ext_item_t items[RR_EXTENSIONS_MAX][RR_EXT_ITEMS_MAX];
	rr_ext_settings_t settings;
} rr_extload_t;

/*
 * The KEK and the seal of the local files of extensions. The struct must not move after open: ops
 * points into it. Zero it before open; close is safe on a zeroed struct.
 */
typedef struct rr_extseal {
	uint8_t kek[RR_KEY_BYTES];
	rr_ext_seal_t ops;
} rr_extseal_t;

rr_status_t rr_extseal_open(rr_extseal_t *s, const char *kek_path);
void rr_extseal_close(rr_extseal_t *s);

/*
 * Point x->settings at the sections of cfg. x and cfg must outlive the use of x->settings. seal is
 * NULL when the local files of extensions are plain.
 */
void rr_extload_build(rr_extload_t *x, const rr_config_t *cfg, const rr_ext_seal_t *seal);

/* The seal that a reload gives to the extensions it loads. It must outlive the server. */
void rr_srvext_set_seal(struct rr_server *srv, const rr_ext_seal_t *seal);

/* The results of rr_srvext_reload. */
#define RR_SRVEXT_APPLIED 0
#define RR_SRVEXT_RESTART 1 /* only removals: they need a restart */
#define RR_SRVEXT_FAILED 2  /* an extension could not be loaded: the next reload tries again */

/*
 * Reload the [extensions] list of cand. Raft thread. Loads each extension that is not loaded, logs
 * a WARN for each loaded one that the file no longer lists (it stays), and takes the loaded ones
 * into the running settings. A load that fails logs an ERROR and leaves the setting for the next
 * reload.
 */
int rr_srvext_reload(struct rr_server *srv, const rr_config_t *cand);

/* Raft thread, every tick: tell the hook dispatch whether this node leads. */
void rr_srvext_role_tick(struct rr_server *srv);

#endif
