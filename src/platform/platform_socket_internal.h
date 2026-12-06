/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_PLATFORM_SOCKET_INTERNAL_H
#define RR_PLATFORM_SOCKET_INTERNAL_H

#include "ratchet/core/status.h"

/* TCP_NODELAY, and no SIGPIPE where the system has SO_NOSIGPIPE. */
rr_status_t rr_socket_tune(int fd);

#endif
