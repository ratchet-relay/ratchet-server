/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <time.h>

#include "ratchet/platform/cond.h"

#define NS_PER_SEC 1000000000L

rr_status_t rr_cond_init(rr_cond_t *c)
{
	return pthread_cond_init(&c->c, NULL) == 0 ? RR_OK : RR_ERR_IO;
}

void rr_cond_destroy(rr_cond_t *c)
{
	pthread_cond_destroy(&c->c);
}

rr_status_t rr_cond_wait(rr_cond_t *c, rr_mutex_t *m)
{
	return pthread_cond_wait(&c->c, &m->m) == 0 ? RR_OK : RR_ERR_IO;
}

rr_status_t rr_cond_timedwait(rr_cond_t *c, rr_mutex_t *m, uint64_t timeout_ms)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
		return RR_ERR_IO;
	}

	uint64_t secs = timeout_ms / 1000u;
	uint64_t nanos = (uint64_t) ts.tv_nsec + (timeout_ms % 1000u) * 1000000u;

	ts.tv_sec += (time_t) (secs + nanos / (uint64_t) NS_PER_SEC);
	ts.tv_nsec = (long) (nanos % (uint64_t) NS_PER_SEC);

	int rc = pthread_cond_timedwait(&c->c, &m->m, &ts);

	if (rc == ETIMEDOUT) {
		return RR_ERR_TIMEOUT;
	}

	return rc == 0 ? RR_OK : RR_ERR_IO;
}

rr_status_t rr_cond_signal(rr_cond_t *c)
{
	return pthread_cond_signal(&c->c) == 0 ? RR_OK : RR_ERR_IO;
}

rr_status_t rr_cond_broadcast(rr_cond_t *c)
{
	return pthread_cond_broadcast(&c->c) == 0 ? RR_OK : RR_ERR_IO;
}
