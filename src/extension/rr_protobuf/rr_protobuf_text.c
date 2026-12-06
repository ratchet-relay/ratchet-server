/* SPDX-License-Identifier: AGPL-3.0-only */

#include "rr_protobuf_text.h"

void rr_pb_text_init(rr_pb_text_t *t, char *out, size_t cap)
{
	t->out = out;
	t->cap = cap;
	t->len = 0;

	if (cap > 0) {
		out[0] = '\0';
	}
}

void rr_pb_text_span(rr_pb_text_t *t, const char *s, size_t len)
{
	if (t->cap == 0) {
		return;
	}

	for (size_t i = 0; i < len && t->len + 1u < t->cap; i++) {
		t->out[t->len++] = s[i];
	}

	t->out[t->len] = '\0';
}

void rr_pb_text_str(rr_pb_text_t *t, const char *s)
{
	size_t n = 0;

	while (s[n] != '\0') {
		n++;
	}

	rr_pb_text_span(t, s, n);
}

void rr_pb_text_num(rr_pb_text_t *t, uint64_t n)
{
	char digits[20];
	size_t count = 0;

	do {
		digits[count++] = (char) ('0' + n % 10u);
		n /= 10u;
	} while (n != 0);

	while (count > 0) {
		rr_pb_text_span(t, &digits[--count], 1);
	}
}
