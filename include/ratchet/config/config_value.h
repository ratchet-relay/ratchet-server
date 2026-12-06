/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_CONFIG_VALUE_H
#define RR_CONFIG_VALUE_H

#include <stdbool.h>
#include <stdint.h>

#include "ratchet/core/status.h"

/* Parsers of a value in rr.conf. The extension loader uses them too, so a setting reads the same.
 */

rr_status_t rr_config_parse_u64(const char *s, uint64_t *out);

/* Plain bytes, or a number with the suffix KB, MB, GB or TB (steps of 1,024). */
rr_status_t rr_config_parse_size(const char *s, uint64_t *out);

/* A number with the unit ms, s, m, h or d, or a bare 0. Any other bare number is rejected. */
rr_status_t rr_config_parse_duration_ms(const char *s, uint64_t *out);

/* Exactly "true" or "false". */
rr_status_t rr_config_parse_bool(const char *s, bool *out);

#endif
