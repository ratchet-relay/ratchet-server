/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/client/rr_client.h"

const char *rrc_strerror(rrc_status_t status)
{
	switch (status) {
		case RRC_OK:
			return "ok";
		case RRC_ERR_ARG:
			return "bad argument";
		case RRC_ERR_NOMEM:
			return "out of memory";
		case RRC_ERR_IO:
			return "connection failed or closed";
		case RRC_ERR_TIMEOUT:
			return "timed out";
		case RRC_ERR_TLS:
			return "TLS failed (certificate, key, CA or handshake)";
		case RRC_ERR_PROTOCOL:
			return "unexpected reply from the server";
		case RRC_ERR_SERVER:
			return "the server refused the request";
		case RRC_ERR_REDIRECTS:
			return "too many redirects between nodes";
		case RRC_ERR_IDENTITY:
			return "the server certificate has another identity than expected";
		case RRC_ERR_REJECTED:
			return "an extension rejected the message";
		case RRC_ERR_ENDED:
			return "the subscription ended for good";
		case RRC_ERR_FULL:
			return "too many sent publishes are unanswered";
		case RRC_ERR_PENDING:
			return "sent publishes are unanswered: poll them first";
		case RRC_ERR_REDIRECT:
			return "the node does not serve the request and named another";
		case RRC_ERR_VERSION:
			return "the node and this library share no client protocol version";
	}

	return "unknown status";
}

int rrc_not_taken(rrc_status_t status, int server_error)
{
	return status == RRC_ERR_SERVER &&
	       (server_error == RRC_SRV_BUSY || server_error == RRC_SRV_STOPPING ||
	        server_error == RRC_SRV_NO_LEADER);
}

const char *rrc_server_strerror(int code)
{
	switch (code) {
		case RRC_SRV_NONE:
			return "no error";
		case RRC_SRV_BAD_REQUEST:
			return "bad request";
		case RRC_SRV_DENIED:
			return "denied";
		case RRC_SRV_TOPIC_EXISTS:
			return "the topic exists";
		case RRC_SRV_NO_LEADER:
			return "no leader";
		case RRC_SRV_TOO_MANY_CONNECTIONS:
			return "too many connections";
		case RRC_SRV_BUSY:
			return "the node did not take the request: try again";
		case RRC_SRV_INTERNAL:
			return "internal error, the outcome may be unknown";
		case RRC_SRV_ACL_VERSION:
			return "the ACL table changed";
		case RRC_SRV_NOT_FOUND:
			return "not found";
		case RRC_SRV_LIMIT:
			return "a fixed capacity is full";
		case RRC_SRV_UNKNOWN_TOPIC:
			return "unknown topic";
		case RRC_SRV_MESSAGE_TOO_LARGE:
			return "message too large";
		case RRC_SRV_TXN_TOO_LARGE:
			return "transaction too large";
		case RRC_SRV_TXN_ABORTED:
			return "transaction aborted";
		case RRC_SRV_TXN_UNKNOWN:
			return "unknown transaction";
		case RRC_SRV_TXN_COMMITTED:
			return "transaction already committed";
		case RRC_SRV_UNKNOWN_SUBSCRIPTION:
			return "unknown subscription";
		case RRC_SRV_CURSOR_BEHIND_RETENTION:
			return "the cursor is behind retention";
		case RRC_SRV_TOPIC_DELETED:
			return "the topic was deleted";
		case RRC_SRV_TOPIC_VERSION:
			return "the topic settings changed: read them and try again";
		case RRC_SRV_CONFIRM_REQUIRED:
			return "the change reduces something and needs confirmation";
		case RRC_SRV_CONFLICT:
			return "a message id is already taken";
		case RRC_SRV_NOT_ACCEPTING:
			return "the node does not accept clients now";
		case RRC_SRV_MEMBER_EXISTS:
			return "the node is already a member";
		case RRC_SRV_NOT_MEMBER:
			return "the node is not a member";
		case RRC_SRV_NOT_CAUGHT_UP:
			return "the node has not caught up with the log: try again later";
		case RRC_SRV_MEMBER_ID_CONFLICT:
			return "another member has the node id of this address: change a host or a port";
		case RRC_SRV_MEMBER_IS_LEADER:
			return "the leader cannot be removed: try again when another node leads";
		case RRC_SRV_FORMING:
			return "the node waits to be founded: try again later";
		case RRC_SRV_NOT_FORMING:
			return "the node is already a member of a cluster";
		case RRC_SRV_SELF_NOT_IN_LIST:
			return "the address of the node is not in the member list";
		case RRC_SRV_FOUND_MISMATCH:
			return "the node holds no member list, or another one";
		case RRC_SRV_MIN_VOTERS_FLOOR:
			return "the removal would leave fewer voters than min_voters";
		case RRC_SRV_MIN_VOTERS_ABOVE:
			return "min_voters is above the voters of the cluster: add-node first";
		case RRC_SRV_TXN_GROUPS:
			return "the topics of the transaction are in two groups";
		case RRC_SRV_GROUP_EXISTS:
			return "the group exists";
		case RRC_SRV_NOT_VOTER:
			return "the node is not a voter of the group";
		case RRC_SRV_NO_CANDIDATE:
			return "no other voter of the group is healthy and caught up";
		case RRC_SRV_FOUNDED:
			return "the node saved its member list and restarts: try again later";
		case RRC_SRV_STOPPING:
			return "the node is stopping and did not take the request: try another node";
		case RRC_SRV_STANDBY:
			return "the consumer is a standby, not the active one: seek again later";
		default:
			return "unknown server error";
	}
}
