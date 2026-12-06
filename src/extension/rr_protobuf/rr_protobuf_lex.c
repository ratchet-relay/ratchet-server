/* SPDX-License-Identifier: AGPL-3.0-only */

#include "rr_protobuf_lex.h"

void rr_pb_lex_init(rr_pb_lex_t *lex, const char *src, size_t len)
{
	lex->src = src;
	lex->len = len;
	lex->pos = 0;
	lex->line = 1;
	lex->col = 1;
	lex->err = RR_PB_OK;
	lex->err_line = 0;
	lex->err_col = 0;
}

const char *rr_pb_err_text(rr_pb_err_t err)
{
	switch (err) {
		case RR_PB_OK:
			return "ok";
		case RR_PB_ERR_CHAR:
			return "unexpected character";
		case RR_PB_ERR_STRING:
			return "unterminated string";
		case RR_PB_ERR_ESCAPE:
			return "invalid escape in string";
		case RR_PB_ERR_COMMENT:
			return "unterminated comment";
		case RR_PB_ERR_NUMBER:
			return "invalid number";
	}

	return "unknown error";
}

static int peek(const rr_pb_lex_t *lex, size_t off)
{
	if (lex->len - lex->pos <= off) {
		return -1;
	}

	return (unsigned char) lex->src[lex->pos + off];
}

static int adv(rr_pb_lex_t *lex)
{
	int c = peek(lex, 0);

	if (c < 0) {
		return c;
	}

	lex->pos++;

	if (c == '\n') {
		lex->line++;
		lex->col = 1;
	} else {
		lex->col++;
	}

	return c;
}

static rr_pb_err_t fail(rr_pb_lex_t *lex, rr_pb_err_t err, uint32_t line, uint32_t col)
{
	lex->err = err;
	lex->err_line = line;
	lex->err_col = col;
	return err;
}

static bool is_digit(int c)
{
	return c >= '0' && c <= '9';
}

