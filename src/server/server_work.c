/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/client.h"
#include "ratchet/net/protocol.h"
#include "ratchet/platform/cond.h"
#include "ratchet/platform/mutex.h"
#include "ratchet/platform/thread.h"
#include "server_client_internal.h"
#include "server_state_internal.h"

struct rr_srvwork {
	struct rr_server *srv;
	rr_mutex_t mu;
	rr_cond_t cv;
	client_req_t *head; /* under mu, oldest first */
	client_req_t *tail;
	bool stopping; /* under mu */
	bool joined;
	uint32_t started;
	uint32_t count;
	rr_thread_t threads[]; /* count of them */
};

static void refuse(client_req_t *req, uint16_t code)
{
	rr_srvcl_set_error(req->reply, rr_srvcl_request_id(req->body, req->len), code);
	rr_net_client_complete(req->net);
}

static client_req_t *take(rr_srvwork_t *w)
{
	client_req_t *req = NULL;
	rr_status_t st = rr_mutex_lock(&w->mu);

	if (st != RR_OK) {
		RR_LOG_ERROR("a client worker stops: the lock failed, status %d", (int) st);
		return NULL;
	}

	while (w->head == NULL && !w->stopping && st == RR_OK) {
		st = rr_cond_wait(&w->cv, &w->mu);
	}

	if (w->head != NULL && !w->stopping) {
		req = w->head;
		w->head = req->work_next;
		w->tail = w->head != NULL ? w->tail : NULL;
		req->work_next = NULL;
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("a client worker stops: the wait failed, status %d", (int) st);
	}

	rr_status_t un = rr_mutex_unlock(&w->mu);

	RR_UNUSED(un);
	return req;
}

static void *work_main(void *arg)
{
	rr_srvwork_t *w = arg;

	for (client_req_t *req = take(w); req != NULL; req = take(w)) {
		rr_srvcl_work(w->srv, req);
	}

	return NULL;
}

rr_status_t rr_srvwork_start(struct rr_server *srv, uint32_t threads)
{
	if (threads == 0 || threads > RR_CLIENT_WORKER_THREADS_MAX) {
		RR_LOG_ERROR("cannot start the client workers (client_worker_threads = %u)",
		             (unsigned) threads);
		return RR_ERR_INVALID;
	}

	rr_srvwork_t *w = rr_zalloc(RR_MEM_NET, 1, sizeof(*w) + threads * sizeof(rr_thread_t));

	if (w == NULL) {
		return RR_ERR_NOMEM;
	}

	w->srv = srv;
	w->count = threads;

	rr_status_t st = rr_mutex_init(&w->mu);

	if (st != RR_OK) {
		rr_free(w);
		return st;
	}

	st = rr_cond_init(&w->cv);

	if (st != RR_OK) {
		rr_mutex_destroy(&w->mu);
		rr_free(w);
		return st;
	}

	srv->work = w;

	for (uint32_t i = 0; i < threads && st == RR_OK; i++) {
		st = rr_thread_create(&w->threads[i], work_main, w);
		w->started += st == RR_OK ? 1u : 0u;
	}

	if (st != RR_OK) {
		RR_LOG_ERROR("cannot start a client worker thread, status %d (client_worker_threads = %u)",
		             (int) st, (unsigned) threads);
	}

	return st;
}

void rr_srvwork_post(struct rr_server *srv, client_req_t *req)
{
	rr_srvwork_t *w = srv->work;

	if (w == NULL || rr_mutex_lock(&w->mu) != RR_OK) {
		RR_LOG_ERROR("cannot hand a client request to a worker");
		refuse(req, RR_NET_ERR_INTERNAL);
		return;
	}

	if (w->stopping) {
		rr_status_t st = rr_mutex_unlock(&w->mu);

		RR_UNUSED(st);
		refuse(req, RR_NET_ERR_STOPPING);
		return;
	}

	req->work_next = NULL;

	if (w->tail != NULL) {
		w->tail->work_next = req;
	} else {
		w->head = req;
	}

	w->tail = req;

	rr_status_t st = rr_cond_signal(&w->cv);

	RR_UNUSED(st);
	st = rr_mutex_unlock(&w->mu);
	RR_UNUSED(st);
}

void rr_srvwork_stop(struct rr_server *srv)
{
	rr_srvwork_t *w = srv->work;

	if (w == NULL || w->joined) {
		return;
	}

	client_req_t *list = NULL;

	if (rr_mutex_lock(&w->mu) != RR_OK) {
		RR_LOG_ERROR("cannot stop the client workers: the lock failed");
		return;
	}

	w->stopping = true;
	list = w->head;
	w->head = NULL;
	w->tail = NULL;

	rr_status_t st = rr_cond_broadcast(&w->cv);

	RR_UNUSED(st);
	st = rr_mutex_unlock(&w->mu);
	RR_UNUSED(st);

	while (list != NULL) {
		client_req_t *req = list;

		list = req->work_next;
		refuse(req, RR_NET_ERR_STOPPING);
	}

	for (uint32_t i = 0; i < w->started; i++) {
		st = rr_thread_join(&w->threads[i], NULL);
		RR_UNUSED(st);
	}

	w->joined = true;
}

void rr_srvwork_destroy(struct rr_server *srv)
{
	rr_srvwork_t *w = srv->work;

	if (w == NULL) {
		return;
	}

	rr_srvwork_stop(srv);

	if (!w->joined) {
		return;
	}

	rr_cond_destroy(&w->cv);
	rr_mutex_destroy(&w->mu);
	srv->work = NULL;
	rr_free(w);
}
