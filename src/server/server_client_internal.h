/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SERVER_CLIENT_INTERNAL_H
#define RR_SERVER_CLIENT_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/abi/rr_ext_hooks.h"
#include "ratchet/core/topic_name.h"
#include "ratchet/format/acl.h"
#include "ratchet/net/client.h"
#include "ratchet/server/server.h"
#include "ratchet/txn/acl.h"
#include "server_state_internal.h"

/* A propose_blob call of an extension handler, queued as a request of type RR_SRVCL_EXT_PROPOSE. */
typedef struct rr_srvext_propose {
	const char *ext;
	const char *topic;
	const char *file; /* RR_SRVCL_EXT_FILE: the file name */
	bool remove;      /* RR_SRVCL_EXT_FILE: remove the file */
	uint32_t expected_version;
	const uint8_t *blob;
	size_t len;
	int status;           /* RR_EXT_PROPOSE_*, 0 on success: set by the Raft thread */
	uint32_t new_version; /* after the change, or the version that blob_get read */
	uint8_t *out;         /* blob_get: the blob, set by the Raft thread, freed by the caller */
	size_t out_len;
} rr_srvext_propose_t;

/* What the Raft thread hands to the client thread for a SAMPLE that passed the checks. */
typedef struct rr_srvsample {
	uint32_t request_id;
	uint32_t budget; /* bytes of key, headers and value that the reply may hold */
	uint32_t partitions;
	uint32_t topic_id;
	uint32_t ext_mask; /* the extensions enabled on the topic, for the after_sample hook */
	uint32_t group_id; /* for after_sample: the group of the topic, */
	bool encrypted;
	uint8_t role;     /* and the RR_EXT_ROLE_* of this node in it */
	uint64_t first;   /* the first sequence left when the Raft thread looked */
	uint64_t visible; /* the sequences below it are complete in their files */
	char topic[RR_TOPIC_NAME_MAX];
	char dir[RR_PATH_MAX + RR_TOPIC_NAME_MAX + 48];
} rr_srvsample_t;

/* A thread that blocks for its request waits on this until done is set. */
typedef struct rr_srvcl_waiter rr_srvcl_waiter_t;

/*
 * A client request lives in the request slot of its connection (net set), or on the stack of a
 * thread that blocks for it (waiter set). The Raft thread owns it from the queue until it calls
 * rr_srvcl_complete.
 */
typedef struct client_req {
	struct client_req *next;
	struct client_req *work_next;    /* the worker queue link */
	rr_net_client_req_t *net;        /* complete it with rr_net_client_complete */
	rr_srvcl_waiter_t *waiter;       /* or wake this */
	uint8_t seek[RR_NET_SEEK_BYTES]; /* the body of a SEEK by TIME turned into a SEQUENCE seek */
	const char *principal;
	uint64_t session_id;
	uint8_t type; /* a frame type, or RR_SRVCL_CLOSE */
	const uint8_t *body;
	size_t len;
	rr_net_client_reply_t *reply;
	bool ext_run;    /* an EXT_COMMAND that passed the checks: a worker runs it */
	bool sample_run; /* a SAMPLE that passed the checks: a worker reads the message */
	rr_srvsample_t sample;
	bool admitted; /* RR_SRVCL_ADMIT: set by the Raft thread when the principal may stay */
	int cls;       /* RR_SRVCL_ADMIT: the RR_NET_CLASS_* of the principal, set with admitted */
	rr_srvext_propose_t *propose; /* the call of a request of type RR_SRVCL_EXT_PROPOSE */

	/* A request that waits for its log entry to be applied. Raft thread. */
	uint32_t request_id;
	uint32_t topic_id;
	rr_server_group_t *group; /* a commit or SEEK that waits: its group */
	uint64_t index;
	bool lost;         /* the entry at index was cut from the log of this node: it was not taken */
	bool cluster_read; /* the topic lookup ran on cluster state no older than the request */
	bool twait_follow; /* in the topic wait list behind an earlier request of its session */
	bool txn_missed;   /* a PUBLISH in a transaction that found no topic named name: aborted */
	bool settling;     /* a change applied in the cluster group waits for its data group */
	uint64_t settle_start_us;
	uint64_t deadline_us;
	char name[RR_TOPIC_NAME_MAX];
	rr_server_drop_impact_t impact;        /* a TOPIC_DROP that waits: the counts before the drop */
	rr_server_alter_impact_t alter_impact; /* a TOPIC_ALTER that waits: the change and its impact */
	rr_server_ext_impact_t ext_impact;     /* a TOPIC_EXT that waits: the change and its impact */
	struct client_req *wait_next;          /* the list of commits that wait, in log order */
	uint8_t wait_kind;                     /* RR_SRVCL_WAIT_* */
	uint64_t txn_index;                    /* the PREPARE index, for a PREPARE or a decision */
	uint64_t pending_bytes;                /* payload bytes of a PREPARE that is not applied yet */
	uint32_t seek_sub;                     /* a SEEK that waits: the subscription id, */
	uint32_t seek_gen;                     /* the generation that its SET will make, */
	uint64_t seek_value;                   /* and the cursor value that it sets */

	/* A commit that an extension watches: set by rr_srvhook_commit_before, cleared by _after. */
	uint32_t hook_kind; /* RR_EXT_COMMIT_*, 0 when no after_commit is owed */
	uint32_t hook_messages;
	uint32_t hook_bytes;
	uint32_t hook_group_id;
	uint32_t hook_role; /* RR_EXT_ROLE_* at before_commit: after_commit reports the same */
	uint64_t hook_start_us;
} client_req_t;

