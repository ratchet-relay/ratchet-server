/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_EXT_MANAGER_INTERNAL_H
#define RR_EXT_MANAGER_INTERNAL_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>

#include "ratchet/abi/ext.h"
#include "ratchet/abi/hooks.h"
#include "ratchet/abi/rr_ext.h"
#include "ratchet/abi/rr_ext_hooks.h"
#include "ratchet/platform/dl.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/region.h"

#define RR_EXT_NAME_MAX 64
#define RR_EXT_SINKS_MAX 4u

struct rr_ext_manager;

#define RR_EXT_KEY_BYTES 48u   /* a setting key with its terminating zero */
#define RR_EXT_TEXT_BYTES 512u /* a string, path or enum value with its terminating zero */
#define RR_EXT_CHOICES_BYTES 128u

/* A parsed value. */
typedef struct ext_value {
	uint64_t num;
	char text[RR_EXT_TEXT_BYTES];
} ext_value_t;

/*
 * The reload thread is the only writer after load. It writes the text into the buffer that cur does
 * not name and then flips cur, so a reader sees a whole value. A pointer from get_string stays
 * valid until the second change of that setting.
 */
typedef struct ext_setting {
	char key[RR_EXT_KEY_BYTES];
	uint32_t type;
	uint32_t flags;
	_Atomic uint64_t num;
	char text[2][RR_EXT_TEXT_BYTES];
	atomic_uint cur;
	uint64_t min;
	uint64_t max;
	char choices[RR_EXT_CHOICES_BYTES];
} ext_setting_t;

#define RR_EXT_PATH_MAX 1024u

/* The most replicated files that one extension pins at the same time. */
#define RR_EXT_GCACHE_MAX RR_EXT_GFILE_PINS_MAX

#define RR_EXT_CHUNK_BYTES (64u * 1024u)
#define RR_EXT_REGION_MIN (1024u * 1024u)
#define RR_EXT_POOL_DEFAULT (64ull << 20)

struct ext_slot;

/* The region of one extension, made at its first group_create. mu guards all but ready. */
typedef struct ext_region {
	struct ext_slot *slot;
	rr_region_t mem;
	uint8_t *used; /* one byte per chunk: 1 when a group holds it */
	size_t chunks;
	size_t live_groups;
	size_t live_chunks;
	uint64_t pool_bytes; /* the size to reserve: the extension pool */
	rr_mutex_t mu;
	bool mu_ready;
	bool failed; /* the reservation failed: do not try again */
	atomic_bool ready;
} ext_region_t;

/* What one extension holds of the pool. Groups count whole chunks, alloc counts size and header. */
typedef struct ext_mem {
	_Atomic uint64_t used;
	_Atomic uint64_t peak;
	_Atomic uint64_t allocs;
	_Atomic uint64_t denied;
} ext_mem_t;

typedef struct ext_slot {
	struct rr_ext_manager *owner;
	char path[RR_EXT_PATH_MAX]; /* the setting that loaded it */
	char name[RR_EXT_NAME_MAX]; /* rr_ext_name, or the file name until it is read */
	rr_dl_t dl;
	rr_ext_host_t host;
	void *ctx;
	void (*shutdown)(void *ctx);
	bool initialized;
	bool has_hooks;
	bool check_failed;    /* the load check refused it: ext_loaded answers 0 */
	rr_ext_hooks_t hooks; /* a copy, with the fields the extension did not set zeroed */

	const rr_ext_section_t *section; /* [ext.<name>] of the file, or NULL */
	bool item_used[RR_EXT_SETTINGS_MAX];
	bool settings_failed;
	size_t setting_count;
	ext_setting_t settings[RR_EXT_SETTINGS_MAX];

	char files_dir[RR_EXT_PATH_MAX]; /* empty when the server has no data directory */
	rr_mutex_t files_mu;             /* one writer at a time, so the quota count is exact */
	bool files_mu_ready;
	bool files_sealed; /* seal below is set and every local file is sealed */
	rr_ext_seal_t seal;

	ext_region_t region;
	ext_mem_t mem;

	rr_mutex_t thr_mu; /* guards the lists below */
	bool thr_mu_ready;
	struct rr_ext_thread *threads[RR_EXT_THREADS_MAX];
	size_t thread_count;
	struct rr_ext_mutex *mutexes; /* live handles, for the leak report */
	struct rr_ext_cond *conds;
	size_t mutex_count;
	size_t cond_count;

	rr_mutex_t gc_mu; /* guards the cache of replicated files below */
	bool gc_mu_ready;
	struct gc_entry {
		char name[RR_EXT_FILE_NAME_MAX + 1u];
		rr_ext_cell_t *cell;
	} gcache[RR_EXT_GCACHE_MAX];
	size_t gcache_count;

	rr_mutex_t cell_mu; /* guards the two lists below and the links of their members */
	bool cell_mu_ready;
	struct rr_ext_cell *cells;
	struct rr_ext_version *versions; /* every live version, pinned or not, for unload */
	size_t cell_count;
	size_t version_count;

	struct ext_command {
		char op[RR_EXT_CMD_OP_MAX + 1u];
		uint32_t scope;
		uint32_t action;
		rr_ext_command_fn fn;
	} commands[RR_EXT_COMMANDS_MAX];
	size_t command_count;
} ext_slot_t;

