/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_NET_MSG_INTERNAL_H
#define RR_NET_MSG_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

/* kind (1), term (8), payload length (4) */
#define RR_NET_ENTRY_FIXED_BYTES 13u

/* Bytes of a message of this type before the entries. 0 for an unknown type. */
size_t rr_net_msg_fixed_bytes(uint8_t type);

#endif
