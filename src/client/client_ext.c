/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"

_Static_assert(RRC_EXT_OP_MAX == RR_NET_EXT_OP_BYTES && RRC_EXT_TEXT_MAX == RR_NET_EXT_TEXT_BYTES &&
                   RRC_EXT_BODY_MAX == RR_NET_EXT_COMMAND_BODY_MAX,
               "the public extension call limits are the wire limits");

_Static_assert((int) RRC_SRV_EXT_UNKNOWN_OP == (int) RR_NET_ERR_EXT_UNKNOWN_OP &&
                   (int) RRC_SRV_EXT_FAILED == (int) RR_NET_ERR_EXT_FAILED,
               "the public error code is the wire code");

#define REQUEST_NAMES (RR_NET_EXT_NAME_BYTES + RR_NET_EXT_OP_BYTES + RR_NET_TOPIC_NAME_BYTES)
#define REPLY_MAX                                                                                  \
	(RR_NET_EXT_COMMAND_OK_FIXED + RR_NET_EXT_TEXT_BYTES + RR_NET_EXT_COMMAND_BODY_MAX)

static rrc_status_t send_call(rrc_conn_t *c, const rr_net_ext_command_t *m, uint8_t *out,
                              size_t cap, uint8_t *in, size_t *in_len)
{
	size_t len = 0;

	if (rr_net_ext_command_encode(m, out, cap, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	return rrci_request(c, RR_NET_FRAME_EXT_COMMAND, out, len, RR_NET_FRAME_EXT_COMMAND_OK, in,
	                    REPLY_MAX, in_len);
}

rrc_status_t rrc_ext_call(rrc_conn_t *c, const char *ext, const char *op, const char *topic,
                          const void *body, size_t len, uint8_t **reply, size_t *reply_len,
                          const rrc_ext_result_t **result)
{
	if (result != NULL) {
		*result = NULL;
	}

	if (c == NULL || ext == NULL || op == NULL || len > RR_NET_EXT_COMMAND_BODY_MAX ||
	    (len != 0 && body == NULL) || strlen(ext) > RR_NET_EXT_NAME_BYTES ||
	    strlen(op) > RR_NET_EXT_OP_BYTES ||
	    (topic != NULL && strlen(topic) > RR_NET_TOPIC_NAME_BYTES) ||
	    (reply != NULL) != (reply_len != NULL)) {
		return RRC_ERR_ARG;
	}

	rr_net_ext_command_t m;

	memset(&m, 0, sizeof(m));
	m.request_id = c->next_id++;
	snprintf(m.ext, sizeof(m.ext), "%s", ext);
	snprintf(m.op, sizeof(m.op), "%s", op);
	snprintf(m.topic, sizeof(m.topic), "%s", topic == NULL ? "" : topic);
	m.body = body;
	m.body_len = len;

	size_t out_cap = RR_NET_EXT_COMMAND_FIXED + REQUEST_NAMES + len;
	uint8_t *out = rr_alloc(RR_MEM_CLIENT, out_cap);
	uint8_t *in = rr_alloc(RR_MEM_CLIENT, REPLY_MAX);
	size_t in_len = 0;
	rrc_status_t rc = RRC_ERR_NOMEM;

	if (out == NULL || in == NULL) {
		goto cleanup;
	}

	rc = send_call(c, &m, out, out_cap, in, &in_len);

	if (rc != RRC_OK) {
		goto cleanup;
	}

	rr_net_ext_command_ok_t ok;

	if (rr_net_ext_command_ok_decode(in, in_len, &ok) != RR_OK) {
		rc = RRC_ERR_PROTOCOL;
		goto cleanup;
	}

	if (reply != NULL) {
		*reply = NULL;
		*reply_len = ok.reply_len;

		if (ok.reply_len != 0) {
			*reply = rr_alloc(RR_MEM_CLIENT, ok.reply_len);

			if (*reply == NULL) {
				*reply_len = 0;
				rc = RRC_ERR_NOMEM;
				goto cleanup;
			}

			memcpy(*reply, ok.reply, ok.reply_len);
		}
	}

	snprintf(c->result.text, sizeof(c->result.text), "%s", ok.code != 0 ? ok.text : "");
	c->result.u.ext_call.code = ok.code;
	c->result.u.ext_call.text = c->result.text;

	if (result != NULL) {
		*result = &c->result.u.ext_call;
	}

cleanup:
	rr_free(out);
	rr_free(in);
	return rc;
}

void rrc_ext_free(uint8_t *reply)
{
	rr_free(reply);
}
