/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"

/*
 * Close the link: every unanswered publish is answered with status, and with the code the node
 * gave when status is RRC_ERR_SERVER. The next send reopens.
 */
static void lose(rrc_conn_t *c, rrc_status_t status)
{
	rrci_link_close(c);
	c->reopen = true;
	c->pub_lost = c->pub_count;
	c->pub_lost_status = status;
	c->pub_lost_error = status == RRC_ERR_SERVER ? c->server_error : RRC_SRV_NONE;
}

/* Make the window hold max_in_flight slots. Only an empty window changes size. */
static rrc_status_t window_fit(rrc_conn_t *c)
{
	uint32_t want = c->info.max_in_flight != 0 ? c->info.max_in_flight : 1u;

	if (c->pub_ring != NULL && (c->pub_count != 0 || c->pub_cap == want)) {
		return RRC_OK;
	}

	rrci_pub_slot_t *ring = rr_alloc(RR_MEM_CLIENT, (size_t) want * sizeof(*ring));

	if (ring == NULL) {
		return RRC_ERR_NOMEM;
	}

	rr_free(c->pub_ring);
	c->pub_ring = ring;
	c->pub_cap = want;
	c->pub_head = 0;
	return RRC_OK;
}

rrc_status_t rrc_publish_send(rrc_conn_t *c, const char *topic, const uint8_t *id, const void *key,
                              size_t key_len, const void *value, size_t value_len,
                              const rrc_header_t *headers, size_t header_count, uint64_t tag)
{
	if (c == NULL) {
		return RRC_ERR_ARG;
	}

	uint8_t *body = NULL;
	size_t len = 0;
	rrc_status_t rc = rrci_publish_encode(c, topic, id, key, key_len, value, value_len, headers,
	                                      header_count, c->next_id, &body, &len);

	if (rc != RRC_OK) {
		return rc;
	}

	if (c->ssl == NULL && c->pub_count == 0 && c->reopen) {
		rc = rrci_link_open(c);
		c->reopen = rc != RRC_OK;
	}

	if (rc == RRC_OK && c->ssl == NULL) {
		rc = RRC_ERR_IO;
	}

	if (rc == RRC_OK) {
		rc = window_fit(c);
	}

	if (rc == RRC_OK && c->pub_count >= c->pub_cap) {
		rc = RRC_ERR_FULL;
	}

	if (rc == RRC_OK) {
		rc = rrci_link_send(c, RR_NET_FRAME_PUBLISH, body, len);

		if (rc != RRC_OK) {
			lose(c, rc);
		}
	}

	if (rc == RRC_OK) {
		rrci_pub_slot_t *s = &c->pub_ring[(c->pub_head + c->pub_count) % c->pub_cap];

		s->tag = tag;
		s->request_id = c->next_id++;
		c->pub_count++;
	}

	rr_free(body);
	return rc;
}

/*
 * Turn the frame that answers request_id into done. RRC_ERR_PROTOCOL when it is not one, and
 * RRC_ERR_SERVER for an ERROR with request id 0: the node ended the connection.
 */
static rrc_status_t answer(rrc_conn_t *c, uint8_t type, size_t len, uint32_t request_id,
                           rrc_publish_done_t *done)
{
	const uint8_t *body = c->pub_buf.data;

	if (type == RR_NET_FRAME_PUBLISH_OK) {
		uint8_t statuses[RR_NET_PUBLISH_COUNT_MAX];
		uint32_t rid = 0;
		uint16_t count = 0;

		if (rr_net_publish_ok_decode(body, len, &rid, statuses, &count) != RR_OK || count != 1 ||
		    rid != request_id ||
		    (statuses[0] != RR_NET_MSG_OK && statuses[0] != RR_NET_MSG_CONFLICT)) {
			return RRC_ERR_PROTOCOL;
		}

		done->result = statuses[0] == RR_NET_MSG_OK ? RRC_PUBLISH_OK : RRC_PUBLISH_CONFLICT;
		return RRC_OK;
	}

	if (type == RR_NET_FRAME_ERROR) {
		rr_net_error_t e;

		if (rr_net_error_decode(body, len, &e) != RR_OK ||
		    (e.request_id != request_id && e.request_id != 0)) {
			return RRC_ERR_PROTOCOL;
		}

		c->server_error = e.code;

		if (e.request_id == 0) {
			return RRC_ERR_SERVER;
		}

		done->server_error = e.code;
		done->status = RRC_ERR_SERVER;
		return RRC_OK;
	}

	if (type == RR_NET_FRAME_EXT_REJECTED) {
		rr_net_ext_rejected_t j;

		if (rr_net_ext_rejected_decode(body, len, &j) != RR_OK || j.request_id != request_id) {
			return RRC_ERR_PROTOCOL;
		}

		c->rejection.code = j.code;
		snprintf(c->rej_ext, sizeof(c->rej_ext), "%s", j.ext);
		snprintf(c->rej_text, sizeof(c->rej_text), "%s", j.text);
		done->reject_code = j.code;
		done->status = RRC_ERR_REJECTED;
		return RRC_OK;
	}

	if (type == RR_NET_FRAME_REDIRECT) {
		rr_net_redirect_t r;

		if (rr_net_redirect_decode(body, len, &r) != RR_OK || r.request_id != request_id) {
			return RRC_ERR_PROTOCOL;
		}

		rrci_redirect_keep(c, &r);
		done->status = RRC_ERR_REDIRECT;
		return RRC_OK;
	}

	return RRC_ERR_PROTOCOL;
}

rrc_status_t rrc_publish_poll(rrc_conn_t *c, uint32_t wait_ms, const rrc_publish_done_t **out)
{
	if (c == NULL || out == NULL) {
		return RRC_ERR_ARG;
	}

	*out = NULL;

	while (c->pub_count != 0) {
		const rrci_pub_slot_t *s = &c->pub_ring[c->pub_head];
		rrc_publish_done_t *done = &c->pub_done;

		memset(done, 0, sizeof(*done));
		done->tag = s->tag;

		if (c->pub_lost != 0) {
			done->status = c->pub_lost_status;
			done->server_error = c->pub_lost_error;
			c->pub_lost--;
		} else {
			uint8_t type = RRCI_NO_FRAME;
			size_t len = 0;
			rrc_status_t rc = rrci_link_recv_wait(c, wait_ms, &c->pub_buf, &type, &len);

			if (rc == RRC_OK && type == RRCI_NO_FRAME) {
				return RRC_OK;
			}

			if (rc == RRC_OK) {
				rc = answer(c, type, len, s->request_id, done);
			}

			if (rc != RRC_OK) {
				lose(c, rc);
				continue;
			}
		}

		c->pub_head = (c->pub_head + 1u) % c->pub_cap;
		c->pub_count--;
		*out = done;
		break;
	}

	return RRC_OK;
}

size_t rrc_publish_pending(const rrc_conn_t *c)
{
	return c != NULL ? c->pub_count : 0;
}
