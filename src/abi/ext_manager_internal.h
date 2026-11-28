#ifndef RR_EXT_MANAGER_INTERNAL_H
#define RR_EXT_MANAGER_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>

#include "abi/ext.h"
#include "abi/rr_ext.h"
#include "platform/dl.h"

#define RR_EXT_NAME_MAX 64
#define RR_EXT_SINKS_MAX 4u

struct rr_ext_manager;

typedef struct ext_slot {
	struct rr_ext_manager *owner;
	char name[RR_EXT_NAME_MAX]; /* rr_ext_name, or the file name until it is read */
	rr_dl_t dl;
	rr_ext_host_t host;
	void *ctx;
	void (*shutdown)(void *ctx);
	bool initialized;
	bool has_hooks;
	rr_ext_hooks_t hooks; /* a copy, with the fields the extension did not set zeroed */
} ext_slot_t;

typedef struct ext_sink {
	rr_ext_log_sink_fn fn;
	void *ctx;
} ext_sink_t;

struct rr_ext_manager {
	ext_slot_t slots[RR_EXT_MAX];
	size_t count;
	ext_sink_t sinks[RR_EXT_SINKS_MAX];
	size_t sink_count;
	bool registering; /* true only while rr_ext_init runs */
};

/* Smallest hook table the host accepts: the header and the context. */
#define RR_EXT_HOOKS_MIN_SIZE offsetof(rr_ext_hooks_t, before_accept)

/* The hook dispatch of abi/hooks.h reads the slots of this manager. NULL clears it. */
void rr_hooks_set_manager(const struct rr_ext_manager *m);

/* Fill the host table of a slot. */
void rr_ext_host_fill(ext_slot_t *slot);

/* Send every line to stderr and to the sinks of the extensions. Needs sink_count above zero. */
void rr_ext_sink_install(struct rr_ext_manager *m);

#endif
