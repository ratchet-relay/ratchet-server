/* SPDX-License-Identifier: AGPL-3.0-only */

#include "rr_protobuf_parse_internal.h"

static rr_pb_perr_t skip_aggregate(rr_pb_parser_t *p)
{
	unsigned depth = 0;

	do {
		if (rr_pb_p_is_sym(p, '{')) {
			depth++;

			if (depth > RR_PB_MAX_NEST) {
				return rr_pb_p_fail(p, RR_PB_PERR_LIMIT, "an option value is nested too deep");
			}
		} else if (rr_pb_p_is_sym(p, '}')) {
			depth--;
		} else if (p->tok.kind == RR_PB_TOK_EOF) {
			return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "unexpected end of file");
		}

		RR_PB_TRY(rr_pb_p_advance(p));
	} while (depth > 0);

	return RR_PB_PERR_OK;
}

static rr_pb_perr_t option_name(rr_pb_parser_t *p)
{
	rr_pb_str_t ignored;

	if (rr_pb_p_is_sym(p, '(')) {
		RR_PB_TRY(rr_pb_p_advance(p));
		RR_PB_TRY(rr_pb_p_dotted(p, true, &ignored));
		RR_PB_TRY(rr_pb_p_expect_sym(p, ')', "expected ')'"));
	} else {
		RR_PB_TRY(rr_pb_p_ident(p, &ignored));
	}

	while (rr_pb_p_is_sym(p, '.')) {
		RR_PB_TRY(rr_pb_p_advance(p));
		RR_PB_TRY(rr_pb_p_ident(p, &ignored));
	}

	return RR_PB_PERR_OK;
}

static rr_pb_perr_t option_value(rr_pb_parser_t *p)
{
	if (rr_pb_p_is_sym(p, '{')) {
		return skip_aggregate(p);
	}

	if (rr_pb_p_is_sym(p, '-') || rr_pb_p_is_sym(p, '+')) {
		RR_PB_TRY(rr_pb_p_advance(p));

		if (p->tok.kind != RR_PB_TOK_INT && p->tok.kind != RR_PB_TOK_FLOAT &&
		    p->tok.kind != RR_PB_TOK_IDENT) {
			return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "expected a number after the sign");
		}

		return rr_pb_p_advance(p);
	}

	switch (p->tok.kind) {
		case RR_PB_TOK_INT:
		case RR_PB_TOK_FLOAT:
		case RR_PB_TOK_IDENT:
			return rr_pb_p_advance(p);
		case RR_PB_TOK_STRING:
			while (p->tok.kind == RR_PB_TOK_STRING) {
				RR_PB_TRY(rr_pb_p_advance(p));
			}

			return RR_PB_PERR_OK;
		default:
			return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "expected an option value");
	}
}

static rr_pb_perr_t option_body(rr_pb_parser_t *p, rr_pb_options_t *list)
{
	rr_pb_option_t *o = rr_pb_p_new(p, sizeof(*o));

	if (o == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	const char *start = p->tok.text;

	o->line = p->tok.line;
	RR_PB_TRY(option_name(p));
	RR_PB_TRY(rr_pb_p_expect_sym(p, '=', "expected '=' in an option"));
	RR_PB_TRY(option_value(p));
	o->text.text = start;
	o->text.len = (size_t) (p->prev_end - start);
	RR_PB_APPEND(list->head, list->tail, o);
	return RR_PB_PERR_OK;
}

rr_pb_perr_t rr_pb_p_option_stmt(rr_pb_parser_t *p, rr_pb_options_t *list)
{
	RR_PB_TRY(rr_pb_p_advance(p));
	RR_PB_TRY(option_body(p, list));
	return rr_pb_p_expect_sym(p, ';', "expected ';'");
}

rr_pb_perr_t rr_pb_p_option_list(rr_pb_parser_t *p, rr_pb_options_t *list)
{
	RR_PB_TRY(rr_pb_p_advance(p));

	for (;;) {
		RR_PB_TRY(option_body(p, list));

		if (!rr_pb_p_is_sym(p, ',')) {
			break;
		}

		RR_PB_TRY(rr_pb_p_advance(p));
	}

	return rr_pb_p_expect_sym(p, ']', "expected ']'");
}

static rr_pb_perr_t reserved_number(rr_pb_parser_t *p, uint32_t min, uint32_t max, uint32_t *out)
{
	if (p->tok.kind == RR_PB_TOK_INT && p->tok.value < min) {
		return rr_pb_p_fail(p, RR_PB_PERR_NUMBER, "number out of range");
	}

	return rr_pb_p_uint(p, max, out);
}

static rr_pb_perr_t reserved_names(rr_pb_parser_t *p, rr_pb_reserved_t *r)
{
	for (;;) {
		if (p->tok.kind != RR_PB_TOK_STRING || p->tok.len == 0 || p->tok.has_escape) {
			return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "expected a reserved name without escapes");
		}

		rr_pb_name_t *n = rr_pb_p_new(p, sizeof(*n));

		if (n == NULL) {
			return RR_PB_PERR_NOMEM;
		}

		n->name.text = p->tok.text;
		n->name.len = p->tok.len;
		RR_PB_APPEND(r->names, r->names_tail, n);
		RR_PB_TRY(rr_pb_p_advance(p));

		if (!rr_pb_p_is_sym(p, ',')) {
			return RR_PB_PERR_OK;
		}

		RR_PB_TRY(rr_pb_p_advance(p));
	}
}

static rr_pb_perr_t reserved_numbers(rr_pb_parser_t *p, rr_pb_reserved_t *r, uint32_t min,
                                     uint32_t max)
{
	for (;;) {
		rr_pb_range_t *range = rr_pb_p_new(p, sizeof(*range));

		if (range == NULL) {
			return RR_PB_PERR_NOMEM;
		}

		RR_PB_TRY(reserved_number(p, min, max, &range->lo));
		range->hi = range->lo;

		if (rr_pb_p_is_word(p, "to")) {
			RR_PB_TRY(rr_pb_p_advance(p));

			if (rr_pb_p_is_word(p, "max")) {
				range->hi = max;
				RR_PB_TRY(rr_pb_p_advance(p));
			} else {
				RR_PB_TRY(reserved_number(p, min, max, &range->hi));
			}

			if (range->hi < range->lo) {
				return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "a reserved range runs backwards");
			}
		}

		RR_PB_APPEND(r->ranges, r->ranges_tail, range);

		if (!rr_pb_p_is_sym(p, ',')) {
			return RR_PB_PERR_OK;
		}

		RR_PB_TRY(rr_pb_p_advance(p));
	}
}

rr_pb_perr_t rr_pb_p_reserved(rr_pb_parser_t *p, rr_pb_reserved_t *r, uint32_t min, uint32_t max)
{
	RR_PB_TRY(rr_pb_p_advance(p));

	if (p->tok.kind == RR_PB_TOK_STRING) {
		RR_PB_TRY(reserved_names(p, r));
	} else {
		RR_PB_TRY(reserved_numbers(p, r, min, max));
	}

	return rr_pb_p_expect_sym(p, ';', "expected ';'");
}
