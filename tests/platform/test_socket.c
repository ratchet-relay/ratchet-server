/* SPDX-License-Identifier: AGPL-3.0-only */

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "ratchet/core/macros.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/socket.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

static volatile sig_atomic_t alarms;

static void on_alarm(int sig)
{
	RR_UNUSED(sig);
	alarms = alarms + 1;
}

/* A SIGALRM in ms from now, with a handler that does not restart the interrupted call. */
static int alarm_in(uint32_t ms)
{
	struct sigaction sa;
	struct itimerval it;

	memset(&sa, 0, sizeof(sa));
	memset(&it, 0, sizeof(it));
	sa.sa_handler = on_alarm;
	sigemptyset(&sa.sa_mask);
	it.it_value.tv_usec = (suseconds_t) (ms * 1000u);
	alarms = 0;
	return sigaction(SIGALRM, &sa, NULL) == 0 && setitimer(ITIMER_REAL, &it, NULL) == 0 ? 0 : 1;
}

static uint64_t now_ms(void)
{
	uint64_t us = 0;

	return rr_clock_monotonic_us(&us) == RR_OK ? us / 1000u : 0;
}

static int pair(rr_socket_t *listener, rr_socket_t *near, rr_socket_t *far)
{
	uint16_t port = 0;

	CHECK(rr_socket_listen("127.0.0.1", 0, listener) == RR_OK);
	CHECK(rr_socket_port(listener, &port) == RR_OK);
	CHECK(rr_socket_connect("127.0.0.1", port, 2000, near) == RR_OK);
	CHECK(rr_socket_accept(listener, 2000, far) == RR_OK);
	return 0;
}

static int test_wait_readable(void)
{
	rr_socket_t listener;
	rr_socket_t near;
	rr_socket_t far;
	uint64_t t0;

	CHECK(pair(&listener, &near, &far) == 0);

	/* Nothing to read: the wait takes its time, and 0 does not wait. */
	t0 = now_ms();
	CHECK(rr_socket_wait_readable(&near, 200) == RR_ERR_TIMEOUT);
	CHECK(now_ms() - t0 >= 180);
	t0 = now_ms();
	CHECK(rr_socket_wait_readable(&near, 0) == RR_ERR_TIMEOUT);
	CHECK(now_ms() - t0 < 150);

	/* A signal does not end the wait or shorten it. */
	CHECK(alarm_in(400) == 0);
	t0 = now_ms();
	CHECK(rr_socket_wait_readable(&near, 600) == RR_ERR_TIMEOUT);
	CHECK(alarms == 1 && now_ms() - t0 >= 580 && now_ms() - t0 < 900);

	/* A byte, and then the close of the peer, make a read possible at once. */
	CHECK(write(far.fd, "x", 1) == 1);
	t0 = now_ms();
	CHECK(rr_socket_wait_readable(&near, 2000) == RR_OK);
	CHECK(rr_socket_wait_readable(&near, 0) == RR_OK);
	CHECK(now_ms() - t0 < 1500);
	CHECK(read(near.fd, &t0, 1) == 1);
	CHECK(rr_socket_wait_readable(&near, 0) == RR_ERR_TIMEOUT);
	rr_socket_close(&far);
	CHECK(rr_socket_wait_readable(&near, 2000) == RR_OK);

	rr_socket_close(&near);
	rr_socket_close(&listener);
	return 0;
}

static int test_fail_reason(void)
{
	rr_socket_t listener;
	rr_socket_t near;
	rr_socket_t far;
	char byte = 0;
	int closed;

	CHECK(pair(&listener, &near, &far) == 0);

	CHECK(rr_socket_set_timeout(&near, 100) == RR_OK);
	CHECK(recv(near.fd, &byte, 1, 0) == -1);
	CHECK(rr_socket_fail_reason() == RR_SOCKET_FAIL_TIMEOUT);

	CHECK(rr_socket_set_timeout(&near, 2000) == RR_OK);
	CHECK(alarm_in(100) == 0);
	CHECK(recv(near.fd, &byte, 1, 0) == -1);
	CHECK(alarms == 1 && rr_socket_fail_reason() == RR_SOCKET_FAIL_INTERRUPTED);

	closed = near.fd;
	rr_socket_close(&near);
	CHECK(recv(closed, &byte, 1, 0) == -1);
	CHECK(rr_socket_fail_reason() == RR_SOCKET_FAIL_OTHER);

	rr_socket_close(&far);
	rr_socket_close(&listener);
	return 0;
}

int main(void)
{
	int rc = test_wait_readable();

	if (rc == 0) {
		rc = test_fail_reason();
	}

	printf(rc == 0 ? "socket: all tests passed\n" : "socket: FAILED\n");
	return rc;
}
