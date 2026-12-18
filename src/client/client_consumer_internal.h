/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RRC_CLIENT_CONSUMER_INTERNAL_H
#define RRC_CLIENT_CONSUMER_INTERNAL_H

#include "client_conn_internal.h"

struct rrc_consumer_options {
	rrci_addr_t *nodes; /* node_count addresses, NULL when there are none */
	size_t node_count;
	uint32_t batch_max_messages;
	uint32_t batch_max_bytes;
	uint32_t start;
	uint32_t keepalive_ms; /* 0: the default */
};

#endif
