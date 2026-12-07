/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/core/log.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "core_log_internal.h"

static _Atomic int g_level = RR_LOG_INFO;
static _Atomic int g_format = RR_LOG_FORMAT_TEXT;
/* The pair of each epoch parity. A pair changes only while its count is zero. */
static _Atomic(rr_log_sink_fn) g_sink[2];
static _Atomic(void *) g_sink_ctx[2];
static atomic_uint g_sink_epoch;
/* Threads between taking the pair of a parity and the return of its sink. */
static atomic_uint g_sink_users[2];
static atomic_flag g_sink_lock = ATOMIC_FLAG_INIT;

/* The message needs room for the "(bad log format)" text and for the "..." of a cut. */
#define MIN_ROOM 32u

static const char *const level_names[] = {"trace", "debug", "info", "warn", "error"};
static const char *const level_tags[] = {"TRACE", "DEBUG", "INFO", "WARN", "ERROR"};

void rr_log_set_level(rr_log_level_t level)
{
	atomic_store_explicit(&g_level, (int) level, memory_order_release);
}

rr_log_level_t rr_log_get_level(void)
{
	return (rr_log_level_t) atomic_load_explicit(&g_level, memory_order_acquire);
}

bool rr_log_enabled(rr_log_level_t level)
{
	return (int) level >= atomic_load_explicit(&g_level, memory_order_acquire);
}

const char *rr_log_level_name(rr_log_level_t level)
{
	return (unsigned) level <= (unsigned) RR_LOG_ERROR ? level_names[level] : "unknown";
}

rr_status_t rr_log_level_parse(const char *name, rr_log_level_t *out)
{
	for (int i = RR_LOG_TRACE; i <= RR_LOG_ERROR; i++) {
		if (strcmp(name, level_names[i]) == 0) {
			*out = (rr_log_level_t) i;
			return RR_OK;
		}
	}

	return RR_ERR_INVALID;
}

void rr_log_set_format(rr_log_format_t format)
{
	atomic_store_explicit(&g_format, (int) format, memory_order_release);
}

rr_log_format_t rr_log_get_format(void)
{
	return (rr_log_format_t) atomic_load_explicit(&g_format, memory_order_acquire);
}

const char *rr_log_format_name(rr_log_format_t format)
{
	return format == RR_LOG_FORMAT_JSON ? "json" : "text";
}

rr_status_t rr_log_format_parse(const char *name, rr_log_format_t *out)
{
	if (strcmp(name, "text") == 0) {
		*out = RR_LOG_FORMAT_TEXT;
		return RR_OK;
	}

	if (strcmp(name, "json") == 0) {
		*out = RR_LOG_FORMAT_JSON;
		return RR_OK;
	}

	return RR_ERR_INVALID;
}

void rr_log_set_sink(rr_log_sink_fn fn, void *ctx)
{
	while (atomic_flag_test_and_set(&g_sink_lock)) {
	}

	unsigned old = atomic_load(&g_sink_epoch);
	unsigned next = old + 1u;

	atomic_store_explicit(&g_sink[next & 1u], fn, memory_order_release);
	atomic_store_explicit(&g_sink_ctx[next & 1u], ctx, memory_order_release);
	atomic_store(&g_sink_epoch, next);

	/* A logging thread counts itself before it checks the epoch: at zero, the old pair is unused.
	 */
	while (atomic_load(&g_sink_users[old & 1u]) != 0) {
	}

	atomic_flag_clear(&g_sink_lock);
}

/* One line to the sink. The count comes before the epoch check: rr_log_set_sink waits for it. */
static void emit(rr_log_level_t level, const char *line, size_t len)
{
	unsigned epoch;

	for (;;) {
		epoch = atomic_load(&g_sink_epoch);
		atomic_fetch_add(&g_sink_users[epoch & 1u], 1u);

		if (atomic_load(&g_sink_epoch) == epoch) {
			break;
		}

		atomic_fetch_sub(&g_sink_users[epoch & 1u], 1u);
	}

	rr_log_sink_fn fn = atomic_load_explicit(&g_sink[epoch & 1u], memory_order_acquire);
	void *ctx = atomic_load_explicit(&g_sink_ctx[epoch & 1u], memory_order_acquire);

	if (fn == NULL) {
		fn = rr_log_stderr_sink;
	}

	fn(ctx, level, line, len);
	atomic_fetch_sub_explicit(&g_sink_users[epoch & 1u], 1u, memory_order_release);
}

