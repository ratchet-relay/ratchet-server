/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rr_protobuf_lex.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static rr_pb_err_t first_error(const char *src, size_t len)
{
	rr_pb_lex_t lex;
	rr_pb_tok_t tok;
	rr_pb_err_t err;

	rr_pb_lex_init(&lex, src, len);

	do {
		err = rr_pb_lex_next(&lex, &tok);
	} while (err == RR_PB_OK && tok.kind != RR_PB_TOK_EOF);

	return err;
}

static rr_pb_err_t lex_err(const char *src)
{
	return first_error(src, strlen(src));
}

static int tok_is(const rr_pb_tok_t *t, rr_pb_tok_kind_t kind, const char *text)
{
	return t->kind == kind && t->len == strlen(text) && memcmp(t->text, text, t->len) == 0;
}

static int test_tokens(void)
{
	const char *src = "syntax = \"proto3\";\nmessage A { int32 x = 1; }";
	rr_pb_lex_t lex;
	rr_pb_tok_t t;

	rr_pb_lex_init(&lex, src, strlen(src));
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && tok_is(&t, RR_PB_TOK_IDENT, "syntax"));
	CHECK(t.line == 1 && t.col == 1);
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.kind == RR_PB_TOK_SYMBOL && t.symbol == '=');
	CHECK(t.col == 8);
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && tok_is(&t, RR_PB_TOK_STRING, "proto3"));
	CHECK(!t.has_escape);
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.symbol == ';');
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && tok_is(&t, RR_PB_TOK_IDENT, "message"));
	CHECK(t.line == 2 && t.col == 1);
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && tok_is(&t, RR_PB_TOK_IDENT, "A"));
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.symbol == '{');
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && tok_is(&t, RR_PB_TOK_IDENT, "int32"));
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && tok_is(&t, RR_PB_TOK_IDENT, "x"));
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.symbol == '=');
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.kind == RR_PB_TOK_INT && t.value == 1);
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.symbol == ';');
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.symbol == '}');
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.kind == RR_PB_TOK_EOF);
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.kind == RR_PB_TOK_EOF);
	return 0;
}

static int test_comments(void)
{
	const char *src = "// one\n/* two\n three */ a /**/ b // end";
	rr_pb_lex_t lex;
	rr_pb_tok_t t;

	rr_pb_lex_init(&lex, src, strlen(src));
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && tok_is(&t, RR_PB_TOK_IDENT, "a"));
	CHECK(t.line == 3 && t.col == 11);
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && tok_is(&t, RR_PB_TOK_IDENT, "b"));
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.kind == RR_PB_TOK_EOF);

	CHECK(lex_err("a /* open") == RR_PB_ERR_COMMENT);
	CHECK(lex_err("/*") == RR_PB_ERR_COMMENT);
	CHECK(lex_err("/*/") == RR_PB_ERR_COMMENT);
	CHECK(lex_err("a / b") == RR_PB_ERR_CHAR);
	return 0;
}

static int number(const char *src, rr_pb_tok_kind_t kind, uint64_t value)
{
	rr_pb_lex_t lex;
	rr_pb_tok_t t;

	rr_pb_lex_init(&lex, src, strlen(src));
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK);
	CHECK(t.kind == kind && t.value == value && t.len == strlen(src));
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.kind == RR_PB_TOK_EOF);
	return 0;
}

static int test_numbers(void)
{
	CHECK(number("0", RR_PB_TOK_INT, 0) == 0);
	CHECK(number("2047", RR_PB_TOK_INT, 2047) == 0);
	CHECK(number("0x7FF", RR_PB_TOK_INT, 2047) == 0);
	CHECK(number("0Xff", RR_PB_TOK_INT, 255) == 0);
	CHECK(number("017", RR_PB_TOK_INT, 15) == 0);
	CHECK(number("18446744073709551615", RR_PB_TOK_INT, UINT64_MAX) == 0);
	CHECK(number("0xFFFFFFFFFFFFFFFF", RR_PB_TOK_INT, UINT64_MAX) == 0);
	CHECK(number("1.5", RR_PB_TOK_FLOAT, 0) == 0);
	CHECK(number(".5", RR_PB_TOK_FLOAT, 0) == 0);
	CHECK(number("1.", RR_PB_TOK_FLOAT, 0) == 0);
	CHECK(number("1e5", RR_PB_TOK_FLOAT, 0) == 0);
	CHECK(number("2.5E-3", RR_PB_TOK_FLOAT, 0) == 0);
	CHECK(number("09.5", RR_PB_TOK_FLOAT, 0) == 0);

	CHECK(lex_err("18446744073709551616") == RR_PB_ERR_NUMBER);
	CHECK(lex_err("0x10000000000000000") == RR_PB_ERR_NUMBER);
	CHECK(lex_err("0x") == RR_PB_ERR_NUMBER);
	CHECK(lex_err("08") == RR_PB_ERR_NUMBER);
	CHECK(lex_err("12abc") == RR_PB_ERR_NUMBER);
	CHECK(lex_err("1e") == RR_PB_ERR_NUMBER);
	CHECK(lex_err("1e+") == RR_PB_ERR_NUMBER);
	CHECK(lex_err("1.5f") == RR_PB_ERR_NUMBER);
	return 0;
}

