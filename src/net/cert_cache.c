#include <string.h>

#include "net_cert_internal.h"
#include "ratchet/core/assert.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"

#define CACHE_ENTRIES (RR_NET_CERT_CACHE_SETS * RR_NET_CERT_CACHE_WAYS)

_Static_assert((RR_NET_CERT_CACHE_SETS & (RR_NET_CERT_CACHE_SETS - 1u)) == 0, "a power of two");

struct rr_net_cert_cache {
	uint8_t pending[RR_NET_CERT_CHAIN_MAX - 1u][RR_CERT_FP_BYTES];
	size_t pending_count;
	uint32_t pending_day;
	rr_net_cert_digest_t digest;
	rr_net_cert_entry_t entries[]; /* CACHE_ENTRIES */
};

rr_status_t rr_net_cert_cache_create(rr_net_cert_cache_t **out)
{
	rr_net_cert_cache_t *c =
	    rr_zalloc(RR_MEM_NET, 1, sizeof(*c) + CACHE_ENTRIES * sizeof(rr_net_cert_entry_t));

	if (c == NULL) {
		return RR_ERR_NOMEM;
	}

	if (rr_net_cert_digest_init(&c->digest) != RR_OK) {
		rr_free(c);
		return RR_ERR_CRYPTO;
	}

	*out = c;
	return RR_OK;
}

void rr_net_cert_cache_destroy(rr_net_cert_cache_t *c)
{
	if (c != NULL) {
		rr_net_cert_digest_free(&c->digest);
	}

	rr_free(c);
}

rr_net_cert_digest_t *rr_net_cert_cache_digest(rr_net_cert_cache_t *c)
{
	return &c->digest;
}

/* A fingerprint is a SHA-256: its first bytes are spread evenly. */
static rr_net_cert_entry_t *set_of(rr_net_cert_cache_t *c, const uint8_t *fp)
{
	size_t set = rr_get_le32(fp) & (RR_NET_CERT_CACHE_SETS - 1u);

	return &c->entries[set * RR_NET_CERT_CACHE_WAYS];
}

rr_net_cert_entry_t *rr_net_cert_cache_find(rr_net_cert_cache_t *c, const uint8_t *fp)
{
	rr_net_cert_entry_t *set = set_of(c, fp);

	for (size_t i = 0; i < RR_NET_CERT_CACHE_WAYS; i++) {
		if (memcmp(set[i].fp, fp, RR_CERT_FP_BYTES) == 0) {
			return &set[i];
		}
	}

	return NULL;
}

rr_net_cert_entry_t *rr_net_cert_cache_take(rr_net_cert_cache_t *c, const uint8_t *fp)
{
	rr_net_cert_entry_t *e = rr_net_cert_cache_find(c, fp);

	if (e != NULL) {
		return e;
	}

	rr_net_cert_entry_t *set = set_of(c, fp);

	e = &set[0];

	for (size_t i = 1; i < RR_NET_CERT_CACHE_WAYS; i++) {
		if (set[i].sent_day < e->sent_day) {
			e = &set[i];
		}
	}

	memcpy(e->fp, fp, RR_CERT_FP_BYTES);
	e->sent_day = 0;
	e->warn_day = 0;
	return e;
}

void rr_net_cert_cache_begin(rr_net_cert_cache_t *c, uint32_t day)
{
	c->pending_count = 0;
	c->pending_day = day;
}

void rr_net_cert_cache_pend(rr_net_cert_cache_t *c, const uint8_t *fp)
{
	RR_ASSERT(c->pending_count < RR_NET_CERT_CHAIN_MAX - 1u);
	memcpy(c->pending[c->pending_count++], fp, RR_CERT_FP_BYTES);
}

void rr_net_cert_cache_commit(rr_net_cert_cache_t *c)
{
	for (size_t i = 0; i < c->pending_count; i++) {
		rr_net_cert_cache_take(c, c->pending[i])->sent_day = c->pending_day;
	}

	c->pending_count = 0;
}
