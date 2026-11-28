#include <stdio.h>

#include "client_conn_internal.h"
#include "core/topic_name.h"
#include "net/client_frame.h"

_Static_assert(RRC_ENC_DEFAULT == RR_NET_ENC_DEFAULT && RRC_ENC_ON == RR_NET_ENC_ON &&
                   RRC_ENC_OFF == RR_NET_ENC_OFF,
               "the public encryption values are the wire values");
_Static_assert((int) RRC_SRV_CURSOR_BEHIND_RETENTION == (int) RR_NET_ERR_CURSOR_BEHIND_RETENTION &&
                   (int) RRC_SRV_TOPIC_EXISTS == (int) RR_NET_ERR_TOPIC_EXISTS,
               "the public error codes are the wire codes");

rrc_status_t rrc_topic_create(rrc_conn_t *c, const char *name, const rrc_topic_options_t *opts,
                              rrc_topic_created_t *out)
{
	rr_net_topic_create_t m = {0};
	uint8_t body[RR_NET_TOPIC_CREATE_FIXED + RR_NET_TOPIC_NAME_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	size_t rlen = 0;

	if (c == NULL || name == NULL || !rr_topic_name_valid(name) ||
	    (opts != NULL && opts->encryption > RRC_ENC_OFF)) {
		return RRC_ERR_ARG;
	}

	m.request_id = c->next_id++;
	snprintf(m.name, sizeof(m.name), "%s", name);

	if (opts != NULL) {
		m.partition_count = opts->partitions;
		m.segment_bytes = opts->segment_bytes;
		m.max_message_bytes = opts->max_message_bytes;
		m.retention_ms = opts->retention_ms;
		m.encryption = opts->encryption;
	}

	if (rr_net_topic_create_encode(&m, body, &len) != RR_OK) {
		return RRC_ERR_ARG;
	}

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_TOPIC_CREATE, body, len,
	                               RR_NET_FRAME_TOPIC_CREATE_OK, reply, sizeof(reply), &rlen);

	if (rc != RRC_OK) {
		return rc;
	}

	rr_net_topic_create_ok_t ok;

	if (rr_net_topic_create_ok_decode(reply, rlen, &ok) != RR_OK) {
		return RRC_ERR_PROTOCOL;
	}

	if (out != NULL) {
		out->topic_id = ok.topic_id;
		out->log_index = ok.index;
	}

	return RRC_OK;
}
