/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "core_log_internal.h"
#include "ratchet/core/log.h"

/* Room kept for the "..." of a cut message and the closing quote, brace and newline. */
#define TAIL_ROOM 6u

#define BAD_FORMAT "(bad log format)"

typedef struct out {
	char *buf;
	size_t cap;
	size_t len;
} out_t;

static bool put_raw(out_t *o, const char *s, size_t n, size_t reserve)
{
	if (o->len + n + reserve > o->cap) {
		return false;
	}

	memcpy(o->buf + o->len, s, n);
	o->len += n;

	return true;
}

static bool put_str(out_t *o, const char *s)
{
	return put_raw(o, s, strlen(s), TAIL_ROOM);
}

/* A quote and a backslash are escaped. A control byte becomes '?', as in the text format. */
static bool put_escaped(out_t *o, const char *s, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char) s[i];
		char pair[2];
		size_t w = 1;

		if (c == '"' || c == '\\') {
			pair[0] = '\\';
			pair[1] = (char) c;
			w = 2;
		} else {
			pair[0] = (c < 0x20u || c == 0x7Fu) ? '?' : (char) c;
		}

		if (!put_raw(o, pair, w, TAIL_ROOM)) {
			return false;
		}
	}

	return true;
}

size_t rr_log_json_build(char *buf, size_t cap, const char *now, const char *status,
                         const char *file, int line, const char *fmt, va_list ap)
{
	char msg[RR_LOG_LINE_MAX];
	char num[16];
	out_t o = {buf, cap, 0};
	size_t msg_len;
	bool cut = false;
	int n = vsnprintf(msg, sizeof(msg), fmt, ap);

	if (n < 0) {
		memcpy(msg, BAD_FORMAT, sizeof(BAD_FORMAT));
		msg_len = sizeof(BAD_FORMAT) - 1;
	} else if ((size_t) n >= sizeof(msg)) {
		msg_len = sizeof(msg) - 1;
		cut = true;
	} else {
		msg_len = (size_t) n;
	}

	snprintf(num, sizeof(num), "%d", line);

	bool head = put_str(&o, "{\"timestamp\":\"") && put_str(&o, now) &&
	            put_str(&o, "\",\"status\":\"") && put_str(&o, status) &&
	            put_str(&o, "\",\"logger\":{\"name\":\"") && put_escaped(&o, file, strlen(file)) &&
	            put_str(&o, "\",\"line\":") && put_str(&o, num) && put_str(&o, "},\"message\":\"");

	if (!head) {
		return 0;
	}

	if (!put_escaped(&o, msg, msg_len)) {
		cut = true;
	}

	if (cut) {
		memcpy(buf + o.len, "...", 3);
		o.len += 3;
	}

	memcpy(buf + o.len, "\"}\n", 3);
	o.len += 3;

	return o.len;
}