static int test_strings(void)
{
	rr_pb_lex_t lex;
	rr_pb_tok_t t;
	const char *src = "'a\"b' \"c\\n\\x41\\101\\u00e9\\U0001F600\" \"\"";

	rr_pb_lex_init(&lex, src, strlen(src));
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && tok_is(&t, RR_PB_TOK_STRING, "a\"b"));
	CHECK(!t.has_escape);
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.kind == RR_PB_TOK_STRING && t.has_escape);
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && tok_is(&t, RR_PB_TOK_STRING, ""));
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.kind == RR_PB_TOK_EOF);

	CHECK(lex_err("\"open") == RR_PB_ERR_STRING);
	CHECK(lex_err("\"a\nb\"") == RR_PB_ERR_STRING);
	CHECK(first_error("\"a\0b\"", 5) == RR_PB_ERR_STRING);
	CHECK(lex_err("\"a\\") == RR_PB_ERR_ESCAPE);
	CHECK(lex_err("\"\\q\"") == RR_PB_ERR_ESCAPE);
	CHECK(lex_err("\"\\x\"") == RR_PB_ERR_ESCAPE);
	CHECK(lex_err("\"\\u12\"") == RR_PB_ERR_ESCAPE);
	CHECK(lex_err("\"\\U1234567\"") == RR_PB_ERR_ESCAPE);
	CHECK(lex_err("\"\\8\"") == RR_PB_ERR_ESCAPE);
	return 0;
}

static int test_errors(void)
{
	rr_pb_lex_t lex;
	rr_pb_tok_t t;
	const char *src = "ab\n  @ cd";

	rr_pb_lex_init(&lex, src, strlen(src));
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_OK);
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_ERR_CHAR);
	CHECK(lex.err_line == 2 && lex.err_col == 3);
	CHECK(rr_pb_lex_next(&lex, &t) == RR_PB_ERR_CHAR);
	CHECK(strcmp(rr_pb_err_text(RR_PB_ERR_CHAR), "unexpected character") == 0);

	CHECK(first_error("a\0b", 3) == RR_PB_ERR_CHAR);
	CHECK(lex_err("\xC3\xA9") == RR_PB_ERR_CHAR);
	CHECK(lex_err("a // \xC3\xA9 ok\n b") == RR_PB_OK);
	return 0;
}

static int test_random(void)
{
	static const char alphabet[] = "ab_09.xXeE+-\"'\\/* \n\t;={}[]()<>,:@\x80";
	unsigned state = 12345;

	for (int iter = 0; iter < 20000; iter++) {
		char buf[64];
		size_t len = 0;

		state = state * 1103515245u + 12345u;
		len = (state >> 16) % sizeof(buf);

		for (size_t i = 0; i < len; i++) {
			state = state * 1103515245u + 12345u;
			buf[i] = alphabet[(state >> 16) % (sizeof(alphabet) - 1)];
		}

		rr_pb_lex_t lex;
		rr_pb_tok_t t;
		size_t steps = 0;
		rr_pb_err_t err;

		rr_pb_lex_init(&lex, buf, len);

		do {
			size_t before = lex.pos;

			err = rr_pb_lex_next(&lex, &t);
			steps++;
			CHECK(steps <= len + 2);
			CHECK(err != RR_PB_OK || t.kind == RR_PB_TOK_EOF || lex.pos > before);
			CHECK(lex.pos <= len);
		} while (err == RR_PB_OK && t.kind != RR_PB_TOK_EOF);
	}

	return 0;
}

static int test_long(void)
{
	size_t n = 256 * 1024;
	char *buf = malloc(n);
	rr_pb_lex_t lex;
	rr_pb_tok_t t;
	size_t count = 0;

	CHECK(buf != NULL);

	for (size_t i = 0; i < n; i++) {
		buf[i] = (i % 2 == 0) ? 'a' : ' ';
	}

	rr_pb_lex_init(&lex, buf, n);

	while (rr_pb_lex_next(&lex, &t) == RR_PB_OK && t.kind != RR_PB_TOK_EOF) {
		count++;
	}

	CHECK(count == n / 2);

	memset(buf, 'a', n);
	buf[0] = '/';
	buf[1] = '*';
	CHECK(first_error(buf, n) == RR_PB_ERR_COMMENT);
	free(buf);
	return 0;
}

int main(void)
{
	return test_tokens() || test_comments() || test_numbers() || test_strings() || test_errors() ||
	       test_random() || test_long();
}
