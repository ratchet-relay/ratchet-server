#include <dlfcn.h>
#include <string.h>

#include "platform/dl.h"

rr_status_t rr_dl_open(const char *path, rr_dl_t *out)
{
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
