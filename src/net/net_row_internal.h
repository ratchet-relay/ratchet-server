/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_NET_ROW_INTERNAL_H
#define RR_NET_ROW_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/net/client_frame.h"

/*
 * One member row as in NODE_LIST_OK, shared by NODE_LIST_OK and GROUP_INFO. put writes at most
 * RR_NET_NODE_ROW_FIXED + RR_NET_HOST_MAX bytes and gives RR_ERR_INVALID for a row that breaks
 * the rules; get gives RR_ERR_CORRUPT for a short body or a row that breaks them.
 */
rr_status_t rr_net_node_row_put(const rr_net_node_row_t *r, uint8_t *out, size_t *used);
rr_status_t rr_net_node_row_get(const uint8_t *body, size_t len, rr_net_node_row_t *r,
                                size_t *used);

#endif
