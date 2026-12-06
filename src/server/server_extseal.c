/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "server_extload_internal.h"

static int seal_data(void *ctx, const void *aad, size_t aad_len, const void *in, size_t len,
                     void *out)
{
	const rr_extseal_t *s = ctx;

	return rr_crypto_seal(s->kek, aad, aad_len, in, len, out) == RR_OK ? 0 : 1;
}

static int open_data(void *ctx, const void *aad, size_t aad_len, const void *in, size_t in_len,
                     void *out)
{
	const rr_extseal_t *s = ctx;

	return rr_crypto_unseal(s->kek, aad, aad_len, in, in_len, out) == RR_OK ? 0 : 1;
}

rr_status_t rr_extseal_open(rr_extseal_t *s, const char *kek_path)
{
	rr_status_t st = rr_crypto_load_kek(kek_path, s->kek);

	if (st != RR_OK) {
		rr_extseal_close(s);

		return st;
	}

	s->ops.ctx = s;
	s->ops.overhead = RR_SEALED_OVERHEAD;
	s->ops.seal = seal_data;
	s->ops.open = open_data;

	return RR_OK;
}

void rr_extseal_close(rr_extseal_t *s)
{
	rr_crypto_cleanse(s->kek, sizeof(s->kek));
	memset(&s->ops, 0, sizeof(s->ops));
}
