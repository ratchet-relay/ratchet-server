/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/platform/mutex.h"

rr_status_t rr_mutex_init(rr_mutex_t *m)
{
	return pthread_mutex_init(&m->m, NULL) == 0 ? RR_OK : RR_ERR_IO;
}

void rr_mutex_destroy(rr_mutex_t *m)
{
	pthread_mutex_destroy(&m->m);
}

rr_status_t rr_mutex_lock(rr_mutex_t *m)
{
	return pthread_mutex_lock(&m->m) == 0 ? RR_OK : RR_ERR_IO;
}

rr_status_t rr_mutex_unlock(rr_mutex_t *m)
{
	return pthread_mutex_unlock(&m->m) == 0 ? RR_OK : RR_ERR_IO;
}
