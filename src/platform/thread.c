/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/platform/thread.h"

rr_status_t rr_thread_create(rr_thread_t *t, rr_thread_fn_t fn, void *arg)
{
	int rc = pthread_create(&t->handle, NULL, fn, arg);

	return rc == 0 ? RR_OK : RR_ERR_IO;
}

rr_status_t rr_thread_join(rr_thread_t *t, void **result)
{
	return pthread_join(t->handle, result) == 0 ? RR_OK : RR_ERR_IO;
}
