#include <stdatomic.h>
#include <string.h>

#include "ratchet/core/assert.h"
#include "ratchet/core/endian.h"
#include "ratchet/core/macros.h"
#include "ratchet/core/mem.h"
#include "ratchet/net/cert_capture.h"

#define LEN_BYTES 2u

_Static_assert(RR_NET_CERT_RECORD_MAX <= 0xFFFFu, "a record length fits its 2 bytes");

/* tail and head sit a cache line apart, whatever the alignment of the block. */
struct rr_net_cert_ring {
	size_t cap;
	_Atomic uint64_t tail; /* the writer: bytes ever written */
	uint8_t pad_tail[RR_CACHELINE - sizeof(uint64_t)];
	_Atomic uint64_t head; /* the reader: bytes ever read */
	uint8_t pad_head[RR_CACHELINE - sizeof(uint64_t)];
	uint8_t buf[];
};

rr_status_t rr_net_cert_ring_create(size_t cap, rr_net_cert_ring_t **out)
{
	if (cap < LEN_BYTES + RR_NET_CERT_RECORD_MAX || (cap & (cap - 1u)) != 0) {
		return RR_ERR_INVALID;
	}

	rr_net_cert_ring_t *r = rr_zalloc(RR_MEM_NET, 1, sizeof(*r) + cap);

	if (r == NULL) {
		return RR_ERR_NOMEM;
	}

	r->cap = cap;
	atomic_init(&r->tail, 0);
	atomic_init(&r->head, 0);
	*out = r;
	return RR_OK;
}

void rr_net_cert_ring_destroy(rr_net_cert_ring_t *r)
{
	rr_free(r);
}

static void copy_in(rr_net_cert_ring_t *r, uint64_t at, const uint8_t *src, size_t len)
{
	size_t off = (size_t) (at & (r->cap - 1u));
	size_t first = len < r->cap - off ? len : r->cap - off;

	memcpy(r->buf + off, src, first);
	memcpy(r->buf, src + first, len - first);
}

static void copy_out(const rr_net_cert_ring_t *r, uint64_t at, uint8_t *dst, size_t len)
{
	size_t off = (size_t) (at & (r->cap - 1u));
	size_t first = len < r->cap - off ? len : r->cap - off;

	memcpy(dst, r->buf + off, first);
	memcpy(dst + first, r->buf, len - first);
}

rr_status_t rr_net_cert_ring_put(rr_net_cert_ring_t *r, const uint8_t *rec, size_t len)
{
	RR_ASSERT(len >= 1 && len <= RR_NET_CERT_RECORD_MAX);

	uint64_t tail = atomic_load_explicit(&r->tail, memory_order_relaxed);
	uint64_t head = atomic_load_explicit(&r->head, memory_order_acquire);

	if (r->cap - (size_t) (tail - head) < LEN_BYTES + len) {
		return RR_ERR_LIMIT;
	}

	uint8_t pre[LEN_BYTES];

	rr_put_le16(pre, (uint16_t) len);
	copy_in(r, tail, pre, LEN_BYTES);
	copy_in(r, tail + LEN_BYTES, rec, len);
	atomic_store_explicit(&r->tail, tail + LEN_BYTES + len, memory_order_release);
	return RR_OK;
}

bool rr_net_cert_ring_waiting(rr_net_cert_ring_t *r)
{
	return atomic_load_explicit(&r->head, memory_order_relaxed) !=
	       atomic_load_explicit(&r->tail, memory_order_acquire);
}

bool rr_net_cert_ring_take(rr_net_cert_ring_t *r, uint8_t *out, size_t *len)
{
	uint64_t head = atomic_load_explicit(&r->head, memory_order_relaxed);
	uint64_t tail = atomic_load_explicit(&r->tail, memory_order_acquire);

	if (head == tail) {
		return false;
	}

	uint8_t pre[LEN_BYTES];

	copy_out(r, head, pre, LEN_BYTES);

	size_t n = rr_get_le16(pre);

	RR_ASSERT(n >= 1 && n <= RR_NET_CERT_RECORD_MAX && n + LEN_BYTES <= tail - head);
	copy_out(r, head + LEN_BYTES, out, n);
	atomic_store_explicit(&r->head, head + LEN_BYTES + n, memory_order_release);
	*len = n;
	return true;
}
