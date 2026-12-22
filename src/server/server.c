/* SPDX-License-Identifier: AGPL-3.0-only */

#include "ratchet/server/server.h"
#include "ratchet/server/snapshot.h"

#include "ratchet/core/log.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/node_id.h"
#include "ratchet/net/node_address.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/fd_limit.h"
#include "ratchet/server/shutdown.h"
#include "server_client_internal.h"
#include "server_clock_internal.h"
#include "server_index_internal.h"
#include "server_snapshot_internal.h"
#include "server_state_internal.h"

static rr_status_t init_wake(struct rr_server *srv)
{
	atomic_init(&srv->sleeping, false);
	atomic_init(&srv->stopping, false);
	atomic_init(&srv->reload_requested, false);
	srv->wake_ready = false;

	rr_status_t st = rr_mutex_init(&srv->wake_mu);

	if (st != RR_OK) {
		return st;
	}

	st = rr_cond_init(&srv->wake_cv);

	if (st != RR_OK) {
		rr_mutex_destroy(&srv->wake_mu);
	}

	return st;
}

static rr_status_t read_self_address(struct rr_server *srv)
{
	const rr_global_config_t *g = &srv->cfg.global;
	const char *cert = g->tls_cert_path;

	/* A node that never opens the network needs no address. */
	if (cert[0] == '\0' || (!g->listener && srv->cluster.replay.meta.member_count < 2)) {
		return RR_OK;
	}

	rr_status_t st = rr_net_cert_node_address(cert, srv->self_host, &srv->self_port);

	if (st != RR_OK) {
		RR_LOG_ERROR(
		    "the node certificate must carry one URI SAN spiffe://<domain>/node/<host>:<port>, "
		    "status %d (tls_cert = %s)",
		    (int) st, cert);
	}

	return st;
}

/*
 * The id of this node is a hash of its address. A node with no network has no address and takes
 * id 1.
 */
static rr_status_t derive_ids(struct rr_server *srv)
{
	rr_global_config_t *g = &srv->cfg.global;
	int32_t self = 1;
	rr_status_t st = RR_OK;

	if (srv->self_port != 0) {
		st = rr_crypto_node_id(srv->self_host, srv->self_port, &self);
	}

	g->node_id = (uint32_t) self;

	if (st == RR_OK && srv->self_port != 0) {
		RR_LOG_INFO("this node is %s:%u (id %u)", srv->self_host, (unsigned) srv->self_port,
		            (unsigned) g->node_id);
	}

	return st;
}

