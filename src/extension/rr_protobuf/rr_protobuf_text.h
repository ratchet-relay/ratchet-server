/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_TEXT_H
#define RR_PROTOBUF_TEXT_H

#include <stddef.h>
#include <stdint.h>

/* A text that is built in a fixed buffer: cut to fit, always ended with a zero byte. */
typedef struct {
	char *out;
	size_t cap;
	size_t len;
} rr_pb_text_t;

/* cap 0 makes every call a no-op. */
void rr_pb_text_init(rr_pb_text_t *t, char *out, size_t cap);
void rr_pb_text_str(rr_pb_text_t *t, const char *s);
void rr_pb_text_span(rr_pb_text_t *t, const char *s, size_t len);
void rr_pb_text_num(rr_pb_text_t *t, uint64_t n);

#endif
