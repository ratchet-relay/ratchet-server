/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_UTF8_H
#define RR_PROTOBUF_UTF8_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* True when the bytes are valid UTF-8 (RFC 3629): no overlong form, no surrogate, at most U+10FFFF.
 */
bool rr_pb_utf8_valid(const uint8_t *p, size_t n);

#endif
