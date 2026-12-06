/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_CORE_LOG_INTERNAL_H
#define RR_CORE_LOG_INTERNAL_H

#include <stdarg.h>
#include <stddef.h>

#include "ratchet/core/macros.h"

/* Builds one JSON line with its newline. Returns its length, or 0 when the head does not fit. */
size_t rr_log_json_build(char *buf, size_t cap, const char *now, const char *status,
                         const char *file, int line, const char *fmt, va_list ap)
    RR_PRINTF_LIKE(7, 0);

#endif
