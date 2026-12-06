/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "rr_protobuf_parse_internal.h"

bool rr_pb_p_eq(const char *text, size_t len, const char *literal)
{
	size_t i = 0;

	for (; i < len; i++) {
		if (literal[i] == '\0' || text[i] != literal[i]) {
			return false;
		}
	}

	return literal[i] == '\0';
}

rr_pb_perr_t rr_pb_p_fail(rr_pb_parser_t *p, rr_pb_perr_t code, const char *text)
{
	if (p->err->code == RR_PB_PERR_OK) {
		p->err->code = code;
		p->err->line = p->tok.line;
		p->err->col = p->tok.col;
		p->err->text = text;
	}

	return code;
}

rr_pb_perr_t rr_pb_p_advance(rr_pb_parser_t *p)
{
	p->prev_end = p->tok.text + p->tok.len + (p->tok.kind == RR_PB_TOK_STRING ? 1 : 0);

	rr_pb_err_t e = rr_pb_lex_next(&p->lex, &p->tok);

	if (e != RR_PB_OK) {
		if (p->err->code == RR_PB_PERR_OK) {
			p->err->code = RR_PB_PERR_LEX;
			p->err->line = p->lex.err_line;
			p->err->col = p->lex.err_col;
			p->err->text = rr_pb_err_text(e);
		}

		return RR_PB_PERR_LEX;
	}

	return RR_PB_PERR_OK;
}

void *rr_pb_p_new(rr_pb_parser_t *p, size_t size)
{
	void *node = p->alloc->alloc(p->alloc->ctx, size);

	if (node == NULL) {
		rr_pb_p_fail(p, RR_PB_PERR_NOMEM, "out of memory");
		return NULL;
	}

	memset(node, 0, size);
	return node;
}

bool rr_pb_p_is_sym(const rr_pb_parser_t *p, char ch)
{
	return p->tok.kind == RR_PB_TOK_SYMBOL && p->tok.symbol == ch;
}

bool rr_pb_p_is_word(const rr_pb_parser_t *p, const char *word)
{
	return p->tok.kind == RR_PB_TOK_IDENT && rr_pb_p_eq(p->tok.text, p->tok.len, word);
}

bool rr_pb_p_peek_sym(const rr_pb_parser_t *p, char ch)
{
	rr_pb_lex_t copy = p->lex;
	rr_pb_tok_t t;

	return rr_pb_lex_next(&copy, &t) == RR_PB_OK && t.kind == RR_PB_TOK_SYMBOL && t.symbol == ch;
}

rr_pb_perr_t rr_pb_p_expect_sym(rr_pb_parser_t *p, char ch, const char *text)
{
	if (!rr_pb_p_is_sym(p, ch)) {
		return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, text);
	}

	return rr_pb_p_advance(p);
}

rr_pb_perr_t rr_pb_p_ident(rr_pb_parser_t *p, rr_pb_str_t *out)
{
	if (p->tok.kind != RR_PB_TOK_IDENT) {
		return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "expected a name");
	}

	out->text = p->tok.text;
	out->len = p->tok.len;
	return rr_pb_p_advance(p);
}

rr_pb_perr_t rr_pb_p_uint(rr_pb_parser_t *p, uint64_t max, uint32_t *out)
{
	if (p->tok.kind != RR_PB_TOK_INT) {
		return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "expected a number");
	}

	if (p->tok.value > max) {
		return rr_pb_p_fail(p, RR_PB_PERR_NUMBER, "number out of range");
	}

	*out = (uint32_t) p->tok.value;
	return rr_pb_p_advance(p);
}

static bool touches(const rr_pb_parser_t *p)
{
	return p->tok.text == p->prev_end;
}

rr_pb_perr_t rr_pb_p_dotted(rr_pb_parser_t *p, bool leading_dot, rr_pb_str_t *out)
{
	const char *start = p->tok.text;

	if (leading_dot && rr_pb_p_is_sym(p, '.')) {
		RR_PB_TRY(rr_pb_p_advance(p));

		if (!touches(p)) {
			return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "no space is allowed inside a name");
		}
	}

	for (;;) {
		if (p->tok.kind != RR_PB_TOK_IDENT) {
			return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "expected a name");
		}

		RR_PB_TRY(rr_pb_p_advance(p));

		if (!rr_pb_p_is_sym(p, '.') || !touches(p)) {
			break;
		}

		RR_PB_TRY(rr_pb_p_advance(p));

		if (!touches(p)) {
			return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "no space is allowed inside a name");
		}
	}

	out->text = start;
	out->len = (size_t) (p->prev_end - start);
	return RR_PB_PERR_OK;
}

