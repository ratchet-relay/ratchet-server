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
#include "ratchet/platform/thread.h"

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
	it.it_value.tv_usec = (suseconds_t) ms * 1000;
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

/* Sends without a pause for a second and a half, or until the other side is gone. */
static void *keep_sending(void *arg)
{
	const rr_socket_t *s = arg;
	static const uint8_t data[65536];
	uint64_t end = now_ms() + 1500u;

	while (now_ms() < end && write(s->fd, data, sizeof(data)) > 0) {
	}

	return NULL;
}

/* Resets the connection after 200 ms. */
static void *reset_later(void *arg)
{
	rr_socket_t *s = arg;
	const struct linger reset = {1, 0};

	rr_clock_sleep_ms(200);

	if (setsockopt(s->fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) != 0) {
		return arg;
	}

	rr_socket_close(s);
	return NULL;
}

static int test_finish(void)
{
	rr_socket_t listener;
	rr_socket_t near;
	rr_socket_t far;
	rr_socket_t closed = {-1};
	uint8_t data[10000];
	uint8_t got[8];
	uint64_t t0;
	rr_thread_t sender;
	void *unused = NULL;

	memset(data, 7, sizeof(data));
	CHECK(rr_socket_finish(&closed, 100) == RR_ERR_IO);

	/* A peer that sent data and does not close: the wait ends in time. */
	CHECK(pair(&listener, &near, &far) == 0);
	CHECK(write(far.fd, data, sizeof(data)) == (ssize_t) sizeof(data));
	CHECK(write(near.fd, "x", 1) == 1);
	t0 = now_ms();
	CHECK(rr_socket_finish(&near, 300) == RR_ERR_TIMEOUT);
	CHECK(now_ms() - t0 >= 280 && now_ms() - t0 < 1500);

	/* The peer reads the byte and then the end, while this side is still open. */
	CHECK(rr_socket_set_timeout(&far, 1000) == RR_OK);
	CHECK(read(far.fd, got, sizeof(got)) == 1 && got[0] == 'x');
	CHECK(read(far.fd, got, sizeof(got)) == 0);

	/* The unread data was dropped, so the close is no reset, which a read would report. */
	rr_socket_close(&near);
	rr_clock_sleep_ms(100);
	CHECK(read(far.fd, got, sizeof(got)) == 0);
	rr_socket_close(&far);
	rr_socket_close(&listener);

	/* A peer that closes after its data: done at once. */
	CHECK(pair(&listener, &near, &far) == 0);
	CHECK(write(far.fd, data, sizeof(data)) == (ssize_t) sizeof(data));
	rr_socket_close(&far);
	t0 = now_ms();
	CHECK(rr_socket_finish(&near, 5000) == RR_OK && now_ms() - t0 < 2000);
	rr_socket_close(&near);
	rr_socket_close(&listener);

	/* A peer that never stops sending does not hold the caller past the limit. */
	CHECK(pair(&listener, &near, &far) == 0);
	CHECK(rr_thread_create(&sender, keep_sending, &far) == RR_OK);
	t0 = now_ms();
	CHECK(rr_socket_finish(&near, 300) == RR_ERR_TIMEOUT);
	CHECK(now_ms() - t0 >= 280 && now_ms() - t0 < 1200);
	rr_socket_close(&near);
	CHECK(rr_thread_join(&sender, &unused) == RR_OK);
	rr_socket_close(&far);
	rr_socket_close(&listener);

	/* A peer that resets the connection: an error at once, not a wait to the limit. */
	CHECK(pair(&listener, &near, &far) == 0);
	CHECK(rr_thread_create(&sender, reset_later, &far) == RR_OK);
	t0 = now_ms();
	CHECK(rr_socket_finish(&near, 3000) == RR_ERR_IO);
	CHECK(now_ms() - t0 >= 150 && now_ms() - t0 < 1500);
	CHECK(rr_thread_join(&sender, &unused) == RR_OK && unused == NULL);
	rr_socket_close(&near);
	rr_socket_close(&listener);
	return 0;
}

static int test_resolve(void)
{
	rr_socket_addrs_t addrs;

	CHECK(rr_socket_resolve("127.0.0.1", 9, &addrs) == RR_OK && addrs.n == 1);
	CHECK(addrs.addr[0].len > 0 && addrs.addr[0].len <= sizeof(addrs.addr[0].bytes));
	CHECK(rr_socket_resolve("no-such-host.invalid", 9, &addrs) == RR_ERR_IO && addrs.n == 0);
	return 0;
}

int main(void)
{
	rr_socket_init();

	int rc = test_wait_readable();

	if (rc == 0) {
		rc = test_fail_reason();
	}

	if (rc == 0) {
		rc = test_finish();
	}

	if (rc == 0) {
		rc = test_resolve();
	}

	printf(rc == 0 ? "socket: all tests passed\n" : "socket: FAILED\n");
	return rc;
}
