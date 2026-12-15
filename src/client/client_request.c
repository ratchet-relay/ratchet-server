/* SPDX-License-Identifier: Apache-2.0 */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client_frame.h"
#include "ratchet/platform/clock.h"

/* Close the link and open it again on the node that a REDIRECT names. */
static rrc_status_t follow(rrc_conn_t *c, const uint8_t *body, size_t len)
{
	rr_net_redirect_t r;

	if (rr_net_redirect_decode(body, len, &r) != RR_OK) {
		return RRC_ERR_PROTOCOL;
	}

	char *host = rrci_str_copy(r.host);

	if (host == NULL) {
		return RRC_ERR_NOMEM;
	}

	rrci_link_close(c);
	rr_free(c->host);
	c->host = host;
	c->port = r.port;
	return rrci_link_open(c);
}

rrc_status_t rrci_request(rrc_conn_t *c, uint8_t type, const uint8_t *body, size_t len,
                          uint8_t reply_type, uint8_t *reply, size_t cap, size_t *reply_len)
{
	uint32_t id = len >= 4 ? rr_get_le32(body) : 0;

	c->server_error = RRC_SRV_NONE;
	memset(&c->rejection, 0, sizeof(c->rejection));

	bool no_leader = false;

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
			no_leader = false;
			rc = follow(c, reply, rlen);

			if (rc != RRC_OK) {
				return rc;
			}

			continue;
		}

		if (rtype == RR_NET_FRAME_ERROR) {
			rr_net_error_t e;

			if (rr_net_error_decode(reply, rlen, &e) != RR_OK || e.request_id != id) {
				return RRC_ERR_PROTOCOL;
			}

			if (e.code != RR_NET_ERR_NO_LEADER) {
				c->server_error = e.code;
				return RRC_ERR_SERVER;
			}

			no_leader = true;

			if (attempt < c->max_redirects) {
				rr_clock_sleep_ms(RRC_RETRY_WAIT_MS * (attempt + 1));
			}

			continue;
		}

		if (rtype == RR_NET_FRAME_EXT_REJECTED) {
			rr_net_ext_rejected_t j;

			if (rr_net_ext_rejected_decode(reply, rlen, &j) != RR_OK || j.request_id != id) {
				return RRC_ERR_PROTOCOL;
			}

			c->rejection.code = j.code;
			snprintf(c->rejection.ext, sizeof(c->rejection.ext), "%s", j.ext);
			snprintf(c->rejection.text, sizeof(c->rejection.text), "%s", j.text);
			return RRC_ERR_REJECTED;
		}

		if (rtype != reply_type || rlen < 4 || rr_get_le32(reply) != id) {
			return RRC_ERR_PROTOCOL;
		}

		*reply_len = rlen;
		return RRC_OK;
	}

	if (!no_leader) {
		return RRC_ERR_REDIRECTS;
	}

	c->server_error = RRC_SRV_NO_LEADER;
	return RRC_ERR_SERVER;
}
