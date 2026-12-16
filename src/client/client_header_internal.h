/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RRC_CLIENT_HEADER_INTERNAL_H
#define RRC_CLIENT_HEADER_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/client/rr_client.h"

/* Header number index of an encoded block of len bytes; the caller checks index < count. */
rrc_status_t rrci_header_at(const uint8_t *block, size_t len, size_t index, rrc_header_t *out);

#endif
