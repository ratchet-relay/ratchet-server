/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_PARSE_H
#define RR_PROTOBUF_PARSE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The parser of one proto3 file. It builds a tree from the allocator and never frees: the caller
 * frees the whole allocation at once. Every name and span points into the source, which must stay
 * valid as long as the tree is used. One owner thread.
 */

/* alloc returns memory aligned to 16 bytes, or NULL when full. The parser clears what it gets. */
typedef struct {
	void *ctx;
	void *(*alloc)(void *ctx, size_t size);
} rr_pb_alloc_t;

typedef enum {
	RR_PB_PERR_OK = 0,
	RR_PB_PERR_LEX,         /* the lexer refused the text */
	RR_PB_PERR_SYNTAX,      /* a token that the grammar does not allow here */
	RR_PB_PERR_UNSUPPORTED, /* a proto feature that this schema language leaves out */
	RR_PB_PERR_LIMIT,       /* a limit of the schema language */
	RR_PB_PERR_NUMBER,      /* a number out of its range */
	RR_PB_PERR_NOMEM,
	RR_PB_PERR_IMPORT,     /* compile: an import that is missing, circular or not visible */
	RR_PB_PERR_UNRESOLVED, /* compile: a type name that no type has */
	RR_PB_PERR_DUPLICATE,  /* compile: a name or number used twice, or one that is reserved */
	RR_PB_PERR_SCHEMA,     /* compile: another rule of the schema language */
	RR_PB_PERR_COMPAT      /* merge: a version breaks a compatibility rule */
} rr_pb_perr_t;

typedef struct {
	const char *text;
	size_t len;
} rr_pb_str_t;

typedef struct {
	rr_pb_perr_t code;
	uint32_t line;
	uint32_t col;
	const char *text;    /* a fixed text, never a part of the source */
	uint32_t file;       /* the index of the file in a bundle; 0 for one file */
	rr_pb_str_t subject; /* the name or text the error is about, in the source; may be empty */
} rr_pb_error_t;

typedef enum {
	RR_PB_T_DOUBLE,
	RR_PB_T_FLOAT,
	RR_PB_T_INT32,
	RR_PB_T_INT64,
	RR_PB_T_UINT32,
	RR_PB_T_UINT64,
	RR_PB_T_SINT32,
	RR_PB_T_SINT64,
	RR_PB_T_FIXED32,
	RR_PB_T_FIXED64,
	RR_PB_T_SFIXED32,
	RR_PB_T_SFIXED64,
	RR_PB_T_BOOL,
	RR_PB_T_STRING,
	RR_PB_T_BYTES,
	RR_PB_T_NAMED, /* a message or an enum, by name; the compile step resolves it */
	RR_PB_T_MAP
} rr_pb_type_t;

typedef enum { RR_PB_LABEL_SINGULAR, RR_PB_LABEL_REPEATED, RR_PB_LABEL_OPTIONAL } rr_pb_label_t;

/* An option is kept as the source text from its name to the end of its value. Nothing reads it. */
typedef struct rr_pb_option {
	rr_pb_str_t text;
	uint32_t line;
	struct rr_pb_option *next;
} rr_pb_option_t;

/* The head and tail of a list that the parser builds. */
typedef struct {
	rr_pb_option_t *head;
	rr_pb_option_t *tail;
} rr_pb_options_t;

typedef struct rr_pb_range {
	uint32_t lo;
	uint32_t hi; /* inclusive */
	struct rr_pb_range *next;
} rr_pb_range_t;

typedef struct rr_pb_name {
	rr_pb_str_t name;
	struct rr_pb_name *next;
} rr_pb_name_t;

typedef struct {
	rr_pb_range_t *ranges;
	rr_pb_range_t *ranges_tail;
	rr_pb_name_t *names;
	rr_pb_name_t *names_tail;
} rr_pb_reserved_t;

typedef struct rr_pb_field {
	rr_pb_str_t name;
	rr_pb_type_t type;
	rr_pb_str_t type_name; /* NAMED: the dotted name as written */
	rr_pb_label_t label;
	uint32_t number;
	int32_t oneof;           /* the index in the oneofs of the message, or -1 */
	rr_pb_type_t key_type;   /* MAP: a scalar type */
	rr_pb_type_t value_type; /* MAP: a scalar type or NAMED */
	rr_pb_str_t value_name;  /* MAP with a NAMED value */
	rr_pb_options_t options;
	uint32_t line;
	uint32_t col;
	struct rr_pb_field *next;
} rr_pb_field_t;

typedef struct rr_pb_oneof {
	rr_pb_str_t name;
	rr_pb_options_t options;
	uint32_t line;
	uint32_t col;
	struct rr_pb_oneof *next;
} rr_pb_oneof_t;

typedef struct rr_pb_enum_value {
	rr_pb_str_t name;
	uint32_t number;
	rr_pb_options_t options;
	uint32_t line;
	uint32_t col;
	struct rr_pb_enum_value *next;
} rr_pb_enum_value_t;

typedef struct rr_pb_enum {
	rr_pb_str_t name;
	rr_pb_enum_value_t *values;
	rr_pb_enum_value_t *values_tail;
	uint32_t value_count;
	rr_pb_reserved_t reserved;
	rr_pb_options_t options;
	uint32_t line;
	uint32_t col;
	struct rr_pb_enum *next;
} rr_pb_enum_t;

typedef struct rr_pb_msg {
	rr_pb_str_t name;
	rr_pb_field_t *fields;
	rr_pb_field_t *fields_tail;
	uint32_t field_count;
	rr_pb_oneof_t *oneofs;
	rr_pb_oneof_t *oneofs_tail;
	uint32_t oneof_count;
	struct rr_pb_msg *msgs;
	struct rr_pb_msg *msgs_tail;
	rr_pb_enum_t *enums;
	rr_pb_enum_t *enums_tail;
	rr_pb_reserved_t reserved;
	rr_pb_options_t options;
	uint32_t line;
	uint32_t col;
	struct rr_pb_msg *next;
} rr_pb_msg_t;

typedef struct rr_pb_import {
	rr_pb_str_t path;
	bool is_public;
	uint32_t line;
	uint32_t col;
	struct rr_pb_import *next;
} rr_pb_import_t;

typedef struct {
	rr_pb_str_t package; /* len 0 when there is none */
	rr_pb_import_t *imports;
	rr_pb_import_t *imports_tail;
	rr_pb_msg_t *msgs;
	rr_pb_msg_t *msgs_tail;
	rr_pb_enum_t *enums;
	rr_pb_enum_t *enums_tail;
	rr_pb_options_t options;
} rr_pb_file_t;

/*
 * Parse one file. The first statement must be syntax = "proto3". A type name or a package has no
 * space or comment inside it. It returns RR_PB_PERR_OK and sets *out, or the error, which fills
 * err with the code, the position and a fixed text, and sets *out to NULL.
 */
rr_pb_perr_t rr_pb_parse(const rr_pb_alloc_t *alloc, const char *src, size_t len,
                         rr_pb_file_t **out, rr_pb_error_t *err);

#endif