static rr_status_t create(const rr_config_t *cfg, bool real_threads, rr_server_t **out)
{
	rr_server_t *srv = RR_NEW(RR_MEM_MISC, rr_server_t);

	if (srv == NULL) {
		return RR_ERR_NOMEM;
	}

	uint64_t file_limit = 0;

	if (rr_fd_limit_raise(&file_limit) != RR_OK) {
		RR_LOG_ERROR("cannot read the open file limit of the process");
		rr_free(srv);
		return RR_ERR_IO;
	}

	srv->cfg = *cfg;
#ifdef RR_TEST_HOOKS
	srv->test_real_threads = real_threads;
#else
	RR_UNUSED(real_threads);
#endif
	srv->cluster.srv = srv;
	srv->cluster.id = RR_GROUP_CLUSTER_ID;

	if (cfg->global.datadir[0] != '\0') {
		snprintf(srv->cluster.files_dir, sizeof(srv->cluster.files_dir), "%s/cluster",
		         cfg->global.datadir);
	}

	rr_srvsnap_stage_wipe(&srv->cluster);

	rr_status_t st = init_wake(srv);

	if (st != RR_OK) {
		rr_free(srv);
		return st;
	}

	st = rr_server_clients_init(srv);

	if (st != RR_OK) {
		rr_cond_destroy(&srv->wake_cv);
		rr_mutex_destroy(&srv->wake_mu);
		rr_free(srv);
		return st;
	}

	st = rr_srvsub_init(srv);

	if (st == RR_OK) {
		st = rr_srvextl_init(srv);
	}

	if (st == RR_OK) {
		st = rr_srvwork_start(srv, cfg->global.client_worker_threads);
	}

	if (st == RR_OK) {
		st = rr_srvidx_start(srv);
	}

	if (st != RR_OK) {
		rr_server_destroy(srv);
		return st;
	}

	if (cfg->global.encryption_enabled) {
		st = rr_crypto_load_kek(cfg->global.kek_path, srv->kek);
		srv->has_kek = st == RR_OK;

		if (st != RR_OK) {
			RR_LOG_ERROR("cannot load the key file, status %d (kek_path = %s)", (int) st,
			             cfg->global.kek_path);
		}
	}

	if (st == RR_OK) {
		srv->segment_buf = rr_alloc(RR_MEM_SEGMENT, RR_SEGMENT_BUF_BYTES);
		st = srv->segment_buf == NULL ? RR_ERR_NOMEM : RR_OK;
	}

	if (st == RR_OK) {
		/* Before the open makes the folder of the group again. */
		srv->cluster.held_out = rr_srvheld_lost(srv, RR_GROUP_CLUSTER_ID);
		st = rr_server_cluster_open(srv);
	}

	if (st == RR_OK) {
		st = rr_server_check_role(srv);
	}

	if (st == RR_OK) {
		st = read_self_address(srv);
	}

	if (st == RR_OK) {
		st = derive_ids(srv);
	}

	if (st == RR_OK) {
		st = rr_server_start_consensus(srv);
	}

	if (st == RR_OK) {
		st = rr_consensus_tick(srv->cluster.consensus);
	}

	if (st == RR_OK) {
		st = rr_server_group_sweep(srv);
	}

	if (st == RR_OK) {
		rr_server_group_open_all(srv);
	}

	for (rr_server_group_t *g = srv->groups; g != NULL && st == RR_OK; g = g->next) {
		st = rr_consensus_tick(g->consensus);
	}

	if (st == RR_OK) {
		st = rr_server_files_check(srv, file_limit);
	}

	if (st == RR_OK) {
		st = rr_server_start_net(srv);
	}

	if (st != RR_OK) {
		rr_server_destroy(srv);
		return st;
	}

	RR_LOG_WARN("server listening on %s on port %d", srv->cfg.global.listen_addr,
	            srv->cfg.global.listen_port);

	rr_server_acl_warn_bootstrap(srv);

	rr_srvextfile_ops_set(srv);
	RR_LOG_INFO("server started, term %llu, applied index %llu, leader %d",
	            (unsigned long long) rr_consensus_term(srv->cluster.consensus),
	            (unsigned long long) rr_consensus_applied_index(srv->cluster.consensus),
	            rr_consensus_is_leader(srv->cluster.consensus));
	*out = srv;
	return RR_OK;
}

rr_status_t rr_server_create(const rr_config_t *cfg, rr_server_t **out)
{
	return create(cfg, false, out);
}

#ifdef RR_TEST_HOOKS
rr_status_t rr_server_test_create(const rr_config_t *cfg, bool real_threads, rr_server_t **out)
{
	return create(cfg, real_threads, out);
}
#endif

/* A drain sleeps like the run loop; before it, a stop must not sleep at all. */
static void wait_for_work(struct rr_server *srv, bool draining)
{
	if (rr_mutex_lock(&srv->wake_mu) != RR_OK) {
		return;
	}

	atomic_store(&srv->sleeping, true);

	if (!srv->wake_ready && (draining || !atomic_load(&srv->stopping))) {
		rr_status_t st = rr_cond_timedwait(&srv->wake_cv, &srv->wake_mu, RR_SERVER_TICK_MAX_MS);

		RR_UNUSED(st);
	}

	srv->wake_ready = false;
	atomic_store(&srv->sleeping, false);

	rr_status_t st = rr_mutex_unlock(&srv->wake_mu);

	RR_UNUSED(st);
}

bool rr_server_founded(const rr_server_t *srv)
{
	return srv->found_exit_us != 0;
}

/* True once the grace after FOUND_COMMIT has passed. */
static bool found_exit_due(const struct rr_server *srv)
{
	uint64_t now = 0;

	return srv->found_exit_us != 0 && rr_srvclock_us(&now) == RR_OK && now >= srv->found_exit_us;
}

static bool work_pending(struct rr_server *srv)
{
	for (const rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		if (rr_consensus_pending(g->consensus)) {
			return true;
		}
	}

	return rr_consensus_pending(srv->cluster.consensus) || rr_server_net_pending(srv);
}

