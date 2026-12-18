/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "client_consumer_internal.h"
#include "ratchet/core/mem.h"

rrc_status_t rrc_consumer_options_new(rrc_consumer_options_t **out)
{
	if (out == NULL) {
		return RRC_ERR_ARG;
	}

	*out = RR_NEW(RR_MEM_CLIENT, rrc_consumer_options_t);
	return *out != NULL ? RRC_OK : RRC_ERR_NOMEM;
}

void rrc_consumer_options_free(rrc_consumer_options_t *copts)
{
	if (copts != NULL) {
		rr_free(copts->nodes);
		rr_free(copts);
	}
}

rrc_status_t rrc_consumer_options_set_batch_max_messages(rrc_consumer_options_t *copts,
                                                         uint32_t messages)
{
	if (copts == NULL || messages > RRC_BATCH_MESSAGES_MAX) {
		return RRC_ERR_ARG;
	}

	copts->batch_max_messages = messages;
	return RRC_OK;
}

rrc_status_t rrc_consumer_options_set_batch_max_bytes(rrc_consumer_options_t *copts, uint32_t bytes)
{
	if (copts == NULL) {
		return RRC_ERR_ARG;
	}

	copts->batch_max_bytes = bytes;
	return RRC_OK;
}

rrc_status_t rrc_consumer_options_set_start(rrc_consumer_options_t *copts, uint32_t start)
{
	if (copts == NULL || start > RRC_START_LATEST) {
		return RRC_ERR_ARG;
	}

	copts->start = start;
	return RRC_OK;
}

rrc_status_t rrc_consumer_options_set_keepalive_ms(rrc_consumer_options_t *copts,
                                                   uint32_t keepalive_ms)
{
	if (copts == NULL || (keepalive_ms != 0 && (keepalive_ms < RRC_CONSUMER_KEEPALIVE_MIN_MS ||
	                                            keepalive_ms > RRC_CONSUMER_KEEPALIVE_MAX_MS))) {
		return RRC_ERR_ARG;
	}

	copts->keepalive_ms = keepalive_ms;
	return RRC_OK;
}

rrc_status_t rrc_consumer_options_set_nodes(rrc_consumer_options_t *copts,
                                            const rrc_node_addrs_t *nodes)
{
	if (copts == NULL) {
		return RRC_ERR_ARG;
	}

	rrci_addr_t *copy = NULL;
	size_t n = nodes != NULL ? nodes->count : 0;

	if (n != 0) {
		copy = rr_alloc(RR_MEM_CLIENT, n * sizeof(rrci_addr_t));

		if (copy == NULL) {
			return RRC_ERR_NOMEM;
		}

		memcpy(copy, nodes->addr, n * sizeof(rrci_addr_t));
	}

	rr_free(copts->nodes);
	copts->nodes = copy;
	copts->node_count = n;
	return RRC_OK;
}
