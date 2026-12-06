/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_TYPES_H
#define RR_TYPES_H

#include <stdint.h>

/* Offsets are per partition, start at 0, and increase by 1 per committed message. */
typedef uint64_t rr_offset_t;

/* Microseconds since the Unix epoch. Stamped by the flusher before the append. */
typedef uint64_t rr_timestamp_us_t;

#endif