static bool is_hex(int c)
{
	return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static uint64_t hex_value(int c)
{
	if (is_digit(c)) {
		return (uint64_t) (c - '0');
	}

	int lower = c | 0x20;

	return (uint64_t) lower - (uint64_t) 'a' + 10;
}

static bool is_ident_start(int c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_ident_char(int c)
{
	return is_ident_start(c) || is_digit(c);
}

static bool is_symbol(int c)
{
	switch (c) {
		case '=':
		case ';':
		case ',':
		case '.':
		case ':':
		case '(':
		case ')':
		case '[':
		case ']':
		case '{':
		case '}':
		case '<':
		case '>':
		case '-':
		case '+':
			return true;
		default:
			return false;
	}
}

static bool is_space(int c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

static rr_pb_err_t skip_trivia(rr_pb_lex_t *lex)
{
	for (;;) {
		int c = peek(lex, 0);

		if (is_space(c)) {
			adv(lex);
			continue;
		}

		if (c != '/') {
			return RR_PB_OK;
		}

		int next = peek(lex, 1);

		if (next == '/') {
			while (peek(lex, 0) >= 0 && peek(lex, 0) != '\n') {
				adv(lex);
			}

			continue;
		}

		if (next != '*') {
			return RR_PB_OK;
		}

		uint32_t line = lex->line;
		uint32_t col = lex->col;

		adv(lex);
		adv(lex);

		while (peek(lex, 0) != '*' || peek(lex, 1) != '/') {
			if (adv(lex) < 0) {
				return fail(lex, RR_PB_ERR_COMMENT, line, col);
			}
		}

		adv(lex);
		adv(lex);
	}
}

static rr_pb_err_t lex_ident(rr_pb_lex_t *lex, rr_pb_tok_t *tok)
{
	size_t start = lex->pos;

	while (is_ident_char(peek(lex, 0))) {
		adv(lex);
	}

	tok->kind = RR_PB_TOK_IDENT;
	tok->text = lex->src + start;
	tok->len = lex->pos - start;
	return RR_PB_OK;
}

static rr_pb_err_t lex_number(rr_pb_lex_t *lex, rr_pb_tok_t *tok)
{
	size_t start = lex->pos;
	uint32_t line = lex->line;
	uint32_t col = lex->col;
	bool is_float = false;
	bool overflow = false;
	bool bad_octal = false;
	uint64_t value = 0;

	if (peek(lex, 0) == '0' && (peek(lex, 1) == 'x' || peek(lex, 1) == 'X')) {
		adv(lex);
		adv(lex);

		if (!is_hex(peek(lex, 0))) {
			return fail(lex, RR_PB_ERR_NUMBER, line, col);
		}

		while (is_hex(peek(lex, 0))) {
			if (value > (UINT64_MAX >> 4)) {
				overflow = true;
			}

			value = (value << 4) | hex_value(adv(lex));
		}
	} else {
		uint64_t base = peek(lex, 0) == '0' ? 8 : 10;

		while (is_digit(peek(lex, 0))) {
			uint64_t digit = (uint64_t) (adv(lex) - '0');

			if (digit >= base) {
				bad_octal = true;
			}

			if (value > (UINT64_MAX - digit) / base) {
				overflow = true;
			}

			value = value * base + digit;
		}

		if (peek(lex, 0) == '.') {
			is_float = true;
			adv(lex);

			while (is_digit(peek(lex, 0))) {
				adv(lex);
			}
		}

		if (peek(lex, 0) == 'e' || peek(lex, 0) == 'E') {
			is_float = true;
			adv(lex);

			if (peek(lex, 0) == '+' || peek(lex, 0) == '-') {
				adv(lex);
			}

			if (!is_digit(peek(lex, 0))) {
				return fail(lex, RR_PB_ERR_NUMBER, line, col);
			}

			while (is_digit(peek(lex, 0))) {
				adv(lex);
			}
		}
	}

	if (is_ident_char(peek(lex, 0)) || (!is_float && (overflow || bad_octal))) {
		return fail(lex, RR_PB_ERR_NUMBER, line, col);
	}

	tok->kind = is_float ? RR_PB_TOK_FLOAT : RR_PB_TOK_INT;
	tok->text = lex->src + start;
	tok->len = lex->pos - start;
	tok->value = is_float ? 0 : value;
	return RR_PB_OK;
}

static bool skip_digits(rr_pb_lex_t *lex, size_t min, size_t max, bool (*ok)(int))
{
	size_t n = 0;

	while (n < max && ok(peek(lex, 0))) {
		adv(lex);
		n++;
	}

	return n >= min;
}

static bool is_octal(int c)
{
	return c >= '0' && c <= '7';
}

/* The backslash is read. */
static bool skip_escape(rr_pb_lex_t *lex)
{
	int c = peek(lex, 0);

	switch (c) {
		case 'x':
		case 'X':
			adv(lex);
			return skip_digits(lex, 1, 2, is_hex);
		case 'u':
			adv(lex);
			return skip_digits(lex, 4, 4, is_hex);
		case 'U':
			adv(lex);
			return skip_digits(lex, 8, 8, is_hex);
		case 'a':
		case 'b':
		case 'f':
		case 'n':
		case 'r':
		case 't':
		case 'v':
		case '\\':
		case '\'':
		case '"':
		case '?':
			adv(lex);
			return true;
		default:
			break;
	}

	if (is_octal(c)) {
		return skip_digits(lex, 1, 3, is_octal);
	}

	return false;
}

static rr_pb_err_t lex_string(rr_pb_lex_t *lex, rr_pb_tok_t *tok)
{
	uint32_t line = lex->line;
	uint32_t col = lex->col;
	int quote = adv(lex);
	size_t start = lex->pos;
	bool has_escape = false;

	for (;;) {
		int c = peek(lex, 0);

		if (c < 0 || c == '\n' || c == 0) {
			return fail(lex, RR_PB_ERR_STRING, line, col);
		}

		if (c == quote) {
			break;
		}

		if (c == '\\') {
			uint32_t esc_line = lex->line;
			uint32_t esc_col = lex->col;

			has_escape = true;
			adv(lex);

			if (!skip_escape(lex)) {
				return fail(lex, RR_PB_ERR_ESCAPE, esc_line, esc_col);
			}

			continue;
		}

		adv(lex);
	}

	tok->kind = RR_PB_TOK_STRING;
	tok->text = lex->src + start;
	tok->len = lex->pos - start;
	tok->has_escape = has_escape;
	adv(lex);
	return RR_PB_OK;
}

rr_pb_err_t rr_pb_lex_next(rr_pb_lex_t *lex, rr_pb_tok_t *tok)
{
	if (lex->err != RR_PB_OK) {
		return lex->err;
	}

	rr_pb_err_t err = skip_trivia(lex);

	if (err != RR_PB_OK) {
		return err;
	}

	tok->text = lex->src + lex->pos;
	tok->len = 0;
	tok->value = 0;
	tok->symbol = '\0';
	tok->has_escape = false;
	tok->line = lex->line;
	tok->col = lex->col;

	int c = peek(lex, 0);

	if (c < 0) {
		tok->kind = RR_PB_TOK_EOF;
		return RR_PB_OK;
	}

	if (is_ident_start(c)) {
		return lex_ident(lex, tok);
	}

	if (is_digit(c) || (c == '.' && is_digit(peek(lex, 1)))) {
		return lex_number(lex, tok);
	}

	if (c == '"' || c == '\'') {
		return lex_string(lex, tok);
	}

	if (is_symbol(c)) {
		tok->kind = RR_PB_TOK_SYMBOL;
		tok->symbol = (char) c;
		tok->len = 1;
		adv(lex);
		return RR_PB_OK;
	}

	return fail(lex, RR_PB_ERR_CHAR, lex->line, lex->col);
}
