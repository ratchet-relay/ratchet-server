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
	uint16_t join_port; /* 0 for a founding */
	int add;            /* rrc_node_add of join_port in place of rrc_found_joiner */
	uint32_t wait_ms;   /* rrc_found_wait on ports when not 0 */
	uint32_t late_ms;   /* the founding commits the last node this much later */
	rrc_found_wait_t seen;
	rr_thread_t thread;
	atomic_int done;
	int rc;
	int join_status;       /* the rrc_status_t of rrc_found_joiner */
	int join_server_error; /* its out->server_error */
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

static int found_all(rrt_found_t *f)
{
	rrc_found_node_t list[PORTS_MAX];
	uint32_t digest[PORTS_MAX];
	rrc_conn_t *conn[PORTS_MAX] = {NULL};
	rrc_cluster_settings_t settings;
	int rc = 0;

	rrc_cluster_settings_default(&settings);

	for (int i = 0; i < f->count; i++) {
		list[i].port = f->ports[i];
		snprintf(list[i].host, sizeof(list[i].host), "127.0.0.1");
	}

	for (int i = 0; i < f->count && rc == 0; i++) {
		rrc_options_t *o = options(f, f->ports[i]);

		rc = rrc_connect(o, &conn[i]) != RRC_OK ||
		     rrc_found_prepare(conn[i], f->voters, &settings, list, (size_t) f->count,
		                       &digest[i]) != RRC_OK;
		rrc_options_free(o);
	}

	for (int i = 0; i < f->count && rc == 0; i++) {
		if (i == f->count - 1 && f->late_ms > 0) {
			rr_clock_sleep_ms(f->late_ms);
		}

		rc = rrc_found_commit(conn[i], digest[i]) != RRC_OK;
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
	rrc_found_joiner_t j;
	int rc = 1;

	f->join_status = rrc_connect(o, &c);

	if (f->join_status == RRC_OK) {
		f->join_status = rrc_found_joiner(c, o, "127.0.0.1", f->join_port, &j);
		f->join_server_error = j.server_error;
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
	rrc_found_node_t list[PORTS_MAX];
	rrc_options_t *o = options(f, f->ports[0]);

	for (int i = 0; i < f->count; i++) {
		list[i].port = f->ports[i];
		snprintf(list[i].host, sizeof(list[i].host), "127.0.0.1");
	}

	f->join_status = o != NULL ? rrc_found_wait(o, list, (size_t) f->count, f->wait_ms, &f->seen)
	                           : RRC_ERR_NOMEM;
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
	*leader_view = f->seen.leader_view;
	*founded = f->seen.founded;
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
		return 1;
	}

	rr_thread_join(&f->thread, NULL);
	rc = f->rc;
	free(f);
	return rc;
}
