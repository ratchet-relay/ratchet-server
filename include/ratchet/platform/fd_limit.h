/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_FD_LIMIT_H
#define RR_FD_LIMIT_H

#include <stdint.h>

#include "ratchet/core/status.h"

/*
 * Raise the open file limit of the process to its hard limit. *limit is the limit in force after
 * the call, also when it could not be raised. RR_ERR_IO when the limit cannot be read.
 */
rr_status_t rr_fd_limit_raise(uint64_t *limit);

#endif
