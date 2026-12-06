/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_PARSE_INTERNAL_H
#define RR_PROTOBUF_PARSE_INTERNAL_H

#include "rr_protobuf_lex.h"
#include "rr_protobuf_limits.h"
#include "rr_protobuf_parse.h"

typedef struct {
	rr_pb_lex_t lex;
	rr_pb_tok_t tok;      /* the current token */
	const char *prev_end; /* the end in the source of the token before the current one */
	const rr_pb_alloc_t *alloc;
	rr_pb_error_t *err;
} rr_pb_parser_t;

#define RR_PB_TRY(expr)                                                                            \
	do {                                                                                           \
		rr_pb_perr_t try_rc_ = (expr);                                                             \
		if (try_rc_ != RR_PB_PERR_OK) {                                                            \
			return try_rc_;                                                                        \
		}                                                                                          \
	} while (0)

#define RR_PB_APPEND(head, tail, node)                                                             \
	do {                                                                                           \
		if ((tail) != NULL) {                                                                      \
			(tail)->next = (node);                                                                 \
		} else {                                                                                   \
			(head) = (node);                                                                       \
		}                                                                                          \
		(tail) = (node);                                                                           \
	} while (0)

/* Records the first error at the current token and returns code. */
rr_pb_perr_t rr_pb_p_fail(rr_pb_parser_t *p, rr_pb_perr_t code, const char *text);
rr_pb_perr_t rr_pb_p_advance(rr_pb_parser_t *p);

/* A cleared node, or NULL after it records RR_PB_PERR_NOMEM. */
void *rr_pb_p_new(rr_pb_parser_t *p, size_t size);

bool rr_pb_p_eq(const char *text, size_t len, const char *literal);
bool rr_pb_p_is_sym(const rr_pb_parser_t *p, char ch);
bool rr_pb_p_is_word(const rr_pb_parser_t *p, const char *word);
bool rr_pb_p_peek_sym(const rr_pb_parser_t *p, char ch);
rr_pb_perr_t rr_pb_p_expect_sym(rr_pb_parser_t *p, char ch, const char *text);
rr_pb_perr_t rr_pb_p_ident(rr_pb_parser_t *p, rr_pb_str_t *out);
rr_pb_perr_t rr_pb_p_uint(rr_pb_parser_t *p, uint64_t max, uint32_t *out);
rr_pb_perr_t rr_pb_p_dotted(rr_pb_parser_t *p, bool leading_dot, rr_pb_str_t *out);

/* The current token is the word option, or the [ of a list. */
rr_pb_perr_t rr_pb_p_option_stmt(rr_pb_parser_t *p, rr_pb_options_t *list);
rr_pb_perr_t rr_pb_p_option_list(rr_pb_parser_t *p, rr_pb_options_t *list);

/* The current token is the word reserved. Numbers must be from min to max. */
rr_pb_perr_t rr_pb_p_reserved(rr_pb_parser_t *p, rr_pb_reserved_t *r, uint32_t min, uint32_t max);

/* The current token is the word enum or message. */
rr_pb_perr_t rr_pb_p_enum(rr_pb_parser_t *p, rr_pb_enum_t **out);
rr_pb_perr_t rr_pb_p_message(rr_pb_parser_t *p, unsigned depth, rr_pb_msg_t **out);

#endif
