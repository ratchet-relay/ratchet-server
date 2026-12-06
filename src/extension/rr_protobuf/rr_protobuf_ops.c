/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "rr_protobuf_blob.h"
#include "rr_protobuf_ops.h"
#include "rr_protobuf_set.h"
#include "rr_protobuf_text.h"

typedef struct {
	const rr_pb_backend_t *be;
	const rr_pb_alloc_t *scratch;
	rr_pb_reply_t *reply;
	void *raw; /* the blob of the host: the decoded texts point into it */
	rr_pb_blob_t blob;
	uint32_t version; /* the version of the topic, as the host counts it */
} op_t;

static int fail(op_t *op, int code, const char *text)
{
	rr_pb_text_t t;

	rr_pb_text_init(&t, op->reply->text, op->reply->text_cap);
	rr_pb_text_str(&t, text);
	return code;
}

static uint32_t get32(const uint8_t *b)
{
	return (uint32_t) b[0] | ((uint32_t) b[1] << 8) | ((uint32_t) b[2] << 16) |
	       ((uint32_t) b[3] << 24);
}

static void put32(uint8_t *o, uint32_t v)
{
	o[0] = (uint8_t) v;
	o[1] = (uint8_t) (v >> 8);
	o[2] = (uint8_t) (v >> 16);
	o[3] = (uint8_t) (v >> 24);
}

static int load(op_t *op)
{
	size_t len = 0;
	int rc = op->be->blob_get(op->be->ctx, &op->raw, &len, &op->version);

	if (rc != 0) {
		return fail(op, rc == RR_PB_BE_NOT_LEADER ? RR_PB_OP_NOT_LEADER : RR_PB_OP_INTERNAL,
		            "cannot read the schema blob of the topic");
	}

	rr_pb_blob_err_t be = rr_pb_blob_decode(op->scratch, op->raw, len, &op->blob);

	if (be != RR_PB_BLOB_OK) {
		return fail(op, RR_PB_OP_INTERNAL, "the stored schema blob does not decode");
	}

	return RR_PB_OP_OK;
}

static int store(op_t *op, const rr_pb_blob_t *b)
{
	size_t size = rr_pb_blob_size(b);
	uint32_t new_version = 0;

	if (size == 0) {
		return fail(op, RR_PB_OP_LIMIT, "the schema blob of the topic would pass its limits");
	}

	uint8_t *buf = op->scratch->alloc(op->scratch->ctx, size);

	if (buf == NULL) {
		return fail(op, RR_PB_OP_INTERNAL, "out of memory");
	}

	rr_pb_blob_encode(b, buf, size);

	switch (op->be->propose(op->be->ctx, op->version, buf, size, &new_version)) {
		case 0:
			return RR_PB_OP_OK;
		case RR_PB_BE_CONFLICT:
		case RR_PB_BE_BUSY:
			return fail(op, RR_PB_OP_CONFLICT, "the topic changed at the same time: retry");
		case RR_PB_BE_NOT_LEADER:
			return fail(op, RR_PB_OP_NOT_LEADER, "this node does not lead");
		case RR_PB_BE_TOO_BIG:
			return fail(op, RR_PB_OP_LIMIT, "the schema blob of the topic is too big");
		default:
			return fail(op, RR_PB_OP_INTERNAL, "the schema blob could not be stored");
	}
}

static const char *rule_of(rr_pb_viol_code_t code)
{
	switch (code) {
		case RR_PB_VIOL_FIELD_TYPE:
			return "the type of a field changed";
		case RR_PB_VIOL_CARDINALITY:
			return "a field became repeated or singular";
		case RR_PB_VIOL_ONEOF:
			return "a field moved into or out of a oneof";
		case RR_PB_VIOL_TYPE_MERGE:
			return "two message types became one, or one became two";
		case RR_PB_VIOL_REMOVED:
			return "a number was removed and not reserved";
		case RR_PB_VIOL_RESERVED:
			return "a reserved number is used again";
		default:
			return "a limit of the table";
	}
}

