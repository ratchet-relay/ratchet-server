/* SPDX-License-Identifier: AGPL-3.0-only */

#include <openssl/ssl.h>

#include "net_conn_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/wakeup.h"

#define STOP_CHECK_MS 100u /* how long a wait goes before it looks at the stop flag again */

void rr_net_conn_free(rr_net_conn_t *c)
{
	if (c == NULL) {
		return;
	}

	SSL_free(c->ssl);
	rr_socket_close(&c->sock);
	rr_free(c);
}

/* Step the handshake, waiting on its socket, until it ends or limit_ms is spent in all. */
static rr_status_t run(rr_net_hs_t *h, uint32_t limit_ms, const _Atomic bool *stop)
{
	const uint64_t limit_us = (uint64_t) limit_ms * 1000u;
	uint64_t start = 0;

	/* A wait for real I/O: the monotonic clock. */
	rr_status_t st = rr_clock_monotonic_us(&start);

	while (st == RR_OK) {
		rr_net_io_t want = RR_NET_IO_DONE;

		st = rr_net_hs_step(h, &want);

		if (st != RR_OK || want == RR_NET_IO_DONE) {
			return st;
		}

		uint64_t now = 0;

		st = rr_clock_monotonic_us(&now);

		if (st == RR_OK && now - start >= limit_us) {
			st = RR_ERR_TIMEOUT;
		} else if (st == RR_OK && stop != NULL && atomic_load(stop)) {
			st = RR_ERR_IO;
		}

		if (st != RR_OK) {
			break;
		}

		uint64_t left_ms = (limit_us - (now - start) + 999u) / 1000u;
		uint32_t wait_ms =
		    left_ms < STOP_CHECK_MS || stop == NULL ? (uint32_t) left_ms : STOP_CHECK_MS;
		rr_wait_result_t r;

		st = rr_socket_wait(&h->conn->sock, NULL, want == RR_NET_IO_WANT_READ,
		                    want == RR_NET_IO_WANT_WRITE, wait_ms, &r);
	}

	rr_net_hs_end(h);
	return st;
}

rr_status_t rr_net_conn_dial(const rr_net_tls_t *t, const char *host, uint16_t port,
                             int32_t expect_id, uint32_t my_id, bool my_fresh, uint32_t connect_ms,
                             uint32_t handshake_ms, const _Atomic bool *stop, rr_net_conn_t **out)
{
	rr_socket_t sock;
	rr_status_t st = rr_socket_connect(host, port, connect_ms, &sock);
	rr_net_hs_t h;

	if (st == RR_OK) {
		st = rr_net_hs_start_dial(&h, t, sock, host, port, expect_id, my_id, my_fresh);
	}

	if (st == RR_OK) {
		st = run(&h, handshake_ms, stop);
	}

	if (st == RR_OK) {
		*out = rr_net_hs_take(&h);
	}

	return st;
}

rr_status_t rr_net_conn_accept(const rr_net_tls_t *t, rr_socket_t sock, uint32_t my_id,
                               bool my_fresh, bool allow_clients, uint32_t timeout_ms,
                               const _Atomic bool *stop, rr_net_accepted_t *out)
{
	rr_net_hs_t h;
	rr_status_t st = rr_net_hs_start_accept(&h, t, sock, my_id, my_fresh, allow_clients, out);

	if (st == RR_OK) {
		st = run(&h, timeout_ms, stop);
	}

	if (st == RR_OK) {
		out->conn = rr_net_hs_take(&h);
	}

	return st;
}
