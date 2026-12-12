/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_TOOL_H
#define RR_PROTOBUF_TOOL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "cli_common.h"

#define PB_EXT "rr_protobuf"
#define PB_PROG "rr_protobuf"

enum { PB_OPT_ROOT = CLI_OPT_FIRST_FREE, PB_OPT_SCHEMA_VERSION, PB_OPT_OUT };

/* The reply codes of the ops, as in rr_protobuf_ops.h. */
#define PB_CODE_BAD_REQUEST 1
#define PB_CODE_NO_VERSION 2
#define PB_CODE_REFUSED 3
#define PB_CODE_CONFLICT 4
#define PB_CODE_LIMIT 5
#define PB_CODE_INTERNAL 6
#define PB_CODE_NOT_LEADER 7

void pb_usage(FILE *to, const char *cmd);

/* Parse the options of a command that has only the common ones. Returns -1 to go on, else the exit
 * code. rest is the first argument that is not an option. */
int pb_parse_plain(const char *cmd, int argc, char **argv, cli_conn_opts_t *conn, int *rest);

/* Connect, call the op on the topic, close, and report a failure to stderr. A reply is for the
 * caller to release with rrc_ext_free. Returns a CLI_EXIT_* code. */
int pb_call(const cli_conn_opts_t *conn, const char *op, const char *topic, const void *body,
            size_t len, uint8_t **reply, size_t *reply_len);

/* A version number: 1 to 4294967295, or 0 when allow_zero. Returns 0 on success. */
int pb_parse_number(const char *s, int allow_zero, uint32_t *out);

int pb_cmd_register(int argc, char **argv);
int pb_cmd_list(int argc, char **argv);
int pb_cmd_show(int argc, char **argv);
int pb_cmd_change(const char *cmd, const char *op, int argc, char **argv);

#endif
