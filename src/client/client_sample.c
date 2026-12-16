/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"

/* The largest reply: a message at the hard maximum with its fixed parts and a header block. */
#define REPLY_MAX (RR_MESSAGE_HARD_MAX_BYTES + RR_NET_CLIENT_BODY_SLACK)

static rrc_status_t fill(const rr_net_sample_ok_t *ok, rrc_sample_t *out)
{
	size_t total = (size_t) ok->rec.key_len + ok->rec.value_len + ok->rec.hdr_block_len;
	uint8_t *data = rr_alloc(RR_MEM_CLIENT, total > 0 ? total : 1u);

	if (data == NULL) {
		return RRC_ERR_NOMEM;
	}

	memcpy(data, ok->rec.key, ok->rec.key_len);
	memcpy(data + ok->rec.key_len, ok->rec.value, ok->rec.value_len);

	if (ok->rec.hdr_block_len != 0) {
		uint8_t *block = data + ok->rec.key_len + ok->rec.value_len;

		memcpy(block, ok->rec.hdr_block, ok->rec.hdr_block_len);
		out->headers_ = block;
		out->headers_len_ = ok->rec.hdr_block_len;
		out->header_count = rr_get_le16(block);
	}

	out->found = 1;
	out->sequence = ok->sequence;
	out->commit_time_us = ok->commit_time_us;
	out->payload_tag = ok->rec.payload_tag;
	memcpy(out->message_id, ok->rec.idem_key, sizeof(out->message_id));
	out->key = ok->rec.key_len != 0 ? data : NULL;
	out->key_len = ok->rec.key_len;
	out->value = ok->rec.value_len != 0 ? data + ok->rec.key_len : NULL;
	out->value_len = ok->rec.value_len;
	out->value_size = ok->value_size;
	out->value_omitted = (ok->flags & RR_NET_SAMPLE_VALUE_OMITTED) != 0 ? 1 : 0;
	out->data_ = data;
	return RRC_OK;
}

rrc_status_t rrc_sample(rrc_conn_t *c, const char *topic, uint32_t budget, rrc_sample_t *out)
{
	if (c == NULL || topic == NULL || out == NULL) {
		return RRC_ERR_ARG;
	}

	rr_net_sample_t m;
	uint8_t body[RR_NET_SAMPLE_FIXED + RR_NET_TOPIC_NAME_BYTES];
	size_t len = 0;

	memset(&m, 0, sizeof(m));
	memset(out, 0, sizeof(*out));
	m.request_id = c->next_id++;
	m.budget = budget;

	if (strlen(topic) > RR_NET_TOPIC_NAME_BYTES) {
		return RRC_ERR_ARG;
	}

	snprintf(m.name, sizeof(m.name), "%s", topic);

	if (rr_net_sample_encode(&m, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	uint8_t *reply = rr_alloc(RR_MEM_CLIENT, REPLY_MAX);
	size_t rlen = 0;

	if (reply == NULL) {
		return RRC_ERR_NOMEM;
	}

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_SAMPLE, body, len, RR_NET_FRAME_SAMPLE_OK, reply,
	                               REPLY_MAX, &rlen);

	if (rc == RRC_OK) {
		rr_net_sample_ok_t ok;

		if (rr_net_sample_ok_decode(reply, rlen, &ok) != RR_OK || ok.request_id != m.request_id) {
			rc = RRC_ERR_PROTOCOL;
		} else if (ok.count != 0) {
			rc = fill(&ok, out);
		}
	}

	rr_free(reply);
	return rc;
}

void rrc_sample_free(rrc_sample_t *s)
{
	if (s != NULL) {
		rr_free(s->data_);
		memset(s, 0, sizeof(*s));
	}
}
