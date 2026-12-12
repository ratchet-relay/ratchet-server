/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "ratchet/platform/clock.h"
#include "ratchet/platform/evloop.h"
#include "ratchet/platform/fd_limit.h"
#include "ratchet/platform/socket.h"
#include "ratchet/platform/thread.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define IDLE_SOCKETS 1000

static uint64_t now_ms(void)
{
	uint64_t us = 0;

	return rr_clock_monotonic_us(&us) == RR_OK ? us / 1000u : 0;
}

static int pair(rr_socket_t *near, rr_socket_t *far)
{
	rr_socket_t listener;
	uint16_t port = 0;

	CHECK(rr_socket_listen("127.0.0.1", 0, &listener) == RR_OK);
	CHECK(rr_socket_port(&listener, &port) == RR_OK);
	CHECK(rr_socket_connect("127.0.0.1", port, 2000, near) == RR_OK);
	CHECK(rr_socket_accept(&listener, 2000, far) == RR_OK);
	rr_socket_close(&listener);
	return 0;
}

static int wait_one(const rr_evloop_t *l, uint32_t ms, rr_evloop_event_t *ev, size_t *n)
{
	bool woken = false;

	CHECK(rr_evloop_wait(l, ms, ev, 4, n, &woken) == RR_OK);
	CHECK(!woken);
	return 0;
}

static int test_readiness(void)
{
	rr_evloop_t l;
	rr_socket_t near;
	rr_socket_t far;
	rr_evloop_event_t ev[4];
	size_t n = 0;
	int tok = 0;
	int tok2 = 0;
	char b[2];

	CHECK(rr_evloop_create(&l) == RR_OK);
	CHECK(pair(&near, &far) == 0);

	/* READ only: a writable socket with nothing to read reports nothing. */
	CHECK(rr_evloop_add(&l, &near, RR_EVLOOP_READ, &tok) == RR_OK);
	CHECK(wait_one(&l, 100, ev, &n) == 0 && n == 0);

	/* Data from the peer: READ with the token. */
	CHECK(write(far.fd, "xy", 2) == 2);
	CHECK(wait_one(&l, 2000, ev, &n) == 0 && n == 1);
	CHECK(ev[0].token == &tok && ev[0].events == RR_EVLOOP_READ);

	/* Level-triggered: half read, still reported. */
	CHECK(read(near.fd, b, 1) == 1);
	CHECK(wait_one(&l, 2000, ev, &n) == 0 && n == 1 && ev[0].token == &tok);
	CHECK(read(near.fd, b, 1) == 1);
	CHECK(wait_one(&l, 100, ev, &n) == 0 && n == 0);

	/* Modify turns WRITE on with a new token, then off again. */
	CHECK(rr_evloop_modify(&l, &near, RR_EVLOOP_READ | RR_EVLOOP_WRITE, &tok2) == RR_OK);
	CHECK(wait_one(&l, 2000, ev, &n) == 0 && n == 1);
	CHECK(ev[0].token == &tok2 && ev[0].events == RR_EVLOOP_WRITE);
	CHECK(rr_evloop_modify(&l, &near, RR_EVLOOP_READ, &tok) == RR_OK);
	CHECK(wait_one(&l, 100, ev, &n) == 0 && n == 0);

	/* Interest 0 keeps it registered and quiet. */
	CHECK(rr_evloop_modify(&l, &near, 0, &tok) == RR_OK);
	CHECK(write(far.fd, "z", 1) == 1);
	CHECK(wait_one(&l, 100, ev, &n) == 0 && n == 0);
	CHECK(rr_evloop_modify(&l, &near, RR_EVLOOP_READ, &tok) == RR_OK);
	CHECK(wait_one(&l, 2000, ev, &n) == 0 && n == 1 && ev[0].token == &tok);
	CHECK(read(near.fd, b, 1) == 1);

	/* Removed: data no longer reported. */
	CHECK(rr_evloop_remove(&l, &near) == RR_OK);
	CHECK(write(far.fd, "w", 1) == 1);
	CHECK(wait_one(&l, 100, ev, &n) == 0 && n == 0);

	/* A peer close is a read (of the end), with READ wanted. */
	CHECK(read(near.fd, b, 1) == 1);
	CHECK(rr_evloop_add(&l, &near, RR_EVLOOP_READ, &tok) == RR_OK);
	rr_socket_close(&far);
	CHECK(wait_one(&l, 2000, ev, &n) == 0 && n == 1);
	CHECK(ev[0].token == &tok && (ev[0].events & RR_EVLOOP_READ) != 0);
	CHECK(read(near.fd, b, 1) == 0);
	CHECK(rr_evloop_remove(&l, &near) == RR_OK);

	rr_socket_close(&near);
	rr_evloop_destroy(&l);
	return 0;
}

