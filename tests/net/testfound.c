/* SPDX-License-Identifier: AGPL-3.0-only */

#include "testfound.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/client/rr_client.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/thread.h"

#define PORTS_MAX 16

struct rrt_found {
	char cert[256];
	char key[256];
	char ca[256];
	uint16_t ports[PORTS_MAX];
	int count;
	unsigned voters;
	uint16_t join_port;   /* 0 for a founding */
	int add;              /* rrc_node_add of join_port in place of rrc_found_joiner */
	uint32_t wait_ms;     /* rrc_found_wait on ports when not 0 */
	uint32_t late_ms;     /* the founding commits the last node this much later */
	int seen_leader_view; /* of the last rrc_found_wait */
	int seen_founded;
	rr_thread_t thread;
	atomic_int done;
	int rc;
	int join_status;       /* the rrc_status_t of rrc_found_joiner */
	int join_server_error; /* its out->server_error */
	const char *fail_step; /* the first failed step of a founding, NULL when none failed */
	uint16_t fail_port;
	int fail_status;
	int fail_server_error;
};

/* The options of a connection to port, NULL when one does not set. */
static rrc_options_t *options(const rrt_found_t *f, uint16_t port)
{
	rrc_options_t *o = NULL;

	if (rrc_options_new(&o) != RRC_OK || rrc_options_set_node(o, "127.0.0.1", port) != RRC_OK ||
	    rrc_options_set_tls(o, f->cert, f->key, f->ca) != RRC_OK) {
		rrc_options_free(o);
		return NULL;
	}

	return o;
}

/* The founding nodes at 127.0.0.1 and ports, NULL when the list does not build. */
static rrc_node_addrs_t *addrs(const rrt_found_t *f)
{
	rrc_node_addrs_t *list = NULL;
	rrc_status_t st = rrc_node_addrs_new(&list);

	for (int i = 0; st == RRC_OK && i < f->count; i++) {
		st = rrc_node_addrs_add(list, "127.0.0.1", f->ports[i]);
	}

	if (st != RRC_OK) {
		rrc_node_addrs_free(list);
		return NULL;
	}

	return list;
}

/* Keep the step of a founding that failed, for rrt_found_run to print. Returns 1. */
static int found_failed(rrt_found_t *f, const char *step, uint16_t port, rrc_status_t st,
                        const rrc_conn_t *c)
{
	f->fail_step = step;
	f->fail_port = port;
	f->fail_status = (int) st;
	f->fail_server_error = c != NULL ? rrc_last_server_error(c) : RRC_SRV_NONE;
	return 1;
}

static int found_all(rrt_found_t *f)
{
	uint32_t digest[PORTS_MAX];
	rrc_conn_t *conn[PORTS_MAX] = {NULL};
	rrc_found_settings_t *settings = NULL;
	rrc_node_addrs_t *list = addrs(f);
	int rc = 0;

	if (list == NULL || rrc_found_settings_new(&settings) != RRC_OK) {
		rc = found_failed(f, "build the request", 0, RRC_ERR_NOMEM, NULL);
	}

	for (int i = 0; i < f->count && rc == 0; i++) {
		rrc_options_t *o = options(f, f->ports[i]);
		rrc_status_t st = rrc_connect(o, &conn[i]);

		rrc_options_free(o);

		if (st != RRC_OK) {
			rc = found_failed(f, "connect", f->ports[i], st, NULL);
			break;
		}

		st = rrc_found_prepare(conn[i], f->voters, settings, list, &digest[i]);

		if (st != RRC_OK) {
			rc = found_failed(f, "prepare", f->ports[i], st, conn[i]);
		}
	}

	rrc_found_settings_free(settings);
	rrc_node_addrs_free(list);

	for (int i = 0; i < f->count && rc == 0; i++) {
		if (i == f->count - 1 && f->late_ms > 0) {
			rr_clock_sleep_ms(f->late_ms);
		}

		rrc_status_t st = rrc_found_commit(conn[i], digest[i]);

		if (st != RRC_OK) {
			rc = found_failed(f, "commit", f->ports[i], st, conn[i]);
		}
	}

	for (int i = 0; i < f->count; i++) {
		rrc_close(conn[i]);
	}

	return rc;
}

static int join_one(rrt_found_t *f)
{
	rrc_options_t *o = options(f, f->ports[0]);
	rrc_conn_t *c = NULL;
	const rrc_found_joiner_t *j = NULL;
	int rc = 1;

	f->join_status = rrc_connect(o, &c);

	if (f->join_status == RRC_OK) {
		f->join_status = rrc_found_joiner(c, o, "127.0.0.1", f->join_port, &j);
		f->join_server_error = j != NULL ? j->server_error : RRC_SRV_NONE;
		rc = f->join_status != RRC_OK;
		rrc_close(c);
	}

	rrc_options_free(o);
	return rc;
}

static int add_one(rrt_found_t *f)
{
	rrc_options_t *o = options(f, f->ports[0]);
	rrc_conn_t *c = NULL;
	int32_t id = 0;

	f->join_status = rrc_connect(o, &c);
	rrc_options_free(o);

	if (f->join_status == RRC_OK) {
		f->join_status = rrc_node_add(c, "127.0.0.1", f->join_port, 0, &id);
		f->join_server_error = rrc_last_server_error(c);
		rrc_close(c);
	}

	return f->join_status != RRC_OK;
}