static int refuse_build(op_t *op, rr_pb_perr_t rc, const rr_pb_diag_t *d)
{
	rr_pb_text_t t;

	rr_pb_text_init(&t, op->reply->text, op->reply->text_cap);

	if (rc == RR_PB_PERR_NOMEM) {
		rr_pb_text_str(&t, "out of memory");
		return RR_PB_OP_INTERNAL;
	}

	if (rc == RR_PB_PERR_LIMIT) {
		rr_pb_text_str(&t, "more than ");
		rr_pb_text_num(&t, RR_PB_MAX_VERSIONS);
		rr_pb_text_str(&t, " accepted versions: retire one first");
		return RR_PB_OP_LIMIT;
	}

	if (rc == RR_PB_PERR_COMPAT && d->viol.count > 0) {
		const rr_pb_viol_t *v = &d->viol.items[0];

		rr_pb_text_str(&t, "version ");
		rr_pb_text_num(&t, d->version);
		rr_pb_text_str(&t, " is not compatible: ");
		rr_pb_text_str(&t, rule_of(v->code));
		rr_pb_text_str(&t, v->in_enum != 0 ? ", enum value " : ", number ");
		rr_pb_text_num(&t, v->number);
		rr_pb_text_str(&t, " in ");
		rr_pb_text_span(&t, v->name.text, v->name.len);
		return RR_PB_OP_REFUSED;
	}

	rr_pb_text_str(&t, "the schema is refused: ");
	rr_pb_text_str(&t, d->err.text != NULL ? d->err.text : "error");
	rr_pb_text_str(&t, ", file ");
	rr_pb_text_num(&t, d->err.file);
	rr_pb_text_str(&t, " line ");
	rr_pb_text_num(&t, d->err.line);
	rr_pb_text_str(&t, " column ");
	rr_pb_text_num(&t, d->err.col);
	return RR_PB_OP_REFUSED;
}

static int do_register(op_t *op, const uint8_t *body, size_t len)
{
	rr_pb_ver_t extra;
	rr_pb_blob_err_t be = rr_pb_bundle_decode(op->scratch, body, len, &extra);

	if (be != RR_PB_BLOB_OK) {
		return fail(op, be == RR_PB_BLOB_LIMIT ? RR_PB_OP_LIMIT : RR_PB_OP_BAD_REQUEST,
		            "the schema bundle does not decode or is over a limit");
	}

	int rc = load(op);

	if (rc != RR_PB_OP_OK) {
		return rc;
	}

	extra.number = op->blob.next_version;
	extra.state = RR_PB_VS_ACTIVE;

	rr_pb_viol_t items[4];
	rr_pb_diag_t diag = {{RR_PB_PERR_OK, 0, 0, NULL, 0, {NULL, 0}}, 0, {items, 4, 0, 0}};
	rr_pb_set_t set;
	rr_pb_perr_t pe = rr_pb_set_build(op->scratch, op->scratch, &op->blob, &extra, &set, &diag);

	if (pe != RR_PB_PERR_OK) {
		return refuse_build(op, pe, &diag);
	}

	rr_pb_blob_t next = op->blob;

	next.versions =
	    op->scratch->alloc(op->scratch->ctx, (op->blob.count + 1u) * sizeof(*next.versions));

	if (next.versions == NULL || op->blob.next_version == UINT32_MAX) {
		return fail(op, RR_PB_OP_INTERNAL, "out of memory");
	}

	if (op->blob.count > 0) {
		memcpy(next.versions, op->blob.versions, op->blob.count * sizeof(*next.versions));
	}

	next.versions[op->blob.count] = extra;
	next.count = op->blob.count + 1u;
	next.next_version = op->blob.next_version + 1u;
	rc = store(op, &next);

	if (rc == RR_PB_OP_OK && op->reply->cap >= 4) {
		put32(op->reply->data, extra.number);
		op->reply->len = 4;
	}

	return rc;
}

static rr_pb_ver_t *find_version(op_t *op, uint32_t number)
{
	for (uint32_t i = 0; i < op->blob.count; i++) {
		if (op->blob.versions[i].number == number) {
			return &op->blob.versions[i];
		}
	}

	return NULL;
}

static int change_state(op_t *op, const uint8_t *body, size_t len, uint8_t to)
{
	if (len != 4) {
		return fail(op, RR_PB_OP_BAD_REQUEST, "the request is one version number");
	}

	int rc = load(op);

	if (rc != RR_PB_OP_OK) {
		return rc;
	}

	rr_pb_ver_t *v = find_version(op, get32(body));

	if (v == NULL) {
		return fail(op, RR_PB_OP_NO_VERSION, "no such version");
	}

	if (v->state == to) {
		return RR_PB_OP_OK;
	}

	if (v->state == RR_PB_VS_RETIRED) {
		return fail(op, RR_PB_OP_REFUSED, "a retired version cannot be restored");
	}

	v->state = to;
	return store(op, &op->blob);
}

static int do_purge(op_t *op, const uint8_t *body, size_t len)
{
	if (len != 4) {
		return fail(op, RR_PB_OP_BAD_REQUEST, "the request is one version number");
	}

	int rc = load(op);

	if (rc != RR_PB_OP_OK) {
		return rc;
	}

	rr_pb_ver_t *v = find_version(op, get32(body));

	if (v == NULL) {
		return fail(op, RR_PB_OP_NO_VERSION, "no such version");
	}

	if (v->state != RR_PB_VS_RETIRED) {
		return fail(op, RR_PB_OP_REFUSED, "only a retired version can be purged");
	}

	if (rr_pb_ver_purged(v)) {
		return RR_PB_OP_OK;
	}

	v->root.text = NULL;
	v->root.len = 0;
	v->files = NULL;
	v->file_count = 0;
	return store(op, &op->blob);
}

