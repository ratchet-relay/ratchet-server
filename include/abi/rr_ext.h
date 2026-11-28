#ifndef RR_EXT_API_H
#define RR_EXT_API_H

/*
 * The C API of a Ratchet Relay extension. An extension is a shared object that exports
 * rr_ext_abi_version, rr_ext_init and rr_ext_shutdown. The server loads it at startup from the
 * [extensions] list of rr.conf. This header includes nothing of the server: extension code must not
 * use any other header of the server.
 *
 * The API is unstable until 1.0. An extension is trusted code: it runs with the privileges of the
 * server and can read payloads. Hooks run on server threads and must not block for long. A hook
 * must never be called back into the server from another thread.
 */

#include <stddef.h>
#include <stdint.h>

#include "rr_ext_hooks.h"

#if defined(__GNUC__)
#define RR_EXT_EXPORT __attribute__((visibility("default")))
#else
#define RR_EXT_EXPORT
#endif

#define RR_EXT_ABI_VERSION 2u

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
} rr_ext_host_t;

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

#endif