void rr_log_stderr_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	RR_UNUSED(ctx);
	RR_UNUSED(level);
	fwrite(line, 1, len, stderr);
}

/* Days since 1970-01-01 to a civil date (proleptic Gregorian). */
static void civil_from_days(int64_t days, int64_t *y, unsigned *m, unsigned *d)
{
	int64_t z = days + 719468;
	int64_t era = z / 146097;
	int64_t doe = z - era * 146097;
	int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	int64_t mp = (5 * doy + 2) / 153;

	*d = (unsigned) (doy - (153 * mp + 2) / 5 + 1);
	*m = (unsigned) (mp < 10 ? mp + 3 : mp - 9);
	*y = yoe + era * 400 + (*m <= 2 ? 1 : 0);
}

void rr_log_format_time(uint64_t unix_ms, char out[RR_LOG_TIME_BYTES])
{
	uint64_t secs = unix_ms / 1000u;
	int64_t days = (int64_t) (secs / 86400u);
	unsigned rem = (unsigned) (secs % 86400u);
	int64_t y;
	unsigned mo;
	unsigned d;
	/* GCC cannot bound the date fields, so format into room for the widest output. */
	char tmp[64];

	civil_from_days(days, &y, &mo, &d);
	snprintf(tmp, sizeof(tmp), "%04lld-%02u-%02uT%02u:%02u:%02u.%03uZ", (long long) y, mo, d,
	         rem / 3600u, rem % 3600u / 60u, rem % 60u, (unsigned) (unix_ms % 1000u));
	memcpy(out, tmp, RR_LOG_TIME_BYTES - 1u);
	out[RR_LOG_TIME_BYTES - 1u] = '\0';
}

static void now_string(char out[RR_LOG_TIME_BYTES])
{
	struct timespec ts;

	if (timespec_get(&ts, TIME_UTC) != TIME_UTC || ts.tv_sec < 0) {
		snprintf(out, RR_LOG_TIME_BYTES, "0000-00-00T00:00:00.000Z");
		return;
	}

	rr_log_format_time((uint64_t) ts.tv_sec * 1000u + (uint64_t) ts.tv_nsec / 1000000u, out);
}

static const char *base_name(const char *path)
{
	const char *slash = strrchr(path, '/');

	return slash != NULL ? slash + 1 : path;
}

static void log_va(rr_log_level_t level, const char *name, int line, const char *fmt, va_list ap)
    RR_PRINTF_LIKE(4, 0);

static void log_va(rr_log_level_t level, const char *name, int line, const char *fmt, va_list ap)
{
	char buf[RR_LOG_LINE_MAX];
	char now[RR_LOG_TIME_BYTES];

	now_string(now);

	if (rr_log_get_format() == RR_LOG_FORMAT_JSON) {
		size_t jlen =
		    rr_log_json_build(buf, sizeof(buf), now, rr_log_level_name(level), name, line, fmt, ap);

		if (jlen > 0) {
			emit(level, buf, jlen);
		}

		return;
	}

	const char *tag = (unsigned) level <= (unsigned) RR_LOG_ERROR ? level_tags[level] : "?";
	int head = snprintf(buf, sizeof(buf), "[%s][%-5s][%s:%d] - ", now, tag, name, line);

	if (head < 0 || (size_t) head + MIN_ROOM >= sizeof(buf)) {
		return;
	}

	size_t start = (size_t) head;
	size_t room = sizeof(buf) - start - 1; /* the last byte is the newline */
	int n = vsnprintf(buf + start, room + 1, fmt, ap);

	size_t len;

	if (n < 0) {
		len = (size_t) snprintf(buf + start, room + 1, "(bad log format)");
	} else if ((size_t) n > room) {
		len = room;
		memcpy(buf + start + room - 3, "...", 3);
	} else {
		len = (size_t) n;
	}

	for (size_t i = start; i < start + len; i++) {
		unsigned char c = (unsigned char) buf[i];

		if (c < 0x20u || c == 0x7Fu) {
			buf[i] = '?';
		}
	}

	buf[start + len] = '\n';
	emit(level, buf, start + len + 1);
}

void rr_log_write(rr_log_level_t level, const char *file, int line, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	log_va(level, base_name(file), line, fmt, ap);
	va_end(ap);
}

void rr_log_write_tagged(rr_log_level_t level, const char *tag, int line, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	log_va(level, tag, line, fmt, ap);
	va_end(ap);
}