static int do_show(op_t *op, const uint8_t *body, size_t len)
{
	if (len != 4) {
		return fail(op, RR_PB_OP_BAD_REQUEST, "the request is one version number");
	}

	int rc = load(op);

	if (rc != RR_PB_OP_OK) {
		return rc;
	}

	uint32_t number = get32(body);
	const rr_pb_ver_t *v = number != 0 ? find_version(op, number) : NULL;

	for (uint32_t i = op->blob.count; number == 0 && i > 0 && v == NULL; i--) {
		if (op->blob.versions[i - 1u].state != RR_PB_VS_RETIRED) {
			v = &op->blob.versions[i - 1u];
		}
	}

	if (v == NULL || rr_pb_ver_purged(v)) {
		return fail(op, RR_PB_OP_NO_VERSION, "no such version");
	}

	size_t size = 8u + rr_pb_bundle_size(v);

	if (size > op->reply->cap) {
		return fail(op, RR_PB_OP_LIMIT, "the reply is too big");
	}

	put32(op->reply->data, v->number);
	op->reply->data[4] = v->state;
	op->reply->data[5] = 0;
	op->reply->data[6] = 0;
	op->reply->data[7] = 0;
	rr_pb_bundle_encode(v, op->reply->data + 8, size - 8u);
	op->reply->len = size;
	return RR_PB_OP_OK;
}

static int do_list(op_t *op, const uint8_t *body, size_t len)
{
	(void) body;

	if (len != 0) {
		return fail(op, RR_PB_OP_BAD_REQUEST, "the request is empty");
	}

	int rc = load(op);

	if (rc != RR_PB_OP_OK) {
		return rc;
	}

	size_t size = 4u + (size_t) op->blob.count * 8u;

	if (size > op->reply->cap) {
		return fail(op, RR_PB_OP_LIMIT, "the reply is too big");
	}

	put32(op->reply->data, op->blob.count);

	for (uint32_t i = 0; i < op->blob.count; i++) {
		uint8_t *o = op->reply->data + 4u + (size_t) i * 8u;

		put32(o, op->blob.versions[i].number);
		o[4] = op->blob.versions[i].state;
		o[5] = 0;
		o[6] = 0;
		o[7] = 0;
	}

	op->reply->len = size;
	return RR_PB_OP_OK;
}

static void finish(op_t *op)
{
	if (op->raw != NULL) {
		op->be->release(op->be->ctx, op->raw);
		op->raw = NULL;
	}
}

static void begin(op_t *op, const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch,
                  rr_pb_reply_t *reply)
{
	memset(op, 0, sizeof(*op));
	op->be = be;
	op->scratch = scratch;
	op->reply = reply;
	reply->len = 0;

	if (reply->text_cap > 0) {
		reply->text[0] = '\0';
	}
}

int rr_pb_op_register(const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch, const uint8_t *body,
                      size_t len, rr_pb_reply_t *reply)
{
	op_t op;

	begin(&op, be, scratch, reply);

	int rc = do_register(&op, body, len);

	finish(&op);
	return rc;
}

int rr_pb_op_deprecate(const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch, const uint8_t *body,
                       size_t len, rr_pb_reply_t *reply)
{
	op_t op;

	begin(&op, be, scratch, reply);

	int rc = change_state(&op, body, len, RR_PB_VS_DEPRECATED);

	finish(&op);
	return rc;
}

int rr_pb_op_retire(const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch, const uint8_t *body,
                    size_t len, rr_pb_reply_t *reply)
{
	op_t op;

	begin(&op, be, scratch, reply);

	int rc = change_state(&op, body, len, RR_PB_VS_RETIRED);

	finish(&op);
	return rc;
}

int rr_pb_op_purge(const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch, const uint8_t *body,
                   size_t len, rr_pb_reply_t *reply)
{
	op_t op;

	begin(&op, be, scratch, reply);

	int rc = do_purge(&op, body, len);

	finish(&op);
	return rc;
}

int rr_pb_op_show(const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch, const uint8_t *body,
                  size_t len, rr_pb_reply_t *reply)
{
	op_t op;

	begin(&op, be, scratch, reply);

	int rc = do_show(&op, body, len);

	finish(&op);
	return rc;
}

int rr_pb_op_list(const rr_pb_backend_t *be, const rr_pb_alloc_t *scratch, const uint8_t *body,
                  size_t len, rr_pb_reply_t *reply)
{
	op_t op;

	begin(&op, be, scratch, reply);

	int rc = do_list(&op, body, len);

	finish(&op);
	return rc;
}