/* What a request in the wait list waits for. */
#define RR_SRVCL_WAIT_COMMIT 0u  /* a COMMIT or a publish: COMMIT_OK or PUBLISH_OK */
#define RR_SRVCL_WAIT_PREPARE 1u /* a PREPARE: PREPARE_OK */
#define RR_SRVCL_WAIT_DECIDE 2u  /* a COMMIT or ROLLBACK by transaction id */

/*
 * Extension hooks of the publish and commit path. Raft thread. Each does nothing when no extension
 * has hooks. A before function returns the error code of a reject by an extension, or 0.
 */
uint16_t rr_srvhook_publish_before(struct rr_server *srv, const rr_server_group_t *g,
                                   const client_req_t *req, const rr_net_publish_msg_t *m,
                                   bool in_txn, rr_ext_publish_event_t *ev);
void rr_srvhook_publish_after(struct rr_server *srv, rr_ext_publish_event_t *ev, uint32_t topic_id,
                              int result);

/*
 * Run the validate hooks for one message that passed check_message. Returns true on a reject, with
 * *verdict set and one rate-limited WARN logged. On accept *tag is the tag to stamp (0: none).
 */
bool rr_srvhook_validate(struct rr_server *srv, const rr_server_group_t *g, const client_req_t *req,
                         const rr_net_publish_msg_t *m, bool in_txn, uint32_t topic_id,
                         rr_ext_verdict_t *verdict, uint32_t *tag);

/* Fill req->reply with the EXT_REJECTED frame of a verdict. */
void rr_srvhook_reject_reply(client_req_t *req, uint32_t request_id, const rr_ext_verdict_t *v);

/* Remember the commit in req, then run before_commit. Pair it with one rr_srvhook_commit_after. */
uint16_t rr_srvhook_commit_before(const rr_server_group_t *g, client_req_t *req, uint32_t kind,
                                  uint32_t messages, size_t bytes);

/* Run after_commit for a commit that rr_srvhook_commit_before saw, once. req->index is the entry.
 */
void rr_srvhook_commit_after(client_req_t *req, int result);

/* The type of the request that tells the server a session has ended. It has no reply. */
#define RR_SRVCL_CLOSE 0u

/* The type of the request that asks whether a principal may connect with accept_clients false. */
#define RR_SRVCL_ADMIT 249u

/* The type of the request that an extension handler queues to propose a blob. No frame has it. */
#define RR_SRVCL_EXT_PROPOSE 250u

/* The type of the request that an extension handler queues to read a blob. No frame has it. */
#define RR_SRVCL_EXT_BLOB 251u

/* The type of the request that an extension queues to change a replicated file. No frame has it. */
#define RR_SRVCL_EXT_FILE 252u

/* A SUBSCRIBE start or SEEK, which have no log index here, answer BUSY when not done by then. */
#define CLIENT_PENDING_US (10ull * 1000000ull)

