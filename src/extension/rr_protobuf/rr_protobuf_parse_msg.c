/* SPDX-License-Identifier: AGPL-3.0-only */

#include "rr_protobuf_parse_internal.h"

typedef struct {
	const char *name;
	rr_pb_type_t type;
	bool map_key; /* allowed as the key of a map */
} scalar_t;

static const scalar_t scalars[] = {
    {"double", RR_PB_T_DOUBLE, false},    {"float", RR_PB_T_FLOAT, false},
    {"int32", RR_PB_T_INT32, true},       {"int64", RR_PB_T_INT64, true},
    {"uint32", RR_PB_T_UINT32, true},     {"uint64", RR_PB_T_UINT64, true},
    {"sint32", RR_PB_T_SINT32, true},     {"sint64", RR_PB_T_SINT64, true},
    {"fixed32", RR_PB_T_FIXED32, true},   {"fixed64", RR_PB_T_FIXED64, true},
    {"sfixed32", RR_PB_T_SFIXED32, true}, {"sfixed64", RR_PB_T_SFIXED64, true},
    {"bool", RR_PB_T_BOOL, true},         {"string", RR_PB_T_STRING, true},
    {"bytes", RR_PB_T_BYTES, false},
};

static const scalar_t *find_scalar(const rr_pb_parser_t *p)
{
	if (p->tok.kind != RR_PB_TOK_IDENT) {
		return NULL;
	}

	for (size_t i = 0; i < sizeof(scalars) / sizeof(scalars[0]); i++) {
		if (rr_pb_p_eq(p->tok.text, p->tok.len, scalars[i].name)) {
			return &scalars[i];
		}
	}

	return NULL;
}

static rr_pb_perr_t parse_type(rr_pb_parser_t *p, rr_pb_type_t *type, rr_pb_str_t *name)
{
	const scalar_t *s = find_scalar(p);

	if (s != NULL) {
		*type = s->type;
		return rr_pb_p_advance(p);
	}

	if (rr_pb_p_is_word(p, "group")) {
		return rr_pb_p_fail(p, RR_PB_PERR_UNSUPPORTED, "groups are not supported");
	}

	*type = RR_PB_T_NAMED;
	return rr_pb_p_dotted(p, true, name);
}

static rr_pb_perr_t parse_map_type(rr_pb_parser_t *p, rr_pb_field_t *f)
{
	RR_PB_TRY(rr_pb_p_advance(p));
	RR_PB_TRY(rr_pb_p_expect_sym(p, '<', "expected '<'"));

	const scalar_t *key = find_scalar(p);

	if (key == NULL || !key->map_key) {
		return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "invalid map key type");
	}

	f->key_type = key->type;
	RR_PB_TRY(rr_pb_p_advance(p));
	RR_PB_TRY(rr_pb_p_expect_sym(p, ',', "expected ','"));
	RR_PB_TRY(parse_type(p, &f->value_type, &f->value_name));
	f->type = RR_PB_T_MAP;
	return rr_pb_p_expect_sym(p, '>', "expected '>'");
}

static rr_pb_perr_t parse_field(rr_pb_parser_t *p, rr_pb_msg_t *m, int32_t oneof)
{
	if (m->field_count >= RR_PB_MAX_FIELDS) {
		return rr_pb_p_fail(p, RR_PB_PERR_LIMIT, "too many fields in a message");
	}

	rr_pb_field_t *f = rr_pb_p_new(p, sizeof(*f));

	if (f == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	f->oneof = oneof;
	f->line = p->tok.line;
	f->col = p->tok.col;

	if (rr_pb_p_is_word(p, "repeated") || rr_pb_p_is_word(p, "optional")) {
		if (oneof >= 0) {
			return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "a oneof member has no label");
		}

		f->label = rr_pb_p_is_word(p, "repeated") ? RR_PB_LABEL_REPEATED : RR_PB_LABEL_OPTIONAL;
		RR_PB_TRY(rr_pb_p_advance(p));
	}

	if (rr_pb_p_is_word(p, "map") && rr_pb_p_peek_sym(p, '<')) {
		if (f->label != RR_PB_LABEL_SINGULAR || oneof >= 0) {
			return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX,
			                    "a map field has no label and is no oneof member");
		}

		RR_PB_TRY(parse_map_type(p, f));
	} else {
		RR_PB_TRY(parse_type(p, &f->type, &f->type_name));
	}

	RR_PB_TRY(rr_pb_p_ident(p, &f->name));
	RR_PB_TRY(rr_pb_p_expect_sym(p, '=', "expected '=' after a field name"));
	RR_PB_TRY(rr_pb_p_uint(p, RR_PB_MAX_FIELD_NUMBER, &f->number));

	if (f->number == 0) {
		return rr_pb_p_fail(p, RR_PB_PERR_NUMBER, "field numbers start at 1");
	}

	if (rr_pb_p_is_sym(p, '[')) {
		RR_PB_TRY(rr_pb_p_option_list(p, &f->options));
	}

	RR_PB_TRY(rr_pb_p_expect_sym(p, ';', "expected ';'"));
	RR_PB_APPEND(m->fields, m->fields_tail, f);
	m->field_count++;
	return RR_PB_PERR_OK;
}

