/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_SERVER_ADMIT_INTERNAL_H
#define RR_SERVER_ADMIT_INTERNAL_H

#include <stdint.h>

#include "ratchet/consensus/consensus.h"
#include "ratchet/core/status.h"
#include "server_state_internal.h"

/*
 * Before g takes msg from node from: a copy that missed membership changes while it was down does
 * not know a leader that joined since. Such a sender is added to the copy without a vote when the
 * message is an append or a snapshot of a term not below the copy's, and the sender is a member
 * in this node's applied cluster table. Every other unknown sender stays refused. Raft thread.
 */
rr_status_t rr_srvadmit_sender(rr_server_group_t *g, int32_t from, const rr_consensus_msg_t *msg);

#endif