/*
 * After its cluster entry is applied, a topic change waits at most this long for the data group of
 * this node; then it answers anyway, and a publish right after may not find the topic here yet.
 */
#define CLIENT_SETTLE_US (10ull * 1000000ull)

/*
 * Raft thread. The log of the group is cut: the entries from from_index on are gone, and another
 * leader can write others there. The requests that wait for them are answered BUSY.
 */
void rr_srvcl_log_cut(rr_server_group_t *g, uint64_t from_index);

/* Raft thread. One request waits in cl_pending: when it is taken, answer this one BUSY. */
bool rr_srvcl_pending_busy(struct rr_server *srv, client_req_t *req);

/* The bound of the Raft queue: every request that every connection may have in flight. */
uint32_t rr_srvcl_queue_max(const rr_global_config_t *g);

/* client_large_publish_memory, auto resolved: 10% of the total, at least 16 MB. */
uint64_t rr_srvcl_large_memory(const rr_global_config_t *g);

/*
 * Whether the most that requests beyond the first of every connection can hold with in_flight,
 * plus client_large_publish_memory, fits the total minus the extension pool. Logs the values when
 * not.
 */
bool rr_srvcl_memory_fits(const rr_global_config_t *g, uint32_t in_flight);

/* The request id at the start of a body, or 0 for a short body. */
uint32_t rr_srvcl_request_id(const uint8_t *body, size_t len);

void rr_srvcl_set_error(rr_net_client_reply_t *r, uint32_t request_id, uint16_t code);

/* The outcome of the request is not known here: end its connection with no reply. */
void rr_srvcl_set_end(rr_net_client_reply_t *r);

/* Raft thread. The cluster entry at req->index is proposed: wait in cl_pending for its outcome. */
void rr_srvcl_pending_wait(struct rr_server *srv, client_req_t *req);

/* The reply is complete: hand the request back. Its owner may free it at once after this. */
void rr_srvcl_complete(struct rr_server *srv, client_req_t *req);

/*
 * EXT_COMMAND (server_extcmd.c). check runs on the Raft thread and completes the request: it sets
 * ext_run when a worker should call the handler, else it fills an error. run is for the worker,
 * after the check, and fills the reply.
 */
void rr_srvextcmd_check(struct rr_server *srv, client_req_t *req);

/*
 * SAMPLE (server_sample.c). check runs on the Raft thread and completes the request: it sets
 * sample_run when a worker should read the message, else it fills an error. run is for the worker,
 * after the check, and fills the reply.
 */
void rr_srvsample_check(struct rr_server *srv, client_req_t *req);
void rr_srvsample_run(struct rr_server *srv, client_req_t *req);

/* HEALTH (server_health.c). Raft thread. Completes the request. */
void rr_srvhealth_handle(struct rr_server *srv, client_req_t *req);
void rr_srvhealth_node_list(struct rr_server *srv, client_req_t *req);

/* Raft thread. The NODE_LIST_OK row of member m, its health and age; leader marks the leader. */
void rr_srvhealth_fill_row(struct rr_server *srv, const rr_consensus_member_t *m, int32_t leader,
                           rr_net_node_row_t *r);

/* Raft thread. GROUP_LIST: one group by index. Needs monitor or admin on "*". */
void rr_srvgrouplist_handle(struct rr_server *srv, client_req_t *req);

/* MEMBER_ADD, MEMBER_PROMOTE and MEMBER_REMOVE (server_member_frame.c). Raft thread. Completes. */
void rr_srvmember_handle(struct rr_server *srv, client_req_t *req);

/* LEADER_TRANSFER (server_leader_frame.c). Raft thread. Completes. */
void rr_srvleader_handle(struct rr_server *srv, client_req_t *req);
void rr_srvsetting_handle(struct rr_server *srv, client_req_t *req);

/*
 * FOUND_PREPARE, FOUND_COMMIT and FOUND_ABORT (Raft thread). They need admin on "*" and a forming
 * node. FOUND_COMMIT saves the held member list and starts the exit of rr_server_run. A learner
 * that was never added takes the list and settings it has saved again: that changes nothing.
 */
void rr_srvfound_handle(struct rr_server *srv, client_req_t *req);
void rr_srvextcmd_run(struct rr_server *srv, client_req_t *req);

