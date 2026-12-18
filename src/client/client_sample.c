/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "client_header_internal.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/limits.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"

/* The largest reply: a message at the hard maximum with its fixed parts and a header block. */
#define REPLY_MAX (RR_MESSAGE_HARD_MAX_BYTES + RR_NET_CLIENT_BODY_SLACK)

static rrc_status_t fill(const rr_net_sample_ok_t *ok, rrc_sample_t **out)
{
	size_t total = (size_t) ok->rec.key_len + ok->rec.value_len + ok->rec.hdr_block_len;
	rrci_sample_t *full = rr_alloc(RR_MEM_CLIENT, sizeof(rrci_sample_t) + total);

	if (full == NULL) {
		return RRC_ERR_NOMEM;
	}

	memset(full, 0, sizeof(*full));

	uint8_t *data = full->data;
	rrc_sample_t *s = &full->pub;

	memcpy(data, ok->rec.key, ok->rec.key_len);
	memcpy(data + ok->rec.key_len, ok->rec.value, ok->rec.value_len);

	if (ok->rec.hdr_block_len != 0) {
		uint8_t *block = data + ok->rec.key_len + ok->rec.value_len;

		memcpy(block, ok->rec.hdr_block, ok->rec.hdr_block_len);
		full->headers = block;
		full->headers_len = ok->rec.hdr_block_len;
		s->header_count = rr_get_le16(block);
	}

	s->sequence = ok->sequence;
	s->commit_time_us = ok->commit_time_us;
	s->payload_tag = ok->rec.payload_tag;
	memcpy(s->message_id, ok->rec.idem_key, sizeof(s->message_id));
	s->key = ok->rec.key_len != 0 ? data : NULL;
	s->key_len = ok->rec.key_len;
	s->value = ok->rec.value_len != 0 ? data + ok->rec.key_len : NULL;
	s->value_len = ok->rec.value_len;
	s->value_size = ok->value_size;
	s->value_omitted = (ok->flags & RR_NET_SAMPLE_VALUE_OMITTED) != 0 ? 1 : 0;
	*out = s;
	return RRC_OK;
}

rrc_status_t rrc_sample(rrc_conn_t *c, const char *topic, uint32_t budget, rrc_sample_t **out)
{
	if (out != NULL) {
		*out = NULL;
	}

	if (c == NULL || topic == NULL || out == NULL) {
		return RRC_ERR_ARG;
	}

	rr_net_sample_t m;
	uint8_t body[RR_NET_SAMPLE_FIXED + RR_NET_TOPIC_NAME_BYTES];
	size_t len = 0;

	memset(&m, 0, sizeof(m));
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
	rr_free(s);
}
