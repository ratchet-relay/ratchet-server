/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_DL_H
#define RR_DL_H

#include "ratchet/core/status.h"

/* A loaded shared object. The caller owns the struct. */
typedef struct rr_dl {
	void *handle;
} rr_dl_t;

/* Any function pointer type may be cast from this. */
typedef void (*rr_dl_fn_t)(void);

/* Load with immediate binding. Its symbols stay private. RR_ERR_IO when the load fails. */
rr_status_t rr_dl_open(const char *path, rr_dl_t *out);

/* RR_ERR_NOT_FOUND when the object has no function of that name. */
rr_status_t rr_dl_sym(const rr_dl_t *dl, const char *name, rr_dl_fn_t *out);

void rr_dl_close(rr_dl_t *dl);

#endif