static int test_writable(void)
{
	rr_evloop_t l;
	rr_socket_t near;
	rr_socket_t far;
	rr_evloop_event_t ev[4];
	size_t n = 0;
	int tok = 0;

	CHECK(rr_evloop_create(&l) == RR_OK);
	CHECK(pair(&near, &far) == 0);
	CHECK(rr_evloop_add(&l, &near, RR_EVLOOP_WRITE, &tok) == RR_OK);
	CHECK(wait_one(&l, 2000, ev, &n) == 0 && n == 1);
	CHECK(ev[0].token == &tok && ev[0].events == RR_EVLOOP_WRITE);
	CHECK(rr_evloop_remove(&l, &near) == RR_OK);
	rr_socket_close(&near);
	rr_socket_close(&far);
	rr_evloop_destroy(&l);
	return 0;
}

static void *wake_later(void *arg)
{
	const rr_evloop_t *l = arg;

	rr_clock_sleep_ms(100);
	rr_evloop_wake(l);
	return NULL;
}

static int test_wake_and_timeout(void)
{
	rr_evloop_t l;
	rr_evloop_event_t ev[4];
	size_t n = 1;
	bool woken = true;
	rr_thread_t waker;
	void *unused = NULL;

	CHECK(rr_evloop_create(&l) == RR_OK);
	CHECK(rr_evloop_wait(&l, 10, ev, 0, &n, &woken) == RR_ERR_INVALID);

	/* Nothing ready: the wait takes its time. */
	uint64_t t0 = now_ms();

	CHECK(rr_evloop_wait(&l, 50, ev, 4, &n, &woken) == RR_OK && n == 0 && !woken);
	CHECK(now_ms() - t0 >= 40 && now_ms() - t0 < 1000);

	/* A wake from another thread ends a long wait at once. */
	CHECK(rr_thread_create(&waker, wake_later, &l) == RR_OK);
	t0 = now_ms();
	CHECK(rr_evloop_wait(&l, 10000, ev, 4, &n, &woken) == RR_OK);
	CHECK(woken && n == 0 && now_ms() - t0 < 1000);
	CHECK(rr_thread_join(&waker, &unused) == RR_OK);

	/* Many wakes count as one, and a reported wake is used up. */
	rr_evloop_wake(&l);
	rr_evloop_wake(&l);
	rr_evloop_wake(&l);
	CHECK(rr_evloop_wait(&l, 2000, ev, 4, &n, &woken) == RR_OK && woken && n == 0);
	t0 = now_ms();
	CHECK(rr_evloop_wait(&l, 100, ev, 4, &n, &woken) == RR_OK && !woken && n == 0);
	CHECK(now_ms() - t0 >= 80);

	rr_evloop_destroy(&l);
	return 0;
}

static int test_cap(void)
{
	rr_evloop_t l;
	rr_socket_t near[3];
	rr_socket_t far[3];
	rr_evloop_event_t ev[4];
	int tok[3];
	int mark = 0;
	size_t n = 0;
	bool woken = false;

	CHECK(rr_evloop_create(&l) == RR_OK);

	for (int i = 0; i < 3; i++) {
		CHECK(pair(&near[i], &far[i]) == 0);
		CHECK(rr_evloop_add(&l, &near[i], RR_EVLOOP_READ, &tok[i]) == RR_OK);
		CHECK(write(far[i].fd, "x", 1) == 1);
	}

	rr_clock_sleep_ms(50);
	ev[2].token = &mark;
	CHECK(rr_evloop_wait(&l, 2000, ev, 2, &n, &woken) == RR_OK && n == 2);
	CHECK(ev[2].token == &mark && ev[0].token != ev[1].token);

	/* Not read, so all three are still ready. */
	CHECK(rr_evloop_wait(&l, 2000, ev, 4, &n, &woken) == RR_OK && n == 3);

	for (int i = 0; i < 3; i++) {
		CHECK(rr_evloop_remove(&l, &near[i]) == RR_OK);
		rr_socket_close(&near[i]);
		rr_socket_close(&far[i]);
	}

	rr_evloop_destroy(&l);
	return 0;
}

static int test_many_idle(void)
{
	static int fds[IDLE_SOCKETS][2];
	static int tok[IDLE_SOCKETS];
	rr_evloop_t l;
	rr_evloop_event_t ev[RR_EVLOOP_BATCH_MAX];
	uint64_t limit = 0;
	size_t n = 0;
	bool woken = false;

	CHECK(rr_fd_limit_raise(&limit) == RR_OK);

	if (limit < 2 * IDLE_SOCKETS + 100) {
		fprintf(stderr, "FAIL open file limit %llu is under %d\n", (unsigned long long) limit,
		        2 * IDLE_SOCKETS + 100);
		return 1;
	}

	CHECK(rr_evloop_create(&l) == RR_OK);

	for (int i = 0; i < IDLE_SOCKETS; i++) {
		CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fds[i]) == 0);

		rr_socket_t s = {fds[i][0]};

		CHECK(rr_evloop_add(&l, &s, RR_EVLOOP_READ, &tok[i]) == RR_OK);
	}

	CHECK(write(fds[537][1], "x", 1) == 1);
	CHECK(rr_evloop_wait(&l, 2000, ev, RR_EVLOOP_BATCH_MAX, &n, &woken) == RR_OK);
	CHECK(n == 1 && ev[0].token == &tok[537] && ev[0].events == RR_EVLOOP_READ);

	for (int i = 0; i < IDLE_SOCKETS; i++) {
		rr_socket_t s = {fds[i][0]};

		CHECK(rr_evloop_remove(&l, &s) == RR_OK);
		CHECK(close(fds[i][0]) == 0 && close(fds[i][1]) == 0);
	}

	rr_evloop_destroy(&l);
	return 0;
}

