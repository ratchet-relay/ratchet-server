#ifndef RR_NET_CERT_INTERNAL_H
#define RR_NET_CERT_INTERNAL_H

#include <openssl/evp.h>
#include <openssl/x509.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "net_conn_internal.h"
#include "ratchet/core/status.h"
#include "ratchet/format/cert_payload.h"
#include "ratchet/net/cert_capture.h"
#include "ratchet/net/peers.h"

_Static_assert(RR_NET_CERT_CHAIN_MAX == RR_NET_VERIFY_DEPTH + 2u, "leaf, depth, anchor");
_Static_assert(RR_NET_CERT_CHAIN_MAX - 1u <= 8u, "a keep mask of 8 bits covers every row");

/* What the capture reads of one certificate. */
typedef struct rr_net_cert_id {
	int64_t not_before; /* Unix seconds */
	int64_t not_after;
	uint8_t fp[RR_CERT_FP_BYTES]; /* SHA-256 of the DER */
} rr_net_cert_id_t;

/* The validity of x as Unix seconds. RR_ERR_INVALID when a time does not parse. */
rr_status_t rr_net_cert_times(const X509 *x, rr_net_cert_id_t *out);

/* A SHA-256 fetched once and a context reused for every digest of one thread. */
typedef struct rr_net_cert_digest {
	EVP_MD *md;
	EVP_MD_CTX *ctx;
} rr_net_cert_digest_t;

/* RR_ERR_CRYPTO when OpenSSL cannot make them. */
rr_status_t rr_net_cert_digest_init(rr_net_cert_digest_t *d);
void rr_net_cert_digest_free(rr_net_cert_digest_t *d);

/*
 * The SHA-256 fingerprint of x, with d when it is not NULL (no allocation for a DER of up to 4 KiB)
 * or a one-off digest. RR_ERR_CRYPTO when OpenSSL fails.
 */
rr_status_t rr_net_cert_fingerprint(rr_net_cert_digest_t *d, const X509 *x, rr_net_cert_id_t *out);

/* Both of the above. */
rr_status_t rr_net_cert_id_read(rr_net_cert_digest_t *d, const X509 *x, rr_net_cert_id_t *out);

/* True when the certificate lives less than RR_NET_CERT_SHORT_SECONDS. */
bool rr_net_cert_short_lived(const rr_net_cert_id_t *id);

/*
 * Encode the sighting record of a verified chain (count certificates, the leaf first, the trust
 * anchor last) into out (cap bytes). ids has the times and fingerprint of every certificate. Bit i
 * of keep keeps the row of certificate i: bit 0 the leaf, named principal; the others the
 * intermediates, named by their RFC 2253 subject. The anchor never gets a row but is the issuer of
 * the last intermediate; a chain of one certificate has no issuer. RR_ERR_INVALID for no row kept,
 * a chain longer than RR_NET_CERT_CHAIN_MAX, a row that rr_cert_row_valid refuses, or a short cap.
 */
rr_status_t rr_net_cert_record_build(const STACK_OF(X509) * chain, const rr_net_cert_id_t *ids,
                                     size_t count, const char *principal, uint32_t day,
                                     uint8_t keep, uint8_t *out, size_t cap, size_t *len);

/* One cache entry. An unused one is all zero: no SHA-256 is zero, and day 0 is never today. */
typedef struct rr_net_cert_entry {
	uint8_t fp[RR_CERT_FP_BYTES];
	uint32_t sent_day; /* UTC day the rows of this certificate were last handed on */
	uint32_t warn_day; /* UTC day of its last expiry WARN */
} rr_net_cert_entry_t;

_Static_assert(sizeof(rr_net_cert_entry_t) == 40, "the cache entry size in the slice 4 plan");

/* The entry of fp, or NULL. */
rr_net_cert_entry_t *rr_net_cert_cache_find(rr_net_cert_cache_t *c, const uint8_t *fp);

/* The entry of fp, made when missing in place of the entry of its set sent longest ago. */
rr_net_cert_entry_t *rr_net_cert_cache_take(rr_net_cert_cache_t *c, const uint8_t *fp);

/* The digest context of the cache's thread. */
rr_net_cert_digest_t *rr_net_cert_cache_digest(rr_net_cert_cache_t *c);

/* Start a capture on day: forget the rows of the last one. */
void rr_net_cert_cache_begin(rr_net_cert_cache_t *c, uint32_t day);

/* Remember fp as a row of the capture in progress, for rr_net_cert_cache_commit. */
void rr_net_cert_cache_pend(rr_net_cert_cache_t *c, const uint8_t *fp);

/* rr_net_cert_der_capture on a verified chain from OpenSSL. */
rr_status_t rr_net_cert_capture(rr_net_cert_cache_t *c, const STACK_OF(X509) * chain,
                                const char *principal, int64_t now_s, uint8_t *out,
                                rr_net_cert_capture_t *res);

/*
 * Certificate capture of one client listener. The accept thread captures into cache, rec and the
 * counters, and writes the ring. One other thread (the Raft thread) reads the ring into taken.
 */
typedef struct rr_net_cert_seen {
	rr_net_cert_cache_t *cache;
	rr_net_cert_ring_t *ring;
	uint8_t *rec;          /* RR_NET_CERT_RECORD_MAX bytes, accept thread */
	uint8_t *taken;        /* RR_NET_CERT_RECORD_MAX bytes, reader */
	uint64_t dropped;      /* records the full ring refused since the last WARN */
	uint64_t failed;       /* chains that gave no record since the last WARN */
	uint64_t drop_warn_us; /* monotonic time of the last WARN of each kind */
	uint64_t fail_warn_us;
} rr_net_cert_seen_t;

rr_status_t rr_net_cert_seen_create(rr_net_cert_seen_t **out);
void rr_net_cert_seen_destroy(rr_net_cert_seen_t *s);

/*
 * Capture a verified client chain at the wall-clock time and hand its record on. A failure or a
 * full ring logs a WARN at most once a minute and never fails the connection. Accept thread.
 */
void rr_net_cert_seen_chain(rr_net_cert_seen_t *s, const STACK_OF(X509) * chain,
                            const char *principal);

/* rr_net_peers_take_certs on the ring of s. */
rr_status_t rr_net_cert_seen_take(rr_net_cert_seen_t *s, size_t max, rr_net_cert_fn fn, void *ctx);

/* rr_net_peers_certs_waiting on the ring of s. */
bool rr_net_cert_seen_waiting(rr_net_cert_seen_t *s);

#endif