/*
 * propose_blob of an extension handler (server_extcmd.c). The client thread queues a request and
 * waits. The Raft thread proposes the entry (rr_srvextcmd_propose) and the pending check answers it
 * when the entry is applied (rr_srvextcmd_propose_answer).
 */
void rr_srvextcmd_propose(struct rr_server *srv, client_req_t *req);
void rr_srvextcmd_propose_answer(struct rr_server *srv, client_req_t *req, rr_status_t st);

/*
 * Replicated files of an extension (server_extgfile.c). Raft thread: propose checks the quota on
 * the leader, proposes the entry and waits in cl_pending, answer runs when it is applied.
 */
void rr_srvextfile_propose(struct rr_server *srv, client_req_t *req);
void rr_srvextfile_answer(struct rr_server *srv, client_req_t *req, rr_status_t st);

/* Raft thread. blob_get of an extension handler: reads the blob and completes the request. */
void rr_srvextcmd_blob(struct rr_server *srv, client_req_t *req);

/* Any thread but the Raft thread. Queue the request and block until the Raft thread answered it. */
void rr_srvcl_submit(struct rr_server *srv, client_req_t *req, uint32_t rid);

/*
 * Workers (server_work.c): client_worker_threads threads run the requests that may block, an
 * extension command, a SAMPLE read or a SEEK by TIME, so the Raft and client threads never do.
 * post takes a request of a connection from any thread and answers it BUSY once stop began. stop
 * answers the queued requests BUSY and joins the threads; destroy frees the pool after it.
 */
typedef struct rr_srvwork rr_srvwork_t;

rr_status_t rr_srvwork_start(struct rr_server *srv, uint32_t threads);
void rr_srvwork_post(struct rr_server *srv, client_req_t *req);
void rr_srvwork_stop(struct rr_server *srv);
void rr_srvwork_destroy(struct rr_server *srv);

/* Worker thread. Run the request that was posted and complete it. */
void rr_srvcl_work(struct rr_server *srv, client_req_t *req);

/* Point the client at the leader of the group, or tell it that no leader is known. */
void rr_srvcl_redirect_group(rr_server_group_t *g, uint32_t request_id,
                             rr_net_client_reply_t *reply);

/*
 * Raft thread. A consumer frame on the leader: answer REDIRECT to another member and return true.
 * False means serve it here: this node is not the leader, it is the only voting member, or no other
 * member has an address and a recent health report that is not unhealthy.
 */
bool rr_srvcl_consumer_redirect(rr_server_group_t *g, uint32_t request_id,
                                rr_net_client_reply_t *reply);

/* Map a status to an error frame. RR_ERR_DENIED becomes a redirect to the cluster group's leader.
 */
void rr_srvcl_reply_status(struct rr_server *srv, rr_status_t st, uint32_t request_id,
                           rr_net_client_reply_t *reply);

/* Raft thread: answer the request when log entry index is applied, or BUSY when it is late. */
void rr_srvtxn_wait(rr_server_group_t *g, client_req_t *req, uint32_t request_id, uint64_t index);

/* Reply with an error frame and complete the request. */
void rr_srvtxn_reply_error(struct rr_server *srv, client_req_t *req, uint32_t request_id,
                           uint16_t code);

/*
 * Raft thread: 0 when the principal may do the action on the topic, else the error code. *topic_id
 * is 0 when no data group has a topic with this name. Rules match by name, so the answer is BUSY
 * while the cluster group and the group of the topic have different topics under it. *group is the
 * group of the topic. It is the default group when the topic is unknown or the principal may not
 * use it, so a redirect does not show which topics exist. *group is NULL when that group is not
 * open on this node: the answer is then BUSY, or DENIED without the right.
 */
uint16_t rr_srvcl_topic_access(struct rr_server *srv, const char *principal, const char *topic,
                               uint8_t action, uint32_t *topic_id, rr_server_group_t **group);

/*
 * rr_srvcl_topic_access, and *elsewhere is the group to send the client to when *group is NULL
 * and the principal has the right: a group that does not list this node, or one that lists it and
 * is not open here. 0 for any other topic.
 */
uint16_t rr_srvcl_topic_route(struct rr_server *srv, const char *principal, const char *topic,
                              uint8_t action, uint32_t *topic_id, rr_server_group_t **group,
                              uint32_t *elsewhere);

