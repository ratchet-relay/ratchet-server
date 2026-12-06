/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_NET_ADDRESS_INTERNAL_H
#define RR_NET_ADDRESS_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * A node address in a client frame: port not 0, host 1 to RR_NET_HOST_MAX bytes of letters,
 * digits and . - : _ (an IPv6 address without brackets). host need not end in a NUL.
 */
bool rr_net_member_address_valid(const char *host, size_t host_len, uint16_t port);

#endif