static rr_pb_perr_t parse_syntax(rr_pb_parser_t *p)
{
	if (!rr_pb_p_is_word(p, "syntax")) {
		return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "the file must start with syntax = \"proto3\";");
	}

	RR_PB_TRY(rr_pb_p_advance(p));
	RR_PB_TRY(rr_pb_p_expect_sym(p, '=', "expected '=' after syntax"));

	if (p->tok.kind != RR_PB_TOK_STRING) {
		return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "expected the string \"proto3\"");
	}

	if (rr_pb_p_eq(p->tok.text, p->tok.len, "proto2")) {
		return rr_pb_p_fail(p, RR_PB_PERR_UNSUPPORTED, "proto2 is not supported");
	}

	if (!rr_pb_p_eq(p->tok.text, p->tok.len, "proto3")) {
		return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "only proto3 is supported");
	}

	RR_PB_TRY(rr_pb_p_advance(p));
	return rr_pb_p_expect_sym(p, ';', "expected ';'");
}

static rr_pb_perr_t parse_package(rr_pb_parser_t *p, rr_pb_file_t *f)
{
	if (f->package.len != 0) {
		return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "package is declared twice");
	}

	RR_PB_TRY(rr_pb_p_advance(p));
	RR_PB_TRY(rr_pb_p_dotted(p, false, &f->package));
	return rr_pb_p_expect_sym(p, ';', "expected ';'");
}

static rr_pb_perr_t parse_import(rr_pb_parser_t *p, rr_pb_file_t *f)
{
	rr_pb_import_t *imp = rr_pb_p_new(p, sizeof(*imp));

	if (imp == NULL) {
		return RR_PB_PERR_NOMEM;
	}

	imp->line = p->tok.line;
	imp->col = p->tok.col;
	RR_PB_TRY(rr_pb_p_advance(p));

	if (rr_pb_p_is_word(p, "weak")) {
		return rr_pb_p_fail(p, RR_PB_PERR_UNSUPPORTED, "import weak is not supported");
	}

	if (rr_pb_p_is_word(p, "public")) {
		imp->is_public = true;
		RR_PB_TRY(rr_pb_p_advance(p));
	}

	if (p->tok.kind != RR_PB_TOK_STRING || p->tok.len == 0 || p->tok.has_escape) {
		return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "expected an import path without escapes");
	}

	imp->path.text = p->tok.text;
	imp->path.len = p->tok.len;
	RR_PB_APPEND(f->imports, f->imports_tail, imp);
	RR_PB_TRY(rr_pb_p_advance(p));
	return rr_pb_p_expect_sym(p, ';', "expected ';'");
}

static rr_pb_perr_t parse_statement(rr_pb_parser_t *p, rr_pb_file_t *f)
{
	if (rr_pb_p_is_sym(p, ';')) {
		return rr_pb_p_advance(p);
	}

	if (rr_pb_p_is_word(p, "package")) {
		return parse_package(p, f);
	}

	if (rr_pb_p_is_word(p, "import")) {
		return parse_import(p, f);
	}

	if (rr_pb_p_is_word(p, "option")) {
		return rr_pb_p_option_stmt(p, &f->options);
	}

	if (rr_pb_p_is_word(p, "message")) {
		rr_pb_msg_t *m = NULL;

		RR_PB_TRY(rr_pb_p_message(p, 1, &m));
		RR_PB_APPEND(f->msgs, f->msgs_tail, m);
		return RR_PB_PERR_OK;
	}

	if (rr_pb_p_is_word(p, "enum")) {
		rr_pb_enum_t *e = NULL;

		RR_PB_TRY(rr_pb_p_enum(p, &e));
		RR_PB_APPEND(f->enums, f->enums_tail, e);
		return RR_PB_PERR_OK;
	}

	if (rr_pb_p_is_word(p, "service") || rr_pb_p_is_word(p, "extend")) {
		return rr_pb_p_fail(p, RR_PB_PERR_UNSUPPORTED, "service and extend are not supported");
	}

	return rr_pb_p_fail(p, RR_PB_PERR_SYNTAX, "unexpected token");
}

static rr_pb_perr_t parse_file(rr_pb_parser_t *p, rr_pb_file_t *f)
{
	RR_PB_TRY(rr_pb_p_advance(p));
	RR_PB_TRY(parse_syntax(p));

	while (p->tok.kind != RR_PB_TOK_EOF) {
		RR_PB_TRY(parse_statement(p, f));
	}

	return RR_PB_PERR_OK;
}

rr_pb_perr_t rr_pb_parse(const rr_pb_alloc_t *alloc, const char *src, size_t len,
                         rr_pb_file_t **out, rr_pb_error_t *err)
{
	rr_pb_parser_t p;

	if (src == NULL) {
		src = "";
		len = 0;
	}

	err->code = RR_PB_PERR_OK;
	err->line = 0;
	err->col = 0;
	err->text = "ok";
	err->file = 0;
	err->subject.text = NULL;
	err->subject.len = 0;
	*out = NULL;

	p.alloc = alloc;
	p.err = err;
	p.tok = (rr_pb_tok_t) {.kind = RR_PB_TOK_EOF, .text = src};
	p.prev_end = src;
	rr_pb_lex_init(&p.lex, src, len);

	rr_pb_file_t *file = rr_pb_p_new(&p, sizeof(*file));

	if (file == NULL) {
		return err->code;
	}

	if (parse_file(&p, file) != RR_PB_PERR_OK) {
		return err->code;
	}

	*out = file;
	return RR_PB_PERR_OK;
}
