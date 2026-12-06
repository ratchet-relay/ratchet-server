/* SPDX-License-Identifier: AGPL-3.0-only */

#include <openssl/err.h>

#include "net_conn_internal.h"

static rr_net_io_t classify(const SSL *ssl, int rc)
{
	int err = SSL_get_error(ssl, rc);

	ERR_clear_error();

	if (err == SSL_ERROR_WANT_READ) {
		return RR_NET_IO_WANT_READ;
	}

	if (err == SSL_ERROR_WANT_WRITE) {
		return RR_NET_IO_WANT_WRITE;
	}

	return RR_NET_IO_CLOSED;
}

rr_net_io_t rr_net_conn_read(rr_net_conn_t *c, uint8_t *buf, size_t cap, size_t *n)
{
	*n = 0;
	ERR_clear_error();

	int rc = SSL_read_ex(c->ssl, buf, cap, n);

	if (rc == 1) {
		return RR_NET_IO_DONE;
	}

	*n = 0;
	return classify(c->ssl, rc);
}

rr_net_io_t rr_net_conn_write(rr_net_conn_t *c, const uint8_t *buf, size_t len, size_t *n)
{
	*n = 0;
	ERR_clear_error();

	int rc = SSL_write_ex(c->ssl, buf, len, n);

	if (rc == 1) {
		return RR_NET_IO_DONE;
	}

	*n = 0;
	return classify(c->ssl, rc);
}
