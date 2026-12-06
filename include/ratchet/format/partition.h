/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_PARTITION_H
#define RR_PARTITION_H

#include <stdint.h>

#include "ratchet/format/record.h"

/*
 * The partition of a message: FNV-1a 64 over the 16 bytes of the message id, then h ^ (h >> 32),
 * then modulo the partition count. The algorithm is part of the format and never changes in place.
 * A new mapping needs a new partition map version.
 */
uint64_t rr_partition_hash(const uint8_t id[RR_IDEM_KEY_BYTES]);

/* count must be above zero. */
uint32_t rr_partition_for(const uint8_t id[RR_IDEM_KEY_BYTES], uint32_t count);

#endif
