#include <string.h>

#include "client_conn_internal.h"
#include "core/endian.h"
#include "core/mem.h"
#include "net/client_frame.h"
#include "platform/clock.h"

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

	for (uint32_t attempt = 0; attempt <= c->max_redirects; attempt++) {
		uint8_t rtype = 0;
		size_t rlen = 0;
		rrc_status_t rc = c->ssl == NULL ? RRC_ERR_IO : rrci_link_send(c, type, body, len);

		if (rc == RRC_OK) {
			rc = rrci_link_recv(c, &rtype, reply, cap, &rlen);
		}

		if (rc != RRC_OK) {
			return rc;
		}

		if (rtype == RR_NET_FRAME_REDIRECT) {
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

			if (e.code == RR_NET_ERR_NO_LEADER) {
				rr_clock_sleep_ms(RRC_RETRY_WAIT_MS * (attempt + 1));
				continue;
			}

			c->server_error = e.code;
			return RRC_ERR_SERVER;
		}

		if (rtype != reply_type || rlen < 4 || rr_get_le32(reply) != id) {
			return RRC_ERR_PROTOCOL;
		}

		*reply_len = rlen;
		return RRC_OK;
	}

	return RRC_ERR_REDIRECTS;
}