static int wait_all(rrt_found_t *f)
{
	rrc_node_addrs_t *list = addrs(f);
	rrc_options_t *o = options(f, f->ports[0]);
	rrc_found_wait_t *seen = NULL;

	f->join_status =
	    o != NULL && list != NULL ? rrc_found_wait(o, list, f->wait_ms, &seen) : RRC_ERR_NOMEM;
	f->seen_leader_view = seen != NULL ? seen->leader_view : 0;
	f->seen_founded = seen != NULL ? seen->founded : 0;
	rrc_found_wait_free(seen);
	rrc_node_addrs_free(list);
	rrc_options_free(o);
	return f->join_status != RRC_OK;
}

static void *work(void *arg)
{
	rrt_found_t *f = arg;

	f->rc = f->wait_ms != 0     ? wait_all(f)
	        : f->add            ? add_one(f)
	        : f->join_port != 0 ? join_one(f)
	                            : found_all(f);
	atomic_store(&f->done, 1);
	return NULL;
}

static int start(rrt_found_t *f)
{
	if (rr_thread_create(&f->thread, work, f) != RR_OK) {
		free(f);
		return 1;
	}

	return 0;
}

static rrt_found_t *make(const char *cert, const char *key, const char *ca)
{
	rrt_found_t *f = calloc(1, sizeof(*f));

	if (f != NULL) {
		snprintf(f->cert, sizeof(f->cert), "%s", cert);
		snprintf(f->key, sizeof(f->key), "%s", key);
		snprintf(f->ca, sizeof(f->ca), "%s", ca);
	}

	return f;
}

int rrt_found_start_late(const char *cert, const char *key, const char *ca, const uint16_t *ports,
                         int count, unsigned voters, uint32_t late_ms, rrt_found_t **out)
{
	rrt_found_t *f = count > PORTS_MAX ? NULL : make(cert, key, ca);

	if (f == NULL) {
		return 1;
	}

	memcpy(f->ports, ports, (size_t) count * sizeof(ports[0]));
	f->count = count;
	f->voters = voters;
	f->late_ms = late_ms;
	*out = f;
	return start(f);
}

int rrt_found_start(const char *cert, const char *key, const char *ca, const uint16_t *ports,
                    int count, unsigned voters, rrt_found_t **out)
{
	return rrt_found_start_late(cert, key, ca, ports, count, voters, 0, out);
}

int rrt_join_start(const char *cert, const char *key, const char *ca, uint16_t cluster_port,
                   uint16_t join_port, rrt_found_t **out)
{
	rrt_found_t *f = make(cert, key, ca);

	if (f == NULL) {
		return 1;
	}

	f->ports[0] = cluster_port;
	f->count = 1;
	f->join_port = join_port;
	*out = f;
	return start(f);
}

int rrt_add_start(const char *cert, const char *key, const char *ca, uint16_t cluster_port,
                  uint16_t add_port, rrt_found_t **out)
{
	rrt_found_t *f = make(cert, key, ca);

	if (f == NULL) {
		return 1;
	}

	f->ports[0] = cluster_port;
	f->count = 1;
	f->join_port = add_port;
	f->add = 1;
	*out = f;
	return start(f);
}

int rrt_found_wait_start(const char *cert, const char *key, const char *ca, const uint16_t *ports,
                         int count, uint32_t wait_ms, rrt_found_t **out)
{
	rrt_found_t *f = count > PORTS_MAX || wait_ms == 0 ? NULL : make(cert, key, ca);

	if (f == NULL) {
		return 1;
	}

	memcpy(f->ports, ports, (size_t) count * sizeof(ports[0]));
	f->count = count;
	f->wait_ms = wait_ms;
	*out = f;
	return start(f);
}

void rrt_found_wait_result(const rrt_found_t *f, int *status, int *leader_view, int *founded)
{
	*status = f->join_status;
	*leader_view = f->seen_leader_view;
	*founded = f->seen_founded;
}

int rrt_found_poll(rrt_found_t *f, int *rc)
{
	if (!atomic_load(&f->done)) {
		return 0;
	}

	*rc = f->rc;
	return 1;
}

void rrt_join_result(const rrt_found_t *f, int *status, int *server_error)
{
	*status = f->join_status;
	*server_error = f->join_server_error;
}

void rrt_found_free(rrt_found_t *f)
{
	if (f != NULL) {
		rr_thread_join(&f->thread, NULL);
		free(f);
	}
}

int rrt_found_run(const char *cert, const char *key, const char *ca, const uint16_t *ports,
                  int count, unsigned voters)
{
	rrt_found_t *f = NULL;
	int rc = 1;

	if (rrt_found_start(cert, key, ca, ports, count, voters, &f) != 0) {
		fprintf(stderr, "rrt_found_run: the founding thread did not start\n");
		return 1;
	}

	rr_thread_join(&f->thread, NULL);
	rc = f->rc;

	if (rc != 0 && f->fail_step != NULL) {
		fprintf(stderr, "rrt_found_run: %s on 127.0.0.1:%u failed: %s, server error %s\n",
		        f->fail_step, (unsigned) f->fail_port, rrc_strerror((rrc_status_t) f->fail_status),
		        rrc_server_strerror(f->fail_server_error));
	}

	free(f);
	return rc;
}