/* Waits up to ms for the started connect to report WRITE; *ready false when it did not. */
static int wait_connect(const rr_evloop_t *l, const rr_socket_t *s, uint32_t ms, bool *ready)
{
	rr_evloop_event_t ev[4];
	size_t n = 0;
	int tok = 0;

	CHECK(rr_evloop_add(l, s, RR_EVLOOP_WRITE, &tok) == RR_OK);
	CHECK(wait_one(l, ms, ev, &n) == 0);
	CHECK(rr_evloop_remove(l, s) == RR_OK);
	*ready = n == 1 && ev[0].token == &tok;
	return 0;
}

static int test_connect_start(void)
{
	rr_evloop_t l;
	rr_socket_t listener;
	rr_socket_t s;
	rr_socket_t far;
	rr_socket_addrs_t addrs;
	uint16_t port = 0;
	bool ready = false;
	bool up = false;

	CHECK(rr_evloop_create(&l) == RR_OK);
	CHECK(rr_socket_listen("127.0.0.1", 0, &listener) == RR_OK);
	CHECK(rr_socket_port(&listener, &port) == RR_OK);
	CHECK(rr_socket_resolve("127.0.0.1", port, &addrs) == RR_OK && addrs.n == 1);

	/* A listening port: the connect comes up. */
	CHECK(rr_socket_connect_start(&addrs.addr[0], &s) == RR_OK);
	CHECK(wait_connect(&l, &s, 2000, &ready) == 0 && ready);
	CHECK(rr_socket_connect_finish(&s, &up) == RR_OK && up);
	CHECK(rr_socket_accept(&listener, 2000, &far) == RR_OK);
	CHECK(write(s.fd, "x", 1) == 1);
	rr_socket_close(&far);
	rr_socket_close(&s);

	/* A closed port: refused, at once or when it finishes. */
	rr_socket_close(&listener);
	rr_status_t st = rr_socket_connect_start(&addrs.addr[0], &s);

	if (st == RR_OK) {
		CHECK(wait_connect(&l, &s, 2000, &ready) == 0 && ready);
		CHECK(rr_socket_connect_finish(&s, &up) == RR_ERR_IO && !up);
		rr_socket_close(&s);
	} else {
		CHECK(st == RR_ERR_IO && s.fd == -1);
	}

	rr_evloop_destroy(&l);
	return 0;
}

/* A listener whose backlog is full drops new connects, so one stays in progress. */
static int test_connect_in_progress(void)
{
	rr_evloop_t l;
	rr_socket_t listener;
	rr_socket_t s[16];
	rr_socket_addrs_t addrs;
	uint16_t port = 0;
	int started = 0;
	int pending = -1;
	bool ready = true;
	bool up = true;

	CHECK(rr_evloop_create(&l) == RR_OK);
	CHECK(rr_socket_listen("127.0.0.1", 0, &listener) == RR_OK);
	CHECK(listen(listener.fd, 1) == 0);
	CHECK(rr_socket_port(&listener, &port) == RR_OK);
	CHECK(rr_socket_resolve("127.0.0.1", port, &addrs) == RR_OK);

	while (started < 16 && pending < 0) {
		CHECK(rr_socket_connect_start(&addrs.addr[0], &s[started]) == RR_OK);
		CHECK(wait_connect(&l, &s[started], 300, &ready) == 0);

		if (!ready) {
			pending = started;
		}

		started++;
	}

	if (pending < 0) {
		fprintf(stderr, "FAIL no connect stayed in progress against a full backlog\n");
		return 1;
	}

	CHECK(rr_socket_connect_finish(&s[pending], &up) == RR_OK && !up);

	/* The listener goes: the next try of the waiting connect is refused, and finish says so. */
	rr_socket_close(&listener);
	CHECK(wait_connect(&l, &s[pending], 10000, &ready) == 0 && ready);
	CHECK(rr_socket_connect_finish(&s[pending], &up) == RR_ERR_IO && !up);

	for (int i = 0; i < started; i++) {
		rr_socket_close(&s[i]);
	}

	rr_evloop_destroy(&l);
	return 0;
}

int main(void)
{
	rr_socket_init();

	int rc = test_readiness();

	if (rc == 0) {
		rc = test_writable();
	}

	if (rc == 0) {
		rc = test_wake_and_timeout();
	}

	if (rc == 0) {
		rc = test_cap();
	}

	if (rc == 0) {
		rc = test_many_idle();
	}

	if (rc == 0) {
		rc = test_connect_start();
	}

	if (rc == 0) {
		rc = test_connect_in_progress();
	}

	printf(rc == 0 ? "evloop: all tests passed\n" : "evloop: FAILED\n");
	return rc;
}
