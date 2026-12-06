#ifndef RR_NET_CERT_CAPTURE_H
#define RR_NET_CERT_CAPTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/cert_payload.h"

/*
 * A client certificate chain seen at the handshake, as the accept thread records it. A sighting
 * record is a row count (1) and that many rows in the cert_payload row layout: the leaf, named by
 * its principal, then the intermediates, named by their RFC 2253 subject. The trust anchor gets no
 * row but is the issuer of the last intermediate.
 */

/* A verified chain: the leaf, at most 4 intermediates (the verify depth), the trust anchor. */
#define RR_NET_CERT_CHAIN_MAX 6u

/* A leaf that lives less than this is not recorded: session certificates renew all day. */
#define RR_NET_CERT_SHORT_SECONDS 86400

#define RR_NET_CERT_RECORD_MAX (1u + (RR_NET_CERT_CHAIN_MAX - 1u) * RR_CERT_ROW_MAX)

/*
 * The validity (Unix seconds) and SHA-256 fingerprint of one DER certificate. RR_ERR_INVALID when
 * it does not parse.
 */
rr_status_t rr_net_cert_der_id(const uint8_t *der, size_t len, int64_t *not_before,
                               int64_t *not_after, uint8_t fp[RR_CERT_FP_BYTES]);

/*
 * The sighting record of a chain of DER certificates, the leaf first and the trust anchor last.
 * Bit i of keep keeps the row of certificate i. See rr_net_cert_record_build in the net module.
 */
rr_status_t rr_net_cert_der_record(const uint8_t *const *der, const size_t *der_len, size_t count,
                                   const char *principal, uint32_t day, uint8_t keep, uint8_t *out,
                                   size_t cap, size_t *len);

/*
 * The accept thread's memory of what it has sent: one entry per fingerprint, 1,024 sets of 4.
 * A guess at scale: 4,096 certificates in use at once. A full set drops the entry sent longest ago,
 * which then sends again on its next connect. Owned by one thread.
 */
#define RR_NET_CERT_CACHE_SETS 1024u
#define RR_NET_CERT_CACHE_WAYS 4u

/* A leaf whose not-after is closer than this logs one WARN per fingerprint per day. */
#define RR_NET_CERT_WARN_SECONDS (30 * 86400)

typedef struct rr_net_cert_cache rr_net_cert_cache_t;

/* What one capture found to send. */
typedef struct rr_net_cert_capture {
	size_t len;  /* bytes of the record in out; 0 when there is nothing to send */
	bool warned; /* the leaf expires soon and this capture logged the WARN */
} rr_net_cert_capture_t;

/*
 * RR_ERR_NOMEM when the allocation fails, RR_ERR_CRYPTO when OpenSSL cannot make the SHA-256
 * context the cache keeps for its thread.
 */
rr_status_t rr_net_cert_cache_create(rr_net_cert_cache_t **out);
void rr_net_cert_cache_destroy(rr_net_cert_cache_t *c);

/*
 * Mark the rows of the last capture as sent today. Call it once the record has been handed on;
 * without it those rows go out again at the next connect.
 */
void rr_net_cert_cache_commit(rr_net_cert_cache_t *c);

/*
 * The capture of a chain of DER certificates (the leaf first, the trust anchor last) at now_s
 * (Unix seconds): the record holds the rows not sent today. A leaf already sent today ends it
 * without reading the rest of the chain. A leaf that lives less than RR_NET_CERT_SHORT_SECONDS
 * gets no row and no WARN. out has RR_NET_CERT_RECORD_MAX bytes.
 */
rr_status_t rr_net_cert_der_capture(rr_net_cert_cache_t *c, const uint8_t *const *der,
                                    const size_t *der_len, size_t count, const char *principal,
                                    int64_t now_s, uint8_t *out, rr_net_cert_capture_t *res);

/*
 * The ring that hands records from the accept thread to the Raft thread: one writer, one reader,
 * each record a length (2, little endian) and its bytes. A guess at scale: 64 KiB holds 6 records
 * of the largest size and about 250 of a typical one (a leaf and one CA).
 */
#define RR_NET_CERT_RING_BYTES 65536u

_Static_assert(RR_NET_CERT_RING_BYTES >= 2u * (2u + RR_NET_CERT_RECORD_MAX), "two records fit");

typedef struct rr_net_cert_ring rr_net_cert_ring_t;

/* cap is a power of two of at least 2 + RR_NET_CERT_RECORD_MAX bytes. */
rr_status_t rr_net_cert_ring_create(size_t cap, rr_net_cert_ring_t **out);
void rr_net_cert_ring_destroy(rr_net_cert_ring_t *r);

/*
 * The writer: add one record of 1 to RR_NET_CERT_RECORD_MAX bytes. RR_ERR_LIMIT when it does not
 * fit now; nothing is written.
 */
rr_status_t rr_net_cert_ring_put(rr_net_cert_ring_t *r, const uint8_t *rec, size_t len);

/* The reader: move the oldest record into out (RR_NET_CERT_RECORD_MAX bytes). False when empty. */
bool rr_net_cert_ring_take(rr_net_cert_ring_t *r, uint8_t *out, size_t *len);

/* The reader: true when a record waits. */
bool rr_net_cert_ring_waiting(rr_net_cert_ring_t *r);

#endif