/*
 * Raft thread, for a group that is not open here. One that does not list this node: REDIRECT to
 * its leader from the health reports, else NO_LEADER. One that lists it: REDIRECT to that leader,
 * else to another member with a fresh report that is not unhealthy, else BUSY.
 */
void rr_srvcl_redirect_elsewhere(struct rr_server *srv, uint32_t group_id, uint32_t request_id,
                                 rr_net_client_reply_t *reply);

/*
 * Raft thread, for a reader of a group that is not open here. One that does not list this node:
 * REDIRECT to a member with a fresh report that is not unhealthy, round robin over such members;
 * with none, as rr_srvcl_redirect_elsewhere. One that lists it: such a member other than this node
 * and the leader, else the leader, else BUSY.
 */
void rr_srvcl_redirect_member(struct rr_server *srv, uint32_t group_id, uint32_t request_id,
                              rr_net_client_reply_t *reply);

/*
 * The topic patterns that rules of the table give the principal admin on: its scope. Only table
 * rules count, never admin_principal. *scope is NULL when there is none; rr_free it.
 */
rr_status_t rr_srvacl_admin_scope(const rr_acl_table_t *t, const char *principal,
                                  const char ***scope, size_t *count);

/* True when a pattern of the scope covers the topic pattern. */
bool rr_srvacl_in_scope(const char *const *scope, size_t count, const char *topic);

/*
 * Raft thread, for a caller without admin on "*". RR_OK when every row of the change is in the
 * caller's scope. RR_ERR_DENIED when row *row is not: an ADD or REMOVE row whose topic pattern no
 * scope pattern covers, or a REMOVE_PRINCIPAL row for a principal with a rule outside the scope.
 * RR_ERR_INVALID when ADD row *row grants monitor, which means something only on "*".
 */
rr_status_t rr_srvacl_change_in_scope(const struct rr_server *srv, const char *principal,
                                      const rr_acl_change_t *c, uint32_t *row);

/* True when the change removes every table rule that gives the principal admin and adds none. */
bool rr_srvacl_drops_own_admin(const struct rr_server *srv, const char *principal,
                               const rr_acl_change_t *c);

/* Raft thread: COMMIT (commit true) or ROLLBACK of a prepared transaction by id. */
void rr_srvdecide_handle(struct rr_server *srv, client_req_t *req, bool commit,
                         const uint8_t id[RR_NET_TXN_ID_BYTES], uint32_t request_id);

/* The decision entry of a waiting request is applied: tell the client. */
void rr_srvdecide_answer(struct rr_server *srv, client_req_t *req);

/* Room for one more prepared transaction of this payload size, counting the ones in flight. */
bool rr_srvprepared_room(const rr_server_group_t *g, uint64_t payload_bytes);

/* A PREPARE left the wait list (applied, late or closed): drop it from the in-flight count. */
void rr_srvprepared_release(const client_req_t *req);

/* Raft thread, every tick: warn about the oldest prepared transaction, abort the too old ones. */
void rr_srvprepared_tick(rr_server_group_t *g);

/* Raft thread: run a request again, as when it arrived. */
void rr_srvcl_dispatch(struct rr_server *srv, client_req_t *req);

/*
 * Raft thread: a request found no topic of its name. Unless it already looked on current cluster
 * state, it waits for a read index of the cluster group, then runs again: true, the request is
 * kept. False: answer UNKNOWN_TOPIC, the topic does not exist.
 */
bool rr_srvtwait_unknown(struct rr_server *srv, client_req_t *req, uint32_t request_id);

/*
 * Raft thread: while a request of the session waits for a topic, the later ones of the session
 * wait behind it, so they are taken in send order. True when req now waits.
 */
bool rr_srvtwait_follow(struct rr_server *srv, client_req_t *req);

/* Raft thread: answer every waiting request BUSY. */
void rr_srvtwait_close(struct rr_server *srv);

/*
 * Raft thread: open a subscription (SUBSCRIBE). Needs consume on the topic, checked before the
 * topic lookup. A second connection for the same name and topic waits as a standby. A usable
 * cursor opens with any start, and RESUME on a cursor behind retention is refused. EARLIEST or
 * LATEST on a name with no usable cursor asks for a SET that moves it, as SEEK does, unless a
 * consumer holds the stream: the request then waits in cl_pending (rr_srvsub_start_answer).
 */
