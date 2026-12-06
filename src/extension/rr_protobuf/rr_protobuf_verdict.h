/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_VERDICT_H
#define RR_PROTOBUF_VERDICT_H

#include <stddef.h>

#include "rr_protobuf_validate.h"

/*
 * The text of a rejection, for the client: the reason, the field number and the path of field
 * numbers from the root, as in "unknown field 14 at path 3.1, offset 120". It holds numbers and
 * fixed words only, never a value of the payload. It is cut to fit cap and always ends with a zero
 * byte. Returns the length. cap 0 returns 0.
 */
size_t rr_pb_verdict_text(const rr_pb_verdict_t *v, char *out, size_t cap);

#endif
