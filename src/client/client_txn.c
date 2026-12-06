/* SPDX-License-Identifier: Apache-2.0 */

#include "client_conn_internal.h"
#include "ratchet/net/client_frame.h"

rrc_status_t rrc_txn_abort(rrc_conn_t *c, uint32_t group, uint64_t index)
{
	rr_net_txn_ref_t ref = {0};
	uint8_t body[RR_NET_ROLLBACK_BYTES];
	uint8_t reply[RRC_REPLY_MAX];
	size_t len = 0;
	uint32_t got = 0;

	/* An id of zeros names the open transaction of the connection. */
	if (c == NULL || group == 0 || index == 0) {
		return RRC_ERR_ARG;
	}

	ref.request_id = c->next_id++;
	rr_net_txn_id_make(group, index, ref.id);
	rr_net_txn_ref_encode(&ref, body);

	rrc_status_t rc = rrci_request(c, RR_NET_FRAME_ROLLBACK, body, sizeof(body),
	                               RR_NET_FRAME_ROLLBACK_OK, reply, sizeof(reply), &len);

	if (rc != RRC_OK) {
		return rc;
	}

	return rr_net_rollback_ok_decode(reply, len, &got) == RR_OK && got == ref.request_id
	           ? RRC_OK
			   : RRC_ERR_PROTOCOL;
}