void rr_srvsub_subscribe(struct rr_server *srv, client_req_t *req);

/* Raft thread: ACK. Checks the subscription, the generation and the right, then records the cursor.
 */
void rr_srvsub_ack(struct rr_server *srv, client_req_t *req);

/*
 * Raft thread: SEEK. Needs consume on the topic. Turns the kind into a cursor value, then asks for
 * a SET entry (the leader proposes it, another node sends it to the leader). The request waits in
 * cl_pending until this node has applied the SET, then SEEK_OK goes back and the delivery starts
 * again from the new cursor. TIME is turned into a sequence before the request gets here
 * (rr_srvsub_hold and rr_delivery_find_time).
 */
void rr_srvsub_seek(struct rr_server *srv, client_req_t *req);

/*
 * Raft thread: answer the waiting SEEK when its SET is applied or it is late. True when answered.
 * A SET answered BUSY as late may still apply: rr_srvsub_reconcile then starts the stream again on
 * the new generation.
 */
bool rr_srvsub_seek_answer(struct rr_server *srv, client_req_t *req);

/*
 * Raft thread: open the waiting SUBSCRIBE once a SET of its stream at or past the generation of
 * its start is applied, or answer BUSY when none is in time. Leaves it in cl_pending until then.
 * A SET answered BUSY may still apply: an owner that appeared meanwhile starts again on the new
 * generation (rr_srvsub_reconcile).
 */
void rr_srvsub_start_answer(struct rr_server *srv, client_req_t *req);

/*
 * Client thread: a reference to the delivery of a subscription of a session, or NULL. The caller
 * releases it with rr_delivery_release.
 */
rr_delivery_t *rr_srvsub_hold(struct rr_server *srv, uint64_t session_id, uint32_t sub_id);

/* Raft thread: drop the subscriptions of a session. A standby takes over a stream that it frees. */
void rr_srvsub_close_session(struct rr_server *srv, uint64_t session_id);

/* Raft thread: drop every subscription. */
void rr_srvsub_close_all(struct rr_server *srv);

/*
 * Raft thread, at a drain before the node stops. pause_all: no subscription sends anything new,
 * ACKs are still taken. waiting: a SUBSCRIBE or SEEK waits, or a sent message is not acked.
 * stop_all: each subscription sends one STOPPING, so its consumer moves on; ends_taken: all went.
 */
void rr_srvsub_pause_all(struct rr_server *srv);
bool rr_srvsub_waiting(const struct rr_server *srv);
void rr_srvsub_stop_all(struct rr_server *srv);
bool rr_srvsub_ends_taken(const struct rr_server *srv);

/*
 * Raft thread: end every subscription of a dropped topic. Each client gets one ERROR frame
 * TOPIC_DELETED. Returns how many subscriptions ended.
 */
size_t rr_srvsub_drop_topic(struct rr_server *srv, uint32_t topic_id);

/*
 * Raft thread: the group is closing. End its subscriptions with TOPIC_DELETED and answer a waiting
 * SEEK of it BUSY.
 */
void rr_srvsub_close_group(rr_server_group_t *g);

/* Raft thread: how many open transactions have a staged message for the topic. */
size_t rr_srvtxn_count_topic(const struct rr_server *srv, uint32_t topic_id);

/*
 * Raft thread: roll back every open transaction that has a staged message for the topic. The next
 * request on such a transaction answers TXN_ABORTED. Returns how many were rolled back.
 */
size_t rr_srvtxn_abort_topic(struct rr_server *srv, uint32_t topic_id);

/* Raft thread: handle a transaction frame (BEGIN, PUBLISH, COMMIT, ROLLBACK, PREPARE) or a close.
 */
void rr_srvtxn_handle(struct rr_server *srv, client_req_t *req);

/* Raft thread, every tick: answer the commits that are applied or late, and drop late transactions.
 */
void rr_srvtxn_tick(struct rr_server *srv);

/*
 * Raft thread: the group is closing. Answer its waiting commits BUSY and abort its transactions.
 * The next request on one answers TXN_ABORTED.
 */
void rr_srvtxn_close_group(rr_server_group_t *g);

/* Raft thread: answer every waiting commit BUSY and free every open transaction. */
void rr_srvtxn_close(struct rr_server *srv);

#endif
