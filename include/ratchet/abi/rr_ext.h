/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_EXT_API_H
#define RR_EXT_API_H

/*
 * The C API of a Ratchet Relay extension. An extension is a shared object that exports
 * rr_ext_abi_version, rr_ext_init and rr_ext_shutdown. The server loads it at startup from the
 * [extensions] section of rr.conf. This header includes nothing of the server: extension code must
 * not use any other header of the server.
 *
 * An extension that uses only this header and rr_ext_hooks.h may have any license (LICENSING.md).
 *
 * The API is unstable until 1.0. An extension is trusted code: it runs with the privileges of the
 * server and can read payloads. Hooks run on server threads and must not block for long. A hook
 * must never be called back into the server from another thread.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "rr_ext_hooks.h"

#if defined(__GNUC__)
#define RR_EXT_EXPORT __attribute__((visibility("default")))
#else
#define RR_EXT_EXPORT
#endif

#define RR_EXT_ABI_VERSION 1u

/* Levels of a log line, lowest first. */
#define RR_EXT_LOG_TRACE 0
#define RR_EXT_LOG_DEBUG 1
#define RR_EXT_LOG_INFO 2
#define RR_EXT_LOG_WARN 3
#define RR_EXT_LOG_ERROR 4

/*
 * Log sink hook. line is one finished line with its newline, len bytes, not NUL terminated. Any
 * server thread may call it, so it must be thread safe. It must not log, and it must not block.
 * The line never holds payloads or keys. The server also writes every line to stderr.
 */
typedef void (*rr_ext_log_sink_fn)(void *sink_ctx, int level, const char *line, size_t len);

/*
 * Settings. An extension has the section [ext.<name>] in rr.conf. It declares each setting inside
 * rr_ext_init with register_setting, and the server reads and checks the value then, with the same
 * rules as the settings of the server: sizes take KB, MB, GB and TB, durations take ms, s, m, h and
 * d, a bool is true or false. A bad value, an unknown key in the section, a missing setting with no
 * default, or a section with no loaded extension stops startup, and the log line names the line.
 */
#define RR_EXT_SETTING_U32 1      /* number from min to max, at most 4294967295 */
#define RR_EXT_SETTING_U64 2      /* number from min to max */
#define RR_EXT_SETTING_BOOL 3     /* true or false, read as 1 or 0 */
#define RR_EXT_SETTING_SIZE 4     /* bytes from min to max, read in bytes */
#define RR_EXT_SETTING_DURATION 5 /* milliseconds from min to max, read in milliseconds */
#define RR_EXT_SETTING_STRING 6   /* text of at most max bytes (max 255) */
#define RR_EXT_SETTING_ENUM 7     /* one word of choices, read as its index or as text */
#define RR_EXT_SETTING_PATH 8     /* like a string. A relative path starts at the data directory. */

/* The server never writes the value of this setting to a log line. */
#define RR_EXT_SETTING_SECRET 1u

/*
 * Role of a SIZE setting: its value counts toward the quota of the local files of the extension
 * (the file_* calls of the host). The quota is the sum of these settings. With none, the extension
 * cannot write local files.
 */
#define RR_EXT_SETTING_DISK 2u

/*
 * Role of a SIZE setting: its value counts toward the quota of the replicated (global) files of the
 * extension (the file_*_global calls of the host). The quota is the sum of these settings. With
 * none, the extension cannot write global files. A node with a smaller quota than the leader does
 * not diverge: only the leader checks the quota, before it proposes a write.
 */
#define RR_EXT_SETTING_DISK_GLOBAL 4u

/*
 * The value may change on a reload (SIGHUP). Without this flag a change needs a restart. It cannot
 * be set together with RR_EXT_SETTING_DISK or RR_EXT_SETTING_DISK_GLOBAL: a quota is fixed at load.
 */
#define RR_EXT_SETTING_LIVE 8u

#define RR_EXT_SETTINGS_MAX 32u

