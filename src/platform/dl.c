/* SPDX-License-Identifier: Apache-2.0 */

#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/platform/dl.h"

rr_status_t rr_dl_open(const char *path, rr_dl_t *out)
{
	char local[PATH_MAX];

	/* dlopen searches the library paths for a name with no slash: open the file that was checked.
	 */
	if (strchr(path, '/') == NULL) {
		if (snprintf(local, sizeof(local), "./%s", path) >= (int) sizeof(local)) {
			return RR_ERR_INVALID;
		}

		path = local;
	}

	out->handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);

	return out->handle != NULL ? RR_OK : RR_ERR_IO;
}

rr_status_t rr_dl_sym(const rr_dl_t *dl, const char *name, rr_dl_fn_t *out)
{
	void *sym = dlsym(dl->handle, name);

	if (sym == NULL) {
		return RR_ERR_NOT_FOUND;
	}

	memcpy(out, &sym, sizeof(sym));

	return RR_OK;
}

void rr_dl_close(rr_dl_t *dl)
{
	if (dl->handle != NULL) {
		dlclose(dl->handle);
		dl->handle = NULL;
	}
}
