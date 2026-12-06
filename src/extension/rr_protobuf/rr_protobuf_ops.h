/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_OPS_H
#define RR_PROTOBUF_OPS_H

#include <stddef.h>
#include <stdint.h>

#include "rr_protobuf_parse.h"

/*
 * The ops of the extension: register, deprecate, retire, show and list. Each reads the blob of the
 * topic, changes it and proposes the new blob, or answers from it. They know nothing of the host:
 * the backend gives the blob calls, and the caller gives the memory. All numbers on the wire are
 * little endian.
 *
 *   register   request: a bundle (see rr_protobuf_blob.h). reply: u32 version number.
 *   deprecate  request: u32 version number. reply: empty.
 *   retire     request: u32 version number. reply: empty.
 *   purge      request: u32 version number of a retired version. reply: empty. The text of the
 *              version is deleted; the number stays retired.
 *   show       request: u32 version number, 0 for the newest accepted. reply: u32 number, u8 state,
 *              3 zero bytes, bundle.
 *   list       request: empty. reply: u32 count, then per version u32 number, u8 state, 3 zero.
 *
 * A change to a version that is already in the asked state does nothing and succeeds. A retired
 * version cannot be deprecated again or restored. One owner thread per call.
 */

/* What the backend returns: 0 or one of these. */
#define RR_PB_BE_CONFLICT 1   /* the version of the topic moved: read it again */
#define RR_PB_BE_NOT_LEADER 2 /* this node does not lead */
#define RR_PB_BE_BUSY 3       /* another change waits: retry */
#define RR_PB_BE_TOO_BIG 4    /* more than the host accepts as a blob */
#define RR_PB_BE_OTHER 5

typedef struct rr_pb_backend {
	void *ctx;
	/* *blob comes from the host: give it to release. NULL when *len is 0. */
	int (*blob_get)(void *ctx, void **blob, size_t *len, uint32_t *version);
	int (*propose)(void *ctx, uint32_t expected_version, const void *blob, size_t len,
	               uint32_t *new_version);
	void (*release)(void *ctx, void *p);
} rr_pb_backend_t;

/* The codes that an op returns. */
#define RR_PB_OP_OK 0
#define RR_PB_OP_BAD_REQUEST 1 /* the request does not decode */
#define RR_PB_OP_NO_VERSION 2  /* no such version */
#define RR_PB_OP_REFUSED                                                                           \
	3                       /* the schema does not compile, breaks a rule, or the state forbids it \
	                         */
#define RR_PB_OP_CONFLICT 4 /* another change came first: the caller may retry */
#define RR_PB_OP_LIMIT 5    /* over a limit of the blob */
#define RR_PB_OP_INTERNAL 6 /* out of memory, or a failure of the host */
#define RR_PB_OP_NOT_LEADER 7

/* data and text belong to the caller. A failure sets text, a fixed text of words and numbers. */
typedef struct rr_pb_reply {
	uint8_t *data;
	size_t cap;
	size_t len;
	char *text;
	size_t text_cap;
} rr_pb_reply_t;

/* scratch holds everything an op builds: free it all after the call. */
int rr_pb_op_register(const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch, const uint8_t *body,
                      size_t len, rr_pb_reply_t *reply);
int rr_pb_op_deprecate(const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch, const uint8_t *body,
                       size_t len, rr_pb_reply_t *reply);
int rr_pb_op_retire(const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch, const uint8_t *body,
                    size_t len, rr_pb_reply_t *reply);
int rr_pb_op_purge(const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch, const uint8_t *body,
                   size_t len, rr_pb_reply_t *reply);
int rr_pb_op_show(const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch, const uint8_t *body,
                  size_t len, rr_pb_reply_t *reply);
int rr_pb_op_list(const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch, const uint8_t *body,
                  size_t len, rr_pb_reply_t *reply);

#endif