typedef struct rr_ext_setting_def {
	uint32_t size;             /* bytes in this struct */
	uint32_t type;             /* RR_EXT_SETTING_* */
	uint32_t flags;            /* RR_EXT_SETTING_SECRET, or 0 */
	const char *key;           /* 1 to 47 characters of a-z, 0-9 and _ */
	const char *default_value; /* text as in the file. NULL means the setting is required */
	uint64_t min;              /* numbers only */
	uint64_t max;        /* numbers: the largest value, 0 for no limit. Text: the longest text */
	const char *choices; /* enum: words split by commas, such as "off,fast,full" */
} rr_ext_setting_def_t;

/*
 * One line of a settings table. A NULL default makes the setting required. Numbers take min and
 * max, text takes the longest length in max. Declare the table static const and pass it to
 * register_settings.
 */
#define RR_EXT_SETTING_ENTRY(type, flags, key, def, min, max, choices)                             \
	{(uint32_t) sizeof(rr_ext_setting_def_t),                                                      \
	 (type),                                                                                       \
	 (flags),                                                                                      \
	 (key),                                                                                        \
	 (def),                                                                                        \
	 (min),                                                                                        \
	 (max),                                                                                        \
	 (choices)}

#define RR_EXT_U32(key, def, min, max)                                                             \
	RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_U32, 0, key, def, min, max, NULL)
#define RR_EXT_U64(key, def, min, max)                                                             \
	RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_U64, 0, key, def, min, max, NULL)
#define RR_EXT_DISK_SIZE(key, def, min, max)                                                       \
	RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_SIZE, RR_EXT_SETTING_DISK, key, def, min, max, NULL)
#define RR_EXT_DISK_GLOBAL_SIZE(key, def, min, max)                                                \
	RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_SIZE, RR_EXT_SETTING_DISK_GLOBAL, key, def, min, max, NULL)
#define RR_EXT_BOOL(key, def) RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_BOOL, 0, key, def, 0, 0, NULL)
#define RR_EXT_SIZE(key, def, min, max)                                                            \
	RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_SIZE, 0, key, def, min, max, NULL)
#define RR_EXT_DURATION(key, def, min, max)                                                        \
	RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_DURATION, 0, key, def, min, max, NULL)
#define RR_EXT_STRING(key, def, maxlen)                                                            \
	RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_STRING, 0, key, def, 0, maxlen, NULL)
#define RR_EXT_SECRET(key, def, maxlen)                                                            \
	RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_STRING, RR_EXT_SETTING_SECRET, key, def, 0, maxlen, NULL)
#define RR_EXT_PATH(key, def, maxlen)                                                              \
	RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_PATH, 0, key, def, 0, maxlen, NULL)
#define RR_EXT_ENUM(key, def, choices)                                                             \
	RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_ENUM, 0, key, def, 0, 0, choices)

/*
 * Commands. An extension registers ops in rr_ext_init with register_command. A client calls one op
 * with the frame EXT_COMMAND. The server checks the right of the principal first: the action that
 * the op declares, on the topic name for a TOPIC op, or on "*" for a GLOBAL op. A TOPIC op gets a
 * topic that has enabled the extension. A GLOBAL op gets an empty topic. The handler runs on the
 * cluster leader, on the thread of the client connection, and may block for a short time. It must
 * not log the body, which can hold payload data.
 */
#define RR_EXT_CMD_TOPIC 1u
#define RR_EXT_CMD_GLOBAL 2u

/* The actions an op can need. The values are those of the ACL actions of the server. */
#define RR_EXT_ACTION_CONSUME 2u
#define RR_EXT_ACTION_ADMIN 4u

#define RR_EXT_CMD_OP_MAX 31u
#define RR_EXT_COMMANDS_MAX 16u
#define RR_EXT_CMD_BODY_MAX (1024u * 1024u) /* the request and the reply, each */
#define RR_EXT_VERDICT_TEXT_MAX 256u        /* with the end mark */

typedef struct rr_ext_command {
	uint32_t size;
	const char *topic;     /* "" for a GLOBAL op */
	const char *principal; /* the caller, read only */
	const uint8_t *body;   /* the request, body_len bytes, may be NULL when body_len is 0 */
	size_t body_len;
} rr_ext_command_t;

/*
 * The handler fills data (room for cap bytes) and sets len, and returns 0. For an error it returns
 * a code above 0 (its own meaning) and may write a text of at most RR_EXT_VERDICT_TEXT_MAX - 1
 * bytes into text. The text must never hold payload values: the server sends it to the client.
 */