static rr_pb_perr_t parse_oneof(rr_pb_parser_t *p, rr_pb_msg_t *m)
{
	if (m->oneof_count >= RR_PB_MAX_ONEOFS) {
		return rr_pb_p_fail(p, RR_PB_PERR_LIMIT, "too many oneofs in a message");
	}

	rr_pb_oneof_t *o = rr_pb_p_new(p, sizeof(*o));

	if (o == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	RR_PB_TRY(rr_pb_p_advance(p));
	o->line = p->tok.line;
	o->col = p->tok.col;
	RR_PB_TRY(rr_pb_p_ident(p, &o->name));
	RR_PB_TRY(rr_pb_p_expect_sym(p, '{', "expected '{'"));

	int32_t index = (int32_t) m->oneof_count;
	uint32_t before = m->field_count;

	RR_PB_APPEND(m->oneofs, m->oneofs_tail, o);
	m->oneof_count++;

	while (!rr_pb_p_is_sym(p, '}')) {
		if (p->tok.kind == RR_PB_TOK_EOF) {
			return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "unexpected end of file");
		}

		if (rr_pb_p_is_sym(p, ';')) {
			RR_PB_TRY(rr_pb_p_advance(p));
		} else if (rr_pb_p_is_word(p, "option")) {
			RR_PB_TRY(rr_pb_p_option_stmt(p, &o->options));
		} else {
			RR_PB_TRY(parse_field(p, m, index));
		}
	}

	if (m->field_count == before) {
		return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "a oneof needs at least one field");
	}

	return rr_pb_p_advance(p);
}

static bool is_unsupported_word(const rr_pb_parser_t *p)
{
	return rr_pb_p_is_word(p, "required") || rr_pb_p_is_word(p, "extensions") ||
	       rr_pb_p_is_word(p, "extend");
}

static rr_pb_perr_t parse_item(rr_pb_parser_t *p, unsigned depth, rr_pb_msg_t *m)
{
	if (rr_pb_p_is_sym(p, ';')) {
		return rr_pb_p_advance(p);
	}

	if (rr_pb_p_is_word(p, "message")) {
		rr_pb_msg_t *child = NULL;

		RR_PB_TRY(rr_pb_p_message(p, depth + 1, &child));
		RR_PB_APPEND(m->msgs, m->msgs_tail, child);
		return RR_PB_PERR_OK;
	}

	if (rr_pb_p_is_word(p, "enum")) {
		rr_pb_enum_t *e = NULL;

		RR_PB_TRY(rr_pb_p_enum(p, &e));
		RR_PB_APPEND(m->enums, m->enums_tail, e);
		return RR_PB_PERR_OK;
	}

	if (rr_pb_p_is_word(p, "oneof")) {
		return parse_oneof(p, m);
	}

	if (rr_pb_p_is_word(p, "option")) {
		return rr_pb_p_option_stmt(p, &m->options);
	}

	if (rr_pb_p_is_word(p, "reserved")) {
		return rr_pb_p_reserved(p, &m->reserved, 1, RR_PB_MAX_FIELD_NUMBER);
	}

	if (is_unsupported_word(p)) {
		return rr_pb_p_fail(p, RR_PB_PERR_UNSUPPORTED,
		                    "required, extensions and extend are not supported");
	}

	return parse_field(p, m, -1);
}

rr_pb_perr_t rr_pb_p_message(rr_pb_parser_t *p, unsigned depth, rr_pb_msg_t **out)
{
	if (depth > RR_PB_MAX_NEST) {
		return rr_pb_p_fail(p, RR_PB_PERR_LIMIT, "messages are nested too deep");
	}

	rr_pb_msg_t *m = rr_pb_p_new(p, sizeof(*m));

	if (m == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	RR_PB_TRY(rr_pb_p_advance(p));
	m->line = p->tok.line;
	m->col = p->tok.col;
	RR_PB_TRY(rr_pb_p_ident(p, &m->name));
	RR_PB_TRY(rr_pb_p_expect_sym(p, '{', "expected '{'"));

	while (!rr_pb_p_is_sym(p, '}')) {
		if (p->tok.kind == RR_PB_TOK_EOF) {
			return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "unexpected end of file");
		}

		RR_PB_TRY(parse_item(p, depth, m));
	}

	RR_PB_TRY(rr_pb_p_advance(p));
	*out = m;
	return RR_PB_PERR_OK;
}
