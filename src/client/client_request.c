/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"

/*
 * Close the link and open it again on the node that a REDIRECT names. When that open fails the
 * address stays the node the link was on, and the next request dials it.
 */
static rrc_status_t follow(rrc_conn_t *c, const rr_net_redirect_t *r)
{
	char *target = rrci_str_copy(r->host);

	if (target == NULL) {
		return RRC_ERR_NOMEM;
	}

	char *was_host = c->host;
	uint16_t was_port = c->port;

	rrci_link_close(c);
	c->host = target;
	c->port = r->port;

	rrc_status_t rc = rrci_link_open(c);

	if (rc == RRC_OK) {
		rr_free(was_host);
		return RRC_OK;
	}

	rr_free(target);
	c->host = was_host;
	c->port = was_port;
	c->reopen = true;
	return rc;
}

rrc_status_t rrci_request(rrc_conn_t *c, uint8_t type, const uint8_t *body, size_t len,
                          uint8_t reply_type, uint8_t *reply, size_t cap, size_t *reply_len)
{
	uint32_t id = len >= 4 ? rr_get_le32(body) : 0;

	if (c->pub_count != 0) {
		return RRC_ERR_PENDING;
	}

	c->server_error = RRC_SRV_NONE;
	c->rejection.code = 0;
	c->rej_ext[0] = '\0';
	c->rej_text[0] = '\0';

	if (c->ssl == NULL && c->reopen) {
		rrc_status_t rc = rrci_link_open(c);

		if (rc != RRC_OK) {
			return rc;
		}

		c->reopen = false;
	}

	for (uint32_t attempt = 0; attempt <= c->max_redirects; attempt++) {
		uint8_t rtype = 0;
		size_t rlen = 0;
		rrc_status_t rc = c->ssl == NULL ? RRC_ERR_IO : rrci_link_send(c, type, body, len);

		if (rc == RRC_OK) {
			rc = rrci_link_recv(c, &rtype, reply, cap, &rlen);
		}

		/* The outcome is unknown and a late reply could pass for the next one: drop the link. */
		if (rc == RRC_ERR_TIMEOUT) {
			rrci_link_close(c);
			c->reopen = true;
		}

		if (rc != RRC_OK) {
			return rc;
		}

		if (rtype == RR_NET_FRAME_REDIRECT) {
			rr_net_redirect_t r;

			if (rr_net_redirect_decode(reply, rlen, &r) != RR_OK || r.request_id != id) {
				return RRC_ERR_PROTOCOL;
			}

			rrci_redirect_keep(c, &r);

			if (c->max_redirects == 0) {
				return RRC_ERR_REDIRECT;
			}

			rc = follow(c, &r);

			if (rc != RRC_OK) {
				return rc;
			}

			continue;
		}

		if (rtype == RR_NET_FRAME_ERROR) {
			rr_net_error_t e;

			if (rr_net_error_decode(reply, rlen, &e) != RR_OK ||
			    (e.request_id != id && e.request_id != 0)) {
				return RRC_ERR_PROTOCOL;
			}

			c->server_error = e.code;

			/* Request id 0: the node ended the connection and reads nothing after this frame. */
			if (e.request_id == 0) {
				rrci_link_close(c);
				c->reopen = true;
			}

			return RRC_ERR_SERVER;
		}

		if (rtype == RR_NET_FRAME_EXT_REJECTED) {
			rr_net_ext_rejected_t j;

			if (rr_net_ext_rejected_decode(reply, rlen, &j) != RR_OK || j.request_id != id) {
				return RRC_ERR_PROTOCOL;
			}

			c->rejection.code = j.code;
			snprintf(c->rej_ext, sizeof(c->rej_ext), "%s", j.ext);
			snprintf(c->rej_text, sizeof(c->rej_text), "%s", j.text);
			return RRC_ERR_REJECTED;
		}

		if (rtype != reply_type || rlen < 4 || rr_get_le32(reply) != id) {
			return RRC_ERR_PROTOCOL;
		}

		*reply_len = rlen;
		return RRC_OK;
	}

	return RRC_ERR_REDIRECTS;
}