/* The requests that wait for their log entry: cl_pending and the commit waits of each group. */
static size_t waiting_requests(const struct rr_server *srv)
{
	size_t n = srv->cl_pending != NULL ? 1u : 0u;

	for (const rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		for (const client_req_t *req = g->cl_wait_head; req != NULL; req = req->wait_next) {
			n++;
		}
	}

	return n;
}

/* Real time: the bound of a drain races the SIGKILL of a supervisor, which is real time too. */
static bool real_now(uint64_t *us)
{
	return rr_clock_monotonic_us(us) == RR_OK;
}

static bool drain_over(uint64_t start_us, uint64_t bound_us)
{
	uint64_t now = 0;

	return !real_now(&now) || now - start_us >= bound_us;
}

/* Tick until the work of the drain is done or its bound passed. */
static rr_status_t drain_ticks(struct rr_server *srv, bool (*done)(const struct rr_server *),
                               uint64_t start_us, uint64_t bound_us)
{
	while (!done(srv) && !drain_over(start_us, bound_us)) {
		rr_status_t st = rr_server_tick(srv);

		if (st != RR_OK) {
			return st;
		}

		if (!work_pending(srv)) {
			wait_for_work(srv, true);
		}
	}

	return RR_OK;
}

static bool drained(const struct rr_server *srv)
{
	return waiting_requests(srv) == 0 && !rr_srvsub_waiting(srv) && rr_srvidx_idle(srv);
}

/* The longest wait for the STOPPING frames of the subscriptions to go out, after the drain. */
#define DRAIN_END_US (1000ull * 1000ull)

/*
 * After a stop: new requests and new connections get STOPPING, subscriptions send nothing new.
 * Tick until every waiting request has its answer and every sent message is acked, or until
 * shutdown_drain_ms passed. Then each subscription gets STOPPING. A request that still waits gets
 * no answer when the server is destroyed: its outcome is not known here.
 */
static rr_status_t drain(struct rr_server *srv)
{
	uint64_t bound_us = (uint64_t) srv->cfg.global.shutdown_drain_ms * 1000u;
	uint64_t start = 0;

	if (!real_now(&start)) {
		bound_us = 0;
	}

	rr_net_peers_refuse_clients(srv->net);
	rr_srvsub_pause_all(srv);
	rr_shutdown_step("draining: waiting requests get their answers, consumers ack what they got");
	RR_LOG_INFO("draining %zu waiting requests (shutdown_drain_ms = %u)", waiting_requests(srv),
	            (unsigned) srv->cfg.global.shutdown_drain_ms);

	rr_status_t st = drain_ticks(srv, drained, start, bound_us);

	if (st != RR_OK) {
		return st;
	}

	if (!drained(srv)) {
		RR_LOG_WARN("the drain ended with %zu requests waiting or messages not acked: those "
		            "connections end with no answer (shutdown_drain_ms = %u)",
		            waiting_requests(srv), (unsigned) srv->cfg.global.shutdown_drain_ms);
	}

	rr_srvsub_stop_all(srv);

	if (!real_now(&start)) {
		return RR_OK;
	}

	return drain_ticks(srv, rr_srvsub_ends_taken, start, DRAIN_END_US);
}

rr_status_t rr_server_run(rr_server_t *srv)
{
	while (!atomic_load(&srv->stopping)) {
		rr_status_t st = rr_server_tick(srv);

		if (st != RR_OK) {
			return st;
		}

		if (found_exit_due(srv)) {
			return RR_OK;
		}

		if (!work_pending(srv)) {
			wait_for_work(srv, false);
		}
	}

	return drain(srv);
}

void rr_server_stop(rr_server_t *srv)
{
	atomic_store(&srv->stopping, true);

	if (rr_mutex_lock(&srv->wake_mu) != RR_OK) {
		return;
	}

	srv->wake_ready = true;

	rr_status_t st = rr_cond_signal(&srv->wake_cv);

	RR_UNUSED(st);
	st = rr_mutex_unlock(&srv->wake_mu);
	RR_UNUSED(st);
}