typedef struct rr_ext_reply {
	uint32_t size;
	uint8_t *data;
	size_t cap;
	size_t len;
	char text[RR_EXT_VERDICT_TEXT_MAX];
} rr_ext_reply_t;

typedef int (*rr_ext_command_fn)(void *ctx, const rr_ext_command_t *in, rr_ext_reply_t *out);

typedef struct rr_ext_command_def {
	uint32_t size;
	const char *op;  /* 1 to RR_EXT_CMD_OP_MAX bytes of a-z, 0-9 and _ */
	uint32_t scope;  /* RR_EXT_CMD_TOPIC or RR_EXT_CMD_GLOBAL */
	uint32_t action; /* RR_EXT_ACTION_CONSUME or RR_EXT_ACTION_ADMIN */
	rr_ext_command_fn fn;
} rr_ext_command_def_t;

/* An allocation group of the region of one extension. Opaque. */
typedef struct rr_ext_group rr_ext_group_t;

/* Threads, mutexes and condition variables that the host owns. Opaque. */
typedef struct rr_ext_thread rr_ext_thread_t;
typedef struct rr_ext_mutex rr_ext_mutex_t;
typedef struct rr_ext_cond rr_ext_cond_t;

/* A cell holds the current version of one piece of data. A version is pinned while it is read. */
typedef struct rr_ext_cell rr_ext_cell_t;
typedef struct rr_ext_version rr_ext_version_t;

#define RR_EXT_CELL_INVALID (-1) /* a bad cell, or a group or data that the host cannot take */
#define RR_EXT_CELL_NOMEM (-2)   /* no memory for the version: the group stays with the caller */

/* The thread function of thread_start. Its result goes to thread_join. */
typedef void *(*rr_ext_thread_fn)(void *arg);

#define RR_EXT_THREADS_MAX 16u
#define RR_EXT_THREAD_INVALID (-1) /* a bad argument, or a thread that is not live */
#define RR_EXT_THREAD_LIMIT (-2)   /* RR_EXT_THREADS_MAX threads are live */
#define RR_EXT_THREAD_FAILED (-3)  /* the system could not start the thread */

