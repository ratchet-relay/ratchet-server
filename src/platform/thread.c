/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/platform/thread.h"

/* glibc's usual default (RLIMIT_STACK); musl's own default is 128 KB. */
#define THREAD_STACK_BYTES ((size_t) 8 << 20)

rr_status_t rr_thread_create(rr_thread_t *t, rr_thread_fn_t fn, void *arg)
{
	pthread_attr_t attr;

	if (pthread_attr_init(&attr) != 0) {
		return RR_ERR_IO;
	}

	int rc = pthread_attr_setstacksize(&attr, THREAD_STACK_BYTES);

	if (rc == 0) {
		rc = pthread_create(&t->handle, &attr, fn, arg);
	}

	/* Its result is not checked: a started thread cannot be taken back. */
	pthread_attr_destroy(&attr);
	return rc == 0 ? RR_OK : RR_ERR_IO;
}

rr_status_t rr_thread_join(rr_thread_t *t, void **result)
{
	return pthread_join(t->handle, result) == 0 ? RR_OK : RR_ERR_IO;
}