typedef struct ext_sink {
	rr_ext_log_sink_fn fn;
	void *ctx;
} ext_sink_t;

struct rr_ext_manager {
	ext_slot_t slots[RR_EXT_MAX];
	size_t count;            /* written by the loading thread only */
	atomic_size_t published; /* the slots that hook readers may see: count, after a slot is whole */
	bool late;               /* true after startup: a log sink can no longer be registered */
	uint64_t pool_bytes;     /* size of the region of each extension. 0 until the first load */
	ext_sink_t sinks[RR_EXT_SINKS_MAX];
	size_t sink_count;
	bool registering;                /* true only while rr_ext_init runs */
	const rr_ext_settings_t *config; /* valid only while rr_ext_load runs. May be NULL */
};

/* Smallest hook table the host accepts: the header and the context. */
#define RR_EXT_HOOKS_MIN_SIZE offsetof(rr_ext_hooks_t, before_accept)

/* The hook dispatch of abi/hooks.h reads the slots of this manager. NULL clears it. */
void rr_hooks_set_manager(const struct rr_ext_manager *m);

/* register_setting, get_u64 and get_string of the host table. See abi/rr_ext.h. */
int rr_ext_setting_register(void *host_ctx, const rr_ext_setting_def_t *def);
int rr_ext_setting_register_table(void *host_ctx, const rr_ext_setting_def_t *defs, size_t count);
int rr_ext_setting_get_u64(void *host_ctx, const char *key, uint64_t *out);
int rr_ext_setting_get_string(void *host_ctx, const char *key, const char **out);

/* Log every key of the section that the extension did not declare. False when there was one. */
bool rr_ext_settings_all_used(const ext_slot_t *slot);

/* The manager that the hooks read, or NULL. Slots below its published count are whole. */
const struct rr_ext_manager *rr_hooks_manager(void);

/* Blank the control characters of a verdict text and zero the rest of the buffer. */
void rr_ext_text_clean(char *text, size_t cap);

/* register_command of the host table (ext_command.c). */
int rr_ext_command_register(void *host_ctx, const rr_ext_command_def_t *def);

/* propose_blob of the host table (ext_command.c). */
int rr_ext_propose_blob(void *host_ctx, uint32_t expected_version, const void *blob, size_t len,
                        uint32_t *new_version);

/* blob_get of the host table (ext_command.c). */
int rr_ext_blob_get(void *host_ctx, void **blob, size_t *len, uint32_t *version);

/*
 * Local files (ext_files.c). init needs the name of the slot. seal may be NULL: the files are then
 * plain. destroy may follow a failed init.
 */
bool rr_ext_seal_valid(const rr_ext_seal_t *seal);
void rr_ext_files_init(ext_slot_t *slot, const char *base_dir, const rr_ext_seal_t *seal);
void rr_ext_files_destroy(ext_slot_t *slot);
void rr_ext_files_fill(rr_ext_host_t *host);

/*
 * Per-extension memory counters and their log lines (ext_memory.c). add and sub change the bytes
 * in use: debug picks DEBUG instead of TRACE for the line. add also counts allocs calls and warns
 * when the pool is nearly full. denied counts a refused request and warns, at most once a second.
 * call writes one TRACE line for a call that changes no total.
 */
void rr_ext_mem_add(ext_slot_t *s, uint64_t bytes, uint64_t allocs, bool debug);
void rr_ext_mem_sub(ext_slot_t *s, uint64_t bytes, bool debug);
void rr_ext_mem_denied(ext_slot_t *s, uint64_t size);
void rr_ext_mem_call(const ext_slot_t *s, const char *call, uint64_t size);

