/* SPDX-License-Identifier: Apache-2.0 */

#include "client_conn_internal.h"
#include "ratchet/client/rr_client_frames.h"

_Static_assert(RRCI_NO_FRAME == 0u, "rrcf_recv_wait gives type 0 when no frame started");

void rrcf_buf_free(rrcf_buf_t *b)
{
	rrci_buf_t in = {b->data, b->cap};

	rrci_buf_free(&in);
	b->data = NULL;
	b->cap = 0;
}

uint32_t rrcf_next_id(rrc_conn_t *c)
{
	return c->next_id++;
}

rrc_status_t rrcf_send(rrc_conn_t *c, uint8_t type, const uint8_t *body, size_t len)
{
	if (c->pub_count != 0) {
		return RRC_ERR_PENDING;
	}

	return c->ssl == NULL ? RRC_ERR_IO : rrci_link_send(c, type, body, len);
}

rrc_status_t rrcf_recv_wait(rrc_conn_t *c, uint32_t wait_ms, rrcf_buf_t *buf, uint8_t *type,
                            size_t *len)
{
	if (c->pub_count != 0) {
		return RRC_ERR_PENDING;
	}

	if (c->ssl == NULL) {
		return RRC_ERR_IO;
	}

	rrci_buf_t in = {buf->data, buf->cap};
	rrc_status_t rc = rrci_link_recv_wait(c, wait_ms, &in, type, len);

	buf->data = in.data;
	buf->cap = in.cap;
	return rc;
}

rrc_status_t rrcf_request(rrc_conn_t *c, uint8_t type, const uint8_t *body, size_t len,
                          uint8_t reply_type, uint8_t *reply, size_t cap, size_t *reply_len)
{
	return rrci_request(c, type, body, len, reply_type, reply, cap, reply_len);
}