/* The server passes this table to rr_ext_init. It stays valid until rr_ext_shutdown returns. */
typedef struct rr_ext_host {
	uint32_t size;        /* bytes in this struct. A larger size means newer fields at the end */
	uint32_t abi_version; /* RR_EXT_ABI_VERSION of the server */
	void *host_ctx;       /* pass it as the first argument of every function below */

	/* A line of the server log, named for this extension. message is plain text, NUL terminated. */
	void (*log)(void *host_ctx, int level, const char *message);

	/* Only inside rr_ext_init. Returns 0, or -1 when called later or when the table is full. */
	int (*register_log_sink)(void *host_ctx, rr_ext_log_sink_fn fn, void *sink_ctx);

	/* Memory that counts against the extension tag of the server. alloc returns NULL on failure. */
	void *(*alloc)(void *host_ctx, size_t size);
	void (*release)(void *host_ctx, void *p);

	/* Only inside rr_ext_init, once. Returns 0, or -1 when called later, twice or with a bad size.
	 */
	int (*register_hooks)(void *host_ctx, const rr_ext_hooks_t *hooks);

	/*
	 * Only inside rr_ext_init. Declares a setting and reads its value from the file at once, so
	 * get_u64 and get_string work right after. Returns 0, or -1 on a bad definition, a repeated
	 * key, a bad or missing value, or a full table (RR_EXT_SETTINGS_MAX). The server logs the
	 * reason and stops startup when init returns, so the extension can return at once.
	 */
	int (*register_setting)(void *host_ctx, const rr_ext_setting_def_t *def);

	/* A number, bool, size, duration or enum (its index). Returns 0, or -1 for a key not declared
	 * or of a text type. */
	int (*get_u64)(void *host_ctx, const char *key, uint64_t *out);

	/* A string, path (absolute) or enum (the word). The pointer is valid until rr_ext_shutdown
	 * returns. Returns 0, or -1 for a key not declared or of a number type. */
	int (*get_string)(void *host_ctx, const char *key, const char **out);

	/*
	 * Only inside rr_ext_init. Declares a table of settings, as register_setting does for each
	 * entry in order. Returns 0, or -1 at the first entry that fails. Check RR_EXT_HOST_HAS first.
	 */
	int (*register_settings)(void *host_ctx, const rr_ext_setting_def_t *defs, size_t count);

	/*
	 * Logging. Use the macros RR_EXT_TRACE to RR_EXT_ERROR below, not these calls. log_enabled
	 * returns 1 when a line of that level would be written. log_write writes message as one line:
	 * the host replaces control characters with blanks and keeps at most RR_EXT_LOG_MAX bytes.
	 */
	int (*log_enabled)(void *host_ctx, int level);
	void (*log_write)(void *host_ctx, int level, const char *file, int line, const char *message);

	/*
	 * Local files: node-only data, not replicated and not in a snapshot. They live in a folder of
	 * the extension. A name is flat: 1 to RR_EXT_FILE_NAME_MAX bytes of a-z, 0-9, _, - and ., with
	 * no dot at the start. The extension defines the format of its files. All calls return 0 or a
	 * RR_EXT_FILE_* code, and are safe to call from any thread.
	 *
	 * file_load reads a whole file. *data comes from alloc: free it with release. It is NULL when
	 * *len is 0. file_write replaces a file atomically: a reader sees the old or the new file,
	 * never a part, and the data is on disk when the call returns 0. The files of the extension
	 * together may not pass its quota (RR_EXT_SETTING_DISK). file_remove returns 0 when the file
	 * is not there. file_list calls visit for each file, in no order, and stops when visit returns
	 * not 0. visit must not call a file_* function.
	 */
	int (*file_load)(void *host_ctx, const char *name, void **data, size_t *len);
	int (*file_write)(void *host_ctx, const char *name, const void *data, size_t len);
	int (*file_remove)(void *host_ctx, const char *name);
	int (*file_list)(void *host_ctx, int (*visit)(void *user, const char *name), void *user);

	/*
	 * Only inside rr_ext_init, or in the init of an extension that is added at run time. Declares
	 * one op. Returns 0, or -1 for a bad definition, a repeated op or a full table
	 * (RR_EXT_COMMANDS_MAX). The ctx of the handler is the one that rr_ext_init returned. Handlers
	 * run on the worker threads of the node, [resources] client_worker_threads of them, so two
	 * may run at once: a handler must be thread safe, and while it blocks it holds one worker.
	 */
	int (*register_command)(void *host_ctx, const rr_ext_command_def_t *def);

	/*
	 * Only inside a command handler of a TOPIC op. Replaces the blob that the topic stores for this
	 * extension, on every node, and waits until the change is applied. The change is refused with
	 * RR_EXT_PROPOSE_CONFLICT unless expected_version is the current extension version of the
	 * topic. *new_version is the version after the change. A blob has at most 4 MB. Returns 0 or a
	 * RR_EXT_PROPOSE_* code.
	 */
	int (*propose_blob)(void *host_ctx, uint32_t expected_version, const void *blob, size_t len,
	                    uint32_t *new_version);

	/*
	 * Only inside a command handler of a TOPIC op. Reads the blob that the topic stores for this
	 * extension. *blob comes from alloc: free it with release. It is NULL when *len
	 * is 0. *version is the extension version of the topic: pass it to propose_blob. Returns 0 or a
	 * RR_EXT_PROPOSE_* code.
	 */
	int (*blob_get)(void *host_ctx, void **blob, size_t *len, uint32_t *version);

	/*
	 * Allocation groups: memory from the region of this extension, which has a hard cap. A group
	 * hands out memory in order and has no free for one pointer: group_destroy gives back the whole
	 * group. A group has one owner thread while it grows. Share it only when it no longer changes.
	 * Every call is safe from any thread, for different groups. group_create returns NULL when the
	 * region is full. group_alloc and group_zalloc return NULL for a size of 0, a size over the
	 * cap, a full region or a pointer that is not a live group. The memory is aligned to 16 bytes.
	 * group_zalloc clears it. group_destroy ignores a pointer that is not a live group.
	 */
	rr_ext_group_t *(*group_create)(void *host_ctx);
	void *(*group_alloc)(void *host_ctx, rr_ext_group_t *g, size_t size);
	void *(*group_zalloc)(void *host_ctx, rr_ext_group_t *g, size_t size);
	void (*group_destroy)(void *host_ctx, rr_ext_group_t *g);

	/*
	 * Threads. thread_start runs fn(arg) on a new thread and returns 0 with *t set, or a
	 * RR_EXT_THREAD_* code. At most RR_EXT_THREADS_MAX threads are live for one extension. Call
	 * thread_join once for each thread: it waits for fn, stores its result in *result (may be NULL)
	 * and frees the handle. A thread that is still live when the extension unloads is joined by the
	 * host after rr_ext_shutdown returns, and the host logs a WARN. A thread must stop when
	 * rr_ext_shutdown asks it to, or the unload waits for it.
	 */
	int (*thread_start)(void *host_ctx, rr_ext_thread_fn fn, void *arg, rr_ext_thread_t **t);
	int (*thread_join)(void *host_ctx, rr_ext_thread_t *t, void **result);

	/*
	 * Mutexes (not recursive) and condition variables. A create returns NULL when memory is short.
	 * Destroy an unlocked mutex, and a condition that nobody waits on. The host frees what is left
	 * at unload and logs a WARN. lock, unlock and the waits return 0, or -1 for a bad handle or a
	 * system error. cond_timedwait returns 1 when the time passed, 0 when woken or by chance: check
	 * the predicate again after every wait. The mutex must be locked by the caller.
	 */
	rr_ext_mutex_t *(*mutex_create)(void *host_ctx);
	void (*mutex_destroy)(void *host_ctx, rr_ext_mutex_t *m);
	int (*mutex_lock)(void *host_ctx, rr_ext_mutex_t *m);
	int (*mutex_unlock)(void *host_ctx, rr_ext_mutex_t *m);
	rr_ext_cond_t *(*cond_create)(void *host_ctx);
	void (*cond_destroy)(void *host_ctx, rr_ext_cond_t *c);
	int (*cond_wait)(void *host_ctx, rr_ext_cond_t *c, rr_ext_mutex_t *m);
	int (*cond_timedwait)(void *host_ctx, rr_ext_cond_t *c, rr_ext_mutex_t *m, uint64_t ms);
	int (*cond_signal)(void *host_ctx, rr_ext_cond_t *c);
	int (*cond_broadcast)(void *host_ctx, rr_ext_cond_t *c);

	/*
	 * Cells: data that the host swaps and never changes in place. The extension builds the data in
	 * a new group and calls cell_publish with the group and a pointer inside it. On success the
	 * host owns the group: do not allocate in it or destroy it any more. The new version is
	 * current at once, and the old version is freed when its last pin is gone. On a failure the
	 * group stays with the caller. cell_pin returns the current version and sets *data and *len,
	 * or returns NULL when the cell is empty or bad. The data stays unchanged until cell_unpin.
	 * Keep no pointer into it after cell_unpin. cell_destroy retires the current version. Pins
	 * that are still held stay valid until they are dropped. A cell, a version or a group that
	 * the host frees at unload gives one WARN. The host fills freed data with 0xDD.
	 */
	/*
	 * Replicated (global) files, the same on every node. Only inside a command handler, or on a
	 * thread that thread_start made: any other thread (a hook on the Raft thread) gets
	 * RR_EXT_FILE_CONTEXT. file_write_global and file_remove_global need the cluster leader and
	 * wait for the commit: they return 0 and set *new_version (after a remove, the version that the
	 * next write must pass as expected_version), or a RR_EXT_FILE_* code (NOT_LEADER, CONFLICT when
	 * expected_version is not the current version, QUOTA, TOO_BIG, BUSY, INVALID). A new file has
	 * version 0, so pass expected_version 0 to create it. The name rules are those of the local
	 * files. file_load_global reads the copy of this node: *data comes from alloc (free it with
	 * release), is NULL when *len is 0, and *version is what to pass as expected_version.
	 * RR_EXT_FILE_NOT_FOUND when there is no file: *version is then what a create must pass (0, or
	 * the version that a remove left).
	 */
	int (*file_write_global)(void *host_ctx, const char *name, uint32_t expected_version,
	                         const void *data, size_t len, uint32_t *new_version);
	int (*file_remove_global)(void *host_ctx, const char *name, uint32_t expected_version,
	                          uint32_t *new_version);
	int (*file_load_global)(void *host_ctx, const char *name, void **data, size_t *len,
	                        uint32_t *version);

	/*
	 * Pin the content of a replicated file as an immutable version in a cell that the host keeps
	 * for the file: it holds a copy in the pool of the extension, made at the first pin and
	 * renewed by the host when the file changes (before on_file_changed runs). On 0, *data and
	 * *len are the content, *version is the file version and *pin must be given to cell_unpin when
	 * the content is no longer used: the content stays unchanged until then, whatever the file
	 * does. RR_EXT_FILE_NOT_FOUND when there is no file: *pin is NULL and *version is what a create
	 * must pass. Any thread, also a hook. At most RR_EXT_GFILE_PINS_MAX different files at a time
	 * (RR_EXT_FILE_LIMIT); RR_EXT_FILE_NOMEM when the pool is full.
	 */
	int (*file_pin_global)(void *host_ctx, const char *name, const void **data, size_t *len,
	                       uint32_t *version, rr_ext_version_t **pin);

	rr_ext_cell_t *(*cell_create)(void *host_ctx);
	int (*cell_publish)(void *host_ctx, rr_ext_cell_t *cell, rr_ext_group_t *g, void *data,
	                    size_t len);
	rr_ext_version_t *(*cell_pin)(void *host_ctx, rr_ext_cell_t *cell, const void **data,
	                              size_t *len);
	void (*cell_unpin)(void *host_ctx, rr_ext_version_t *v);
	void (*cell_destroy)(void *host_ctx, rr_ext_cell_t *cell);

	/*
	 * Returns 1 when an extension with this name is loaded and has not failed its load check, or 0.
	 * Use it in on_load_check.
	 */
	int (*ext_loaded)(void *host_ctx, const char *name);
} rr_ext_host_t;

