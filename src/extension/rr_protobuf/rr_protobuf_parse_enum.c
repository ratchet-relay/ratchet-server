/* SPDX-License-Identifier: AGPL-3.0-only */

#include "rr_protobuf_parse_internal.h"

static rr_pb_perr_t parse_value(rr_pb_parser_t *p, rr_pb_enum_t *e)
{
	if (e->value_count >= RR_PB_MAX_ENUM_VALUES) {
		return rr_pb_p_fail(p, RR_PB_PERR_LIMIT, "too many values in an enum");
	}

	rr_pb_enum_value_t *v = rr_pb_p_new(p, sizeof(*v));

	if (v == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	v->line = p->tok.line;
	v->col = p->tok.col;
	RR_PB_TRY(rr_pb_p_ident(p, &v->name));
	RR_PB_TRY(rr_pb_p_expect_sym(p, '=', "expected '=' after an enum value name"));

	if (rr_pb_p_is_sym(p, '-')) {
		return rr_pb_p_fail(p, RR_PB_PERR_NUMBER, "negative enum numbers are not supported");
	}

	RR_PB_TRY(rr_pb_p_uint(p, RR_PB_MAX_ENUM_NUMBER, &v->number));

	if (rr_pb_p_is_sym(p, '[')) {
		RR_PB_TRY(rr_pb_p_option_list(p, &v->options));
	}

	RR_PB_TRY(rr_pb_p_expect_sym(p, ';', "expected ';'"));
	RR_PB_APPEND(e->values, e->values_tail, v);
	e->value_count++;
	return RR_PB_PERR_OK;
}

static rr_pb_perr_t parse_item(rr_pb_parser_t *p, rr_pb_enum_t *e)
{
	if (rr_pb_p_is_sym(p, ';')) {
		return rr_pb_p_advance(p);
	}

	if (rr_pb_p_is_word(p, "option") && !rr_pb_p_peek_sym(p, '=')) {
		return rr_pb_p_option_stmt(p, &e->options);
	}

	if (rr_pb_p_is_word(p, "reserved") && !rr_pb_p_peek_sym(p, '=')) {
		return rr_pb_p_reserved(p, &e->reserved, 0, RR_PB_MAX_ENUM_NUMBER);
	}

	return parse_value(p, e);
}

rr_pb_perr_t rr_pb_p_enum(rr_pb_parser_t *p, rr_pb_enum_t **out)
{
	rr_pb_enum_t *e = rr_pb_p_new(p, sizeof(*e));

	if (e == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	RR_PB_TRY(rr_pb_p_advance(p));
	e->line = p->tok.line;
	e->col = p->tok.col;
	RR_PB_TRY(rr_pb_p_ident(p, &e->name));
	RR_PB_TRY(rr_pb_p_expect_sym(p, '{', "expected '{'"));

	while (!rr_pb_p_is_sym(p, '}')) {
		if (p->tok.kind == RR_PB_TOK_EOF) {
			return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "unexpected end of file");
		}

		RR_PB_TRY(parse_item(p, e));
	}

	RR_PB_TRY(rr_pb_p_advance(p));
	*out = e;
	return RR_PB_PERR_OK;
}
