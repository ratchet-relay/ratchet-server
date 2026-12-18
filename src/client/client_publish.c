/* SPDX-License-Identifier: Apache-2.0 */

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/format/hdrblock.h"
#include "ratchet/format/record.h"
#include "ratchet/net/client_frame.h"

_Static_assert(RRC_ID_BYTES == RR_IDEM_KEY_BYTES, "the public id size is the record id size");
_Static_assert(RRC_PUBLISH_OK == RR_NET_MSG_OK && RRC_PUBLISH_CONFLICT == RR_NET_MSG_CONFLICT,
               "the public publish results are the wire statuses");
_Static_assert(RRC_HEADER_NAME_MAX == RR_HDR_NAME_MAX && RRC_HEADER_VALUE_MAX == RR_HDR_VALUE_MAX &&
                   RRC_HEADERS_MAX == RR_HDR_CLIENT_COUNT_MAX,
               "the public header limits are the format's");
_Static_assert(sizeof(RRC_HEADER_BROKER_PREFIX) == sizeof(RR_HDR_BROKER_PREFIX),
               "the public broker prefix is the format's");
_Static_assert(offsetof(rrc_header_t, name) == 0 &&
                   offsetof(rrc_header_t, name_len) == sizeof(const char *) &&
                   offsetof(rrc_header_t, value) == sizeof(const char *) + sizeof(size_t) &&
                   offsetof(rrc_header_t, value_len) ==
                       sizeof(const char *) + sizeof(size_t) + sizeof(const uint8_t *) &&
                   sizeof(rrc_header_t) ==
                       sizeof(const char *) + 2u * sizeof(size_t) + sizeof(const uint8_t *),
               "rrc_header_t never changes: callers build arrays of it");

static bool id_is_zero(const uint8_t *id)
{
	uint8_t any = 0;

	for (size_t i = 0; i < RRC_ID_BYTES; i++) {
		any |= id[i];
	}

	return any == 0;
}

/* Encode the headers into out. RRC_ERR_ARG for any header that the server would refuse. */
static rrc_status_t encode_headers(const rrc_header_t *headers, size_t count, uint8_t *out,
                                   size_t cap, size_t *len)
{
	rr_header_t hdrs[RRC_HEADERS_MAX];
	size_t checked = 0;

	for (size_t i = 0; i < count; i++) {
		const rrc_header_t *h = &headers[i];

		if (h->name == NULL || h->name_len > RRC_HEADER_NAME_MAX ||
		    h->value_len > RRC_HEADER_VALUE_MAX || (h->value == NULL && h->value_len != 0)) {
			return RRC_ERR_ARG;
		}

		hdrs[i].name = h->name;
		hdrs[i].name_len = (uint16_t) h->name_len;
		hdrs[i].value = h->value;
		hdrs[i].value_len = (uint16_t) h->value_len;
	}

	if (rr_hdrblock_encode(hdrs, count, out, cap, len) != RR_OK ||
	    rr_hdrblock_client_check(out, *len, &checked) != RR_OK) {
		return RRC_ERR_ARG;
	}

	return RRC_OK;
}

rrc_status_t rrci_publish_encode(const rrc_conn_t *c, const char *topic, const uint8_t *id,
                                 const void *key, size_t key_len, const void *value,
                                 size_t value_len, const rrc_header_t *headers, size_t header_count,
                                 uint32_t request_id, uint8_t **body, size_t *len)
{
	if (topic == NULL || !rr_topic_name_valid(topic) || id == NULL || id_is_zero(id) ||
	    (key == NULL && key_len != 0) || (value == NULL && value_len != 0) ||
	    key_len > UINT32_MAX || value_len > UINT32_MAX || (headers == NULL && header_count != 0) ||
	    header_count > RRC_HEADERS_MAX) {
		return RRC_ERR_ARG;
	}

	rr_record_t rec = {0};
	size_t rec_len = 0;
	uint8_t block[RR_HDRBLOCK_MIN_BYTES + RR_HDR_CLIENT_BYTES_MAX];

	if (header_count > 0) {
		size_t block_len = 0;

		if (encode_headers(headers, header_count, block, sizeof(block), &block_len) != RRC_OK) {
			return RRC_ERR_ARG;
		}

		rec.hdr_block = block;
		rec.hdr_block_len = (uint32_t) block_len;
	}

	memcpy(rec.idem_key, id, RRC_ID_BYTES);
	rec.key = key;
	rec.key_len = (uint32_t) key_len;
	rec.value = value;
	rec.value_len = (uint32_t) value_len;

	if (rr_record_size(&rec, &rec_len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	size_t cap = RR_NET_PUBLISH_FIXED + 1u + RR_NET_TOPIC_NAME_BYTES + rec_len;
	uint8_t *out = rr_alloc(RR_MEM_CLIENT, cap);

	if (out == NULL) {
		return RRC_ERR_NOMEM;
	}

	rr_net_publish_t head = {0};
	size_t msg_len = 0;

	head.request_id = request_id;
	head.mode = RR_NET_PUBLISH_ALONE;
	head.ack = RR_NET_ACK_COMMIT;
	head.count = 1;
	rr_net_publish_head_encode(&head, out);

	if (rr_net_publish_msg_encode(topic, &rec, out + RR_NET_PUBLISH_FIXED,
	                              cap - RR_NET_PUBLISH_FIXED, &msg_len) != RR_OK ||
	    RR_NET_PUBLISH_FIXED + msg_len > c->info.max_frame_bytes) {
		rr_free(out);
		return RRC_ERR_ARG;
	}

	*body = out;
	*len = RR_NET_PUBLISH_FIXED + msg_len;
	return RRC_OK;
}

rrc_status_t rrc_publish(rrc_conn_t *c, const char *topic, const uint8_t *id, const void *key,
                         size_t key_len, const void *value, size_t value_len,
                         const rrc_header_t *headers, size_t header_count, int *result)
{
	if (c == NULL) {
		return RRC_ERR_ARG;
	}

	uint32_t request_id = c->next_id;
	uint8_t *body = NULL;
	size_t len = 0;
	rrc_status_t rc = rrci_publish_encode(c, topic, id, key, key_len, value, value_len, headers,
	                                      header_count, request_id, &body, &len);

	if (rc != RRC_OK) {
		return rc;
	}

	c->next_id++;

	uint8_t reply[RRC_REPLY_MAX];
	size_t rlen = 0;

	rc = rrci_request(c, RR_NET_FRAME_PUBLISH, body, len, RR_NET_FRAME_PUBLISH_OK, reply,
	                  sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		goto cleanup;
	}

	uint8_t statuses[RR_NET_PUBLISH_COUNT_MAX];
	uint32_t reply_id = 0;
	uint16_t count = 0;

	if (rr_net_publish_ok_decode(reply, rlen, &reply_id, statuses, &count) != RR_OK || count != 1 ||
	    reply_id != request_id) {
		rc = RRC_ERR_PROTOCOL;
		goto cleanup;
	}

	if (statuses[0] != RR_NET_MSG_OK && statuses[0] != RR_NET_MSG_CONFLICT) {
		rc = RRC_ERR_PROTOCOL;
		goto cleanup;
	}

	if (result != NULL) {
		*result = statuses[0] == RR_NET_MSG_OK ? RRC_PUBLISH_OK : RRC_PUBLISH_CONFLICT;
	}

cleanup:
	rr_free(body);
	return rc;
}