static void destroy(rr_server_t *srv, bool checkpoint)
{
	if (srv == NULL) {
		return;
	}

	rr_srvfound_drop(srv);
	rr_shutdown_step("saving the member list and the local cursors");
	rr_server_capture_members(srv);

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		rr_srvcur_capture(g);
	}

	rr_shutdown_step("closing client connections");
	rr_server_clients_close(srv);
	rr_srvextfile_ops_clear(srv);
	rr_shutdown_step("stopping the node links");
	rr_net_peers_stop(srv->net);
	rr_shutdown_step("releasing client requests, leases, cursors and subscriptions");
	rr_server_clients_destroy(srv);

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		rr_srvlease_destroy(g);
		rr_srvcur_destroy(g);
	}

	rr_srvhealth_destroy(srv);
	rr_srvextl_destroy(srv);
	rr_srvsub_destroy(srv);

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		rr_srvsnap_release(g);
		rr_srvsnap_recv_drop(g);
	}

	if (srv->cluster.srv != NULL) {
		rr_srvsnap_release(&srv->cluster);
		rr_srvsnap_recv_drop(&srv->cluster);
	}

	/* The store reads a PREPARE through the flusher; queued runs read the consensus window. */
	rr_shutdown_step("storing the queued entries and writing the queued segment runs");

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		uint64_t left = 0;
		rr_status_t st =
		    g->replay.apply != NULL ? rr_apply_store_settle(g->replay.apply, &left) : RR_OK;

		if (st != RR_OK) {
			RR_LOG_ERROR("a store or writer failed at shutdown, status %d (group = %u): the next "
			             "start replays the log since the last checkpoint",
			             (int) st, (unsigned) g->id);
			/* Their queued runs read entries that consensus frees: they stop before it does. */
			rr_apply_store_stop(g->replay.apply);
			rr_apply_writers_stop(g->replay.apply);
		}
	}

	/* A failed group stops its store and writers before its consensus, in the close. */
	while (srv->closing != NULL) {
		rr_server_group_t *g = srv->closing;
		rr_status_t st = checkpoint ? rr_server_save_checkpoint(g) : RR_OK;

		if (st != RR_OK) {
			RR_LOG_ERROR("the final checkpoint failed with status %d: the next start replays the "
			             "log since the last checkpoint",
			             (int) st);
		}

		st = rr_server_group_close(g);
		RR_UNUSED(st);
	}

	rr_shutdown_step("stopping the log flushers (queued writes reach the disk first)");

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		if (g->flusher != NULL) {
			rr_flusher_stop(g->flusher);
		}
	}

	rr_shutdown_step("stopping consensus");
	rr_server_cluster_stop(srv);

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		rr_consensus_destroy(g->consensus);
		g->consensus = NULL;
	}

	/* After consensus: no entry is applied, so no apply reads a set that a job holds. */
	rr_shutdown_step("stopping the index thread");
	rr_srvidx_stop(srv);

	rr_pool_destroy(srv->reqs);
	rr_free(srv->read_buf);
	rr_free(srv->segment_buf);
	rr_free(srv->cur_buf);
	rr_free(srv->lease_buf);

	rr_shutdown_step("saving the final checkpoint (syncs the topic segments)");

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		if (g->replay.apply == NULL || !checkpoint) {
			continue;
		}

		rr_status_t st = rr_server_save_checkpoint(g);

		if (st != RR_OK) {
			RR_LOG_ERROR("the final checkpoint failed with status %d: the next start replays the "
			             "log since the last checkpoint",
			             (int) st);
		}
	}

	rr_shutdown_step("closing the topic segments and the log");

	for (rr_server_group_t *g = srv->groups; g != NULL; g = g->next) {
		rr_apply_store_stop(g->replay.apply);
		rr_apply_writers_stop(g->replay.apply);
		rr_replay_result_free(&g->replay);
		rr_server_close_segments(g);
		rr_txlog_reader_close(g->cold_reader);
		rr_txlog_close(g->log);
	}

	rr_server_group_free_all(srv);
	rr_server_cluster_close(srv, checkpoint);
	rr_crypto_cleanse(srv->kek, sizeof(srv->kek));
	rr_cond_destroy(&srv->wake_cv);
	rr_mutex_destroy(&srv->wake_mu);
	rr_free(srv);
}

void rr_server_destroy(rr_server_t *srv)
{
	destroy(srv, true);
}

#ifdef RR_TEST_HOOKS
void rr_server_test_crash_close(rr_server_t *srv)
{
	destroy(srv, false);
}
#endif
