/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_PRINCIPAL_HASH_H
#define RR_PRINCIPAL_HASH_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"

#define RR_PRINCIPAL_HASH_BYTES 32u

/*
 * SHA-256 over the principal, all 32 bytes. A PREPARE entry, a prepared row and a decided row keep
 * it, so a node can tell who owned a transaction without the name, and a principal of any length
 * (SPIFFE allows 2048 bytes) takes the same room. The algorithm is part of the format and never
 * changes in place. A hash of all zero bytes means "unknown" and never matches.
 */
rr_status_t rr_principal_hash(const uint8_t *principal, size_t len,
                              uint8_t out[RR_PRINCIPAL_HASH_BYTES]);

#endif
