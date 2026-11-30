#ifndef RR_PRINCIPAL_HASH_H
#define RR_PRINCIPAL_HASH_H

#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"

#define RR_PRINCIPAL_HASH_BYTES 8u

/*
 * The first 8 bytes of SHA-256 over the principal. The checkpoint keeps it in a decided row, so a
 * node can tell who owned a transaction without the name. The algorithm is part of the format and
 * never changes in place. A hash of all zero bytes means "unknown" and never matches.
 */
rr_status_t rr_principal_hash(const uint8_t *principal, size_t len,
                              uint8_t out[RR_PRINCIPAL_HASH_BYTES]);

#endif
