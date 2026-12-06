/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_LEX_H
#define RR_PROTOBUF_LEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The lexer of the proto3 subset. It reads one buffer, never allocates and calls no libc function.
 * One owner thread. Every byte is read once, so the time is linear in the input.
 */

typedef enum {
	RR_PB_OK = 0,
	RR_PB_ERR_CHAR,    /* a byte that is not part of any token */
	RR_PB_ERR_STRING,  /* no closing quote, a line break or a NUL byte in the string */
	RR_PB_ERR_ESCAPE,  /* an escape that proto3 does not define */
	RR_PB_ERR_COMMENT, /* a block comment with no end */
	RR_PB_ERR_NUMBER   /* a number that is malformed or does not fit 64 bits */
} rr_pb_err_t;

typedef enum {
	RR_PB_TOK_EOF,
	RR_PB_TOK_IDENT,
	RR_PB_TOK_INT,
	RR_PB_TOK_FLOAT,
	RR_PB_TOK_STRING,
	RR_PB_TOK_SYMBOL
} rr_pb_tok_kind_t;

/*
 * text and len point into the input. A string has the text between the quotes, with the escapes
 * as written; has_escape tells whether it has one. An integer sets value. A symbol sets symbol.
 */
typedef struct {
	rr_pb_tok_kind_t kind;
	const char *text;
	size_t len;
	uint64_t value;
	uint32_t line; /* of the first byte, from 1 */
	uint32_t col;  /* of the first byte, in bytes, from 1 */
	char symbol;
	bool has_escape;
} rr_pb_tok_t;

typedef struct {
	const char *src;
	size_t len;
	size_t pos;
	uint32_t line;
	uint32_t col;
	rr_pb_err_t err;
	uint32_t err_line;
	uint32_t err_col;
} rr_pb_lex_t;

/* The input must stay valid while the lexer is in use. */
void rr_pb_lex_init(rr_pb_lex_t *lex, const char *src, size_t len);

/*
 * Read the next token. It returns RR_PB_OK, or the error, which sets err_line and err_col and
 * stays the same on every later call. At the end of the input the token has the kind EOF.
 */
rr_pb_err_t rr_pb_lex_next(rr_pb_lex_t *lex, rr_pb_tok_t *tok);

const char *rr_pb_err_text(rr_pb_err_t err);

#endif
