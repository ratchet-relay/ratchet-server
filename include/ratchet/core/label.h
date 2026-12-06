/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_LABEL_H
#define RR_LABEL_H

#include <stdbool.h>
#include <stddef.h>

/*
 * A zone or tag label: 1 to max bytes of letters, digits, '.', '_' and '-'. s has len bytes and
 * needs no end mark, so a wire field can be checked in place.
 */
bool rr_label_valid(const char *s, size_t len, size_t max);

#endif