/*
 * Allocation groups (ext_group.c). The region is reserved at the first group_create, with the size
 * of the pool. Each commit of chunks is charged to RR_MEM_EXT, and a refused charge fails the
 * allocation. destroy logs the groups that are left, and may follow a failed init.
 */
void rr_ext_region_init(ext_slot_t *slot);
void rr_ext_region_destroy(ext_slot_t *slot);
void rr_ext_group_fill(rr_ext_host_t *host);

/*
 * Thread, mutex and condition handles (ext_thread.c). destroy joins the threads that are left,
 * frees the other handles and logs a WARN for each kind. Call it after rr_ext_shutdown, before the
 * module closes. It is safe after a failed init.
 */
void rr_ext_thread_init(ext_slot_t *slot);
void rr_ext_thread_destroy(ext_slot_t *slot);
void rr_ext_thread_fill(rr_ext_host_t *host);

/* Handles that count in the pool counters (ext_thread.c). take zeroes the memory. */
void *rr_ext_handle_take(ext_slot_t *s, size_t n);
void rr_ext_handle_give(ext_slot_t *s, void *p);

/*
 * Group helpers for cells (ext_group.c). adopt checks that g is a live group of this slot that no
 * cell owns and that [data, data + len) lies in the region, then marks it owned: the extension
 * can no longer allocate in it or destroy it. release_adopted clears the mark. free destroys an
 * owned group.
 */
bool rr_ext_group_adopt(ext_slot_t *s, rr_ext_group_t *g, void *data, size_t len);
void rr_ext_group_unadopt(rr_ext_group_t *g);
void rr_ext_group_free(ext_slot_t *s, rr_ext_group_t *g);

/*
 * Cells (ext_cell.c). destroy frees every cell and version that is left, pinned or not, and logs
 * one WARN for the cells and one for the pinned versions. Call it after rr_ext_shutdown, before
 * rr_ext_region_destroy. It is safe after a failed init.
 */
void rr_ext_cell_init(ext_slot_t *slot);
void rr_ext_cell_destroy(ext_slot_t *slot);
void rr_ext_cell_fill(rr_ext_host_t *host);

/* The name rule of a local or global file (ext_files.c). */
bool rr_ext_file_name_valid(const char *name);

/* True on the thread that runs a command handler of this slot (ext_command.c). */
bool rr_ext_in_handler(const ext_slot_t *slot);

/* True on a thread that this slot made with thread_start (ext_thread.c). */
bool rr_ext_in_worker(const ext_slot_t *slot);

/* Replicated files (ext_gfiles.c). */
void rr_ext_gfiles_fill(rr_ext_host_t *host);

/*
 * Cells that the host fills (ext_cell.c), for the copy of a replicated file. set copies the bytes
 * into a new group of the extension and makes them the current version, with the file version and
 * the flag "the file is not there". get pins the current version (NULL for an empty cell). The
 * group count of the extension pays for the copy.
 */
rr_ext_cell_t *rr_ext_cell_open(ext_slot_t *s);
void rr_ext_cell_close(ext_slot_t *s, rr_ext_cell_t *c);
int rr_ext_cell_set(ext_slot_t *s, rr_ext_cell_t *c, const void *data, size_t len,
                    uint32_t file_version, bool absent);
rr_ext_version_t *rr_ext_cell_get(ext_slot_t *s, rr_ext_cell_t *c, const void **data, size_t *len,
                                  uint32_t *file_version, bool *absent);
void rr_ext_cell_unpin(ext_slot_t *s, rr_ext_version_t *v);

/*
 * The copy of the replicated files that an extension pinned (ext_gcache.c). refresh runs when a
 * file changed on this node: it updates the cached copy of that file, if there is one. destroy
 * frees the cells of the cache: call it before rr_ext_cell_destroy.
 */
void rr_ext_gcache_refresh(ext_slot_t *s, const rr_ext_file_change_event_t *ev);
void rr_ext_gcache_init(ext_slot_t *s);
void rr_ext_gcache_destroy(ext_slot_t *s);
void rr_ext_gcache_fill(rr_ext_host_t *host);

/* The calls that the server gave for replicated files, or NULL (ext_gfiles.c). */
const rr_hooks_file_ops_t *rr_ext_gfile_ops(void);

/* Fill the host table of a slot. */
void rr_ext_host_fill(ext_slot_t *slot);

/* Send every line to stderr and to the sinks of the extensions. Needs sink_count above zero. */
void rr_ext_sink_install(struct rr_ext_manager *m);

#endif