#define RR_EXT_PROPOSE_INVALID (-1)     /* a bad argument, or not called inside a TOPIC handler */
#define RR_EXT_PROPOSE_TOO_BIG (-2)     /* more than 4 MB */
#define RR_EXT_PROPOSE_CONFLICT (-3)    /* the version of the topic moved, read it again */
#define RR_EXT_PROPOSE_NOT_LEADER (-4)  /* this node lost the lead */
#define RR_EXT_PROPOSE_NOT_ENABLED (-5) /* the topic does not have the extension enabled */
#define RR_EXT_PROPOSE_BUSY (-6)        /* another change waits: not taken, retry */
#define RR_EXT_PROPOSE_UNKNOWN (-7)     /* not known here whether the blob changed: read it again */
#define RR_EXT_PROPOSE_STOPPING (-8)    /* the node stops: not taken */
#define RR_EXT_BLOB_PROPOSE_MAX (4u * 1024u * 1024u)

#define RR_EXT_FILE_NAME_MAX 64u
#define RR_EXT_FILE_NOT_FOUND (-1)
#define RR_EXT_FILE_INVALID (-2)    /* a bad name or argument, or a file that is not a plain file */
#define RR_EXT_FILE_QUOTA (-3)      /* no disk setting, or the write would pass the quota */
#define RR_EXT_FILE_IO (-4)         /* includes a file that is too big to load (64 MB) */
#define RR_EXT_FILE_NOT_LEADER (-5) /* a global write on a node that does not lead */
#define RR_EXT_FILE_CONFLICT (-6)   /* the version of the file is not the expected one */
#define RR_EXT_FILE_CONTEXT (-7)    /* a global call outside a command handler or a host thread */
#define RR_EXT_FILE_BUSY (-8)       /* another change of this file waits: not taken, retry */
#define RR_EXT_FILE_TOO_BIG (-9)    /* a global file is at most RR_EXT_FILE_GLOBAL_MAX bytes */
#define RR_EXT_FILE_NOMEM (-10)     /* the extension pool has no room for a copy of the file */
#define RR_EXT_FILE_LIMIT (-11)     /* the extension pins RR_EXT_GFILE_PINS_MAX files already */
#define RR_EXT_FILE_UNKNOWN (-12)   /* not known here whether the file changed: read it again */
#define RR_EXT_FILE_STOPPING (-13)  /* a global write while the node stops: not taken */
#define RR_EXT_FILE_GLOBAL_MAX (4u * 1024u * 1024u)
#define RR_EXT_GFILE_PINS_MAX 32u

