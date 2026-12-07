/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_LOG_H
#define RR_LOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/macros.h"
#include "ratchet/core/status.h"

/*
 * Logging. A line is: UTC time, level, source file and line, message. One line is one sink call.
 * Messages must never hold payloads, keys or personal data. Control characters in a message are
 * replaced by '?', so a value cannot forge a second line. The macros skip their arguments when the
 * level is off. The level comes from the [logging] section of rr.conf.
 */
typedef enum rr_log_level {
	RR_LOG_TRACE = 0,
	RR_LOG_DEBUG,
	RR_LOG_INFO,
	RR_LOG_WARN,
	RR_LOG_ERROR
} rr_log_level_t;

#define RR_LOG_LINE_MAX 1024u
#define RR_LOG_TIME_BYTES 25u /* "2026-11-26T14:03:09.123Z" and the NUL */

/* The level is a threshold: a line shows when its level is at or above it. Any thread. */
void rr_log_set_level(rr_log_level_t level);
rr_log_level_t rr_log_get_level(void);
bool rr_log_enabled(rr_log_level_t level);

const char *rr_log_level_name(rr_log_level_t level); /* "trace", "debug", "info", ... */
/* Exact lower case names only. RR_ERR_INVALID for anything else. */
rr_status_t rr_log_level_parse(const char *name, rr_log_level_t *out);

/* The line format. Text is the default. JSON is one object per line, for log collectors. */
typedef enum rr_log_format { RR_LOG_FORMAT_TEXT = 0, RR_LOG_FORMAT_JSON } rr_log_format_t;

void rr_log_set_format(rr_log_format_t format); /* Any thread. */
rr_log_format_t rr_log_get_format(void);
const char *rr_log_format_name(rr_log_format_t format); /* "text" or "json" */
/* Exact lower case names only. RR_ERR_INVALID for anything else. */
rr_status_t rr_log_format_parse(const char *name, rr_log_format_t *out);

/* line holds the finished line with its newline. The default sink writes to stderr. */
typedef void (*rr_log_sink_fn)(void *ctx, rr_log_level_t level, const char *line, size_t len);

/* The default sink. A sink of an extension may call it to keep the lines on stderr. */
void rr_log_stderr_sink(void *ctx, rr_log_level_t level, const char *line, size_t len);

/*
 * NULL restores stderr. Any thread, also while other threads log: when it returns, no thread is in
 * the old sink, so the old ctx can be freed. It spins until they left it: never call it from a
 * sink. Threads that log to the new sink do not hold it up.
 */
void rr_log_set_sink(rr_log_sink_fn fn, void *ctx);

/* Unix time in milliseconds to "YYYY-MM-DDTHH:MM:SS.mmmZ". */
void rr_log_format_time(uint64_t unix_ms, char out[RR_LOG_TIME_BYTES]);

void rr_log_write(rr_log_level_t level, const char *file, int line, const char *fmt, ...)
    RR_PRINTF_LIKE(4, 5);

/* Like rr_log_write, but tag is shown as it is: a path in file is cut to its last part. */
void rr_log_write_tagged(rr_log_level_t level, const char *tag, int line, const char *fmt, ...)
    RR_PRINTF_LIKE(4, 5);

#define RR_LOG(level, ...)                                                                         \
	do {                                                                                           \
		if (rr_log_enabled(level)) {                                                               \
			rr_log_write((level), __FILE__, __LINE__, __VA_ARGS__);                                \
		}                                                                                          \
	} while (0)

#define RR_LOG_TRACE(...) RR_LOG(RR_LOG_TRACE, __VA_ARGS__)
#define RR_LOG_DEBUG(...) RR_LOG(RR_LOG_DEBUG, __VA_ARGS__)
#define RR_LOG_INFO(...) RR_LOG(RR_LOG_INFO, __VA_ARGS__)
#define RR_LOG_WARN(...) RR_LOG(RR_LOG_WARN, __VA_ARGS__)
#define RR_LOG_ERROR(...) RR_LOG(RR_LOG_ERROR, __VA_ARGS__)

#endif
