/* SPDX-License-Identifier: Apache-2.0 */

#include <stdbool.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/format/record.h"
#include "ratchet/net/client_frame.h"

_Static_assert(RRC_ID_BYTES == RR_IDEM_KEY_BYTES, "the public id size is the record id size");
_Static_assert(RRC_PUBLISH_OK == RR_NET_MSG_OK && RRC_PUBLISH_CONFLICT == RR_NET_MSG_CONFLICT,
               "the public publish results are the wire statuses");

static bool id_is_zero(const uint8_t *id)
{
	uint8_t any = 0;

	for (size_t i = 0; i < RRC_ID_BYTES; i++) {
		any |= id[i];
	}

	return any == 0;
}

rrc_status_t rrc_publish(rrc_conn_t *c, const char *topic, const uint8_t *id, const void *key,
                         size_t key_len, const void *value, size_t value_len, int *result)
{
	if (c == NULL || topic == NULL || !rr_topic_name_valid(topic) || id == NULL ||
	    id_is_zero(id) || (key == NULL && key_len != 0) || (value == NULL && value_len != 0) ||
	    key_len > UINT32_MAX || value_len > UINT32_MAX) {
		return RRC_ERR_ARG;
	}

	rr_record_t rec = {0};
	size_t rec_len = 0;

	memcpy(rec.idem_key, id, RRC_ID_BYTES);
	rec.key = key;
	rec.key_len = (uint32_t) key_len;
	rec.value = value;
	rec.value_len = (uint32_t) value_len;

	if (rr_record_size(&rec, &rec_len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	size_t cap = RR_NET_PUBLISH_FIXED + 1u + RR_NET_TOPIC_NAME_BYTES + rec_len;

	uint8_t *body = rr_alloc(RR_MEM_CLIENT, cap);

	if (body == NULL) {
		return RRC_ERR_NOMEM;
	}

	rr_net_publish_t head = {0};
	size_t msg_len = 0;
	rrc_status_t rc = RRC_ERR_ARG;

	head.request_id = c->next_id++;
	head.mode = RR_NET_PUBLISH_ALONE;
	head.ack = RR_NET_ACK_COMMIT;
	head.count = 1;
	rr_net_publish_head_encode(&head, body);

	if (rr_net_publish_msg_encode(topic, &rec, body + RR_NET_PUBLISH_FIXED,
	                              cap - RR_NET_PUBLISH_FIXED, &msg_len) != RR_OK) {
		goto cleanup;
	}

	uint8_t reply[RRC_REPLY_MAX];
	size_t rlen = 0;

	if (RR_NET_PUBLISH_FIXED + msg_len > c->info.max_frame_bytes) {
		goto cleanup;
	}

	rc = rrci_request(c, RR_NET_FRAME_PUBLISH, body, RR_NET_PUBLISH_FIXED + msg_len,
	                  RR_NET_FRAME_PUBLISH_OK, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		goto cleanup;
	}

	uint8_t statuses[RR_NET_PUBLISH_COUNT_MAX];
	uint32_t request_id = 0;
	uint16_t count = 0;

	if (rr_net_publish_ok_decode(reply, rlen, &request_id, statuses, &count) != RR_OK ||
	    count != 1 || request_id != head.request_id) {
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