/* True when the server that made host knows the field. A newer extension may meet an older server.
 */
#define RR_EXT_HOST_HAS(host, field)                                                               \
	((host)->size >= offsetof(rr_ext_host_t, field) + sizeof((host)->field))

/*
 * Logging. Write to the server log with these macros, and not with printf, fprintf, syslog or
 * write: the macros keep every line in the server log, with the name of the extension, the file
 * and the line, and they skip the arguments when the level is off. They take a printf format.
 * A message is at most RR_EXT_LOG_MAX bytes, the end mark included: a longer one is cut. Never log
 * payloads, keys or personal data. Example: RR_EXT_INFO(self->host, "started, %u settings", n).
 */
#define RR_EXT_LOG_MAX 512u

#define RR_EXT_LOG_AT(host, level, ...)                                                            \
	do {                                                                                           \
		if (RR_EXT_HOST_HAS((host), log_write) &&                                                  \
		    (host)->log_enabled((host)->host_ctx, (level))) {                                      \
			char rr_ext_msg[RR_EXT_LOG_MAX];                                                       \
			rr_ext_msg[0] = '\0';                                                                  \
			snprintf(rr_ext_msg, sizeof(rr_ext_msg), __VA_ARGS__);                                 \
			(host)->log_write((host)->host_ctx, (level), __FILE__, __LINE__, rr_ext_msg);          \
		}                                                                                          \
	} while (0)

#define RR_EXT_TRACE(host, ...) RR_EXT_LOG_AT(host, RR_EXT_LOG_TRACE, __VA_ARGS__)
#define RR_EXT_DEBUG(host, ...) RR_EXT_LOG_AT(host, RR_EXT_LOG_DEBUG, __VA_ARGS__)
#define RR_EXT_INFO(host, ...) RR_EXT_LOG_AT(host, RR_EXT_LOG_INFO, __VA_ARGS__)
#define RR_EXT_WARN(host, ...) RR_EXT_LOG_AT(host, RR_EXT_LOG_WARN, __VA_ARGS__)
#define RR_EXT_ERROR(host, ...) RR_EXT_LOG_AT(host, RR_EXT_LOG_ERROR, __VA_ARGS__)

/* Exports of an extension. The server refuses to load one that lacks any of them. */

/*
 * Return the name of the extension: 1 to 63 characters of a to z, 0 to 9 and _, unique among the
 * loaded extensions. The server uses it in log lines. Names that start with rr_ are reserved for
 * the extensions of the Ratchet Relay repository.
 */
RR_EXT_EXPORT const char *rr_ext_name(void);

/* Return RR_EXT_ABI_VERSION as the extension was built. The server checks it first. */
RR_EXT_EXPORT uint32_t rr_ext_abi_version(void);

/* Return 0 for success. *ctx is passed back to rr_ext_shutdown. A nonzero return stops startup. */
RR_EXT_EXPORT int rr_ext_init(const rr_ext_host_t *host, void **ctx);

/* Called once at shutdown, after the last hook call. */
RR_EXT_EXPORT void rr_ext_shutdown(void *ctx);

/*
 * Optional. Return the settings table of the extension and its length: the table that the
 * extension passes to register_settings. The install reads it with dlopen, without running
 * rr_ext_init, to add the settings to rr.conf. RR_EXT_SETTINGS_EXPORT(table) defines it from a
 * static table.
 */
RR_EXT_EXPORT const rr_ext_setting_def_t *rr_ext_settings(size_t *count);

#define RR_EXT_SETTINGS_EXPORT(table)                                                              \
	const rr_ext_setting_def_t *rr_ext_settings(size_t *count)                                     \
	{                                                                                              \
		*count = sizeof(table) / sizeof((table)[0]);                                               \
		return (table);                                                                            \
	}

#endif
