#ifndef RR_CERT_SET_H
#define RR_CERT_SET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/format/cert_payload.h"

/*
 * A bounded set of certificate rows, keyed by kind and fingerprint, sorted by key. Its rows encode
 * in the cert_payload row layout; the set holds at most max_rows rows whose encoded size
 * (rr_cert_row_size) adds up to at most max_bytes. The set owns copies of the names. One
 * allocation of max_rows * sizeof(rr_cert_row_t) + max_bytes, tagged RR_MEM_NET. One owner thread.
 */
typedef struct rr_cert_set rr_cert_set_t;

/* RR_ERR_INVALID for a zero bound, RR_ERR_NOMEM. */
rr_status_t rr_cert_set_create(size_t max_rows, size_t max_bytes, rr_cert_set_t **out);

void rr_cert_set_destroy(rr_cert_set_t *s);

/* The rows in key order, valid until the next change. */
const rr_cert_row_t *rr_cert_set_rows(const rr_cert_set_t *s, size_t *count);

/* The sum of rr_cert_row_size over the rows. */
size_t rr_cert_set_bytes(const rr_cert_set_t *s);

/* The row with this key, or NULL. */
const rr_cert_row_t *rr_cert_set_find(const rr_cert_set_t *s, uint8_t kind, const uint8_t *fp);

/* True when rows more rows of bytes encoded bytes in all fit, whatever is already there. */
bool rr_cert_set_room(const rr_cert_set_t *s, size_t rows, size_t bytes);

/*
 * Add a copy of r. A row with the same key is replaced when r has a later last-seen day, else r is
 * dropped. RR_ERR_INVALID for a row rr_cert_row_valid refuses, RR_ERR_LIMIT when it does not fit
 * (the set is unchanged).
 */
rr_status_t rr_cert_set_put(rr_cert_set_t *s, const rr_cert_row_t *r);

/* Keep only the rows for which keep returns true, in one pass. */
typedef bool (*rr_cert_set_keep_fn)(void *ctx, const rr_cert_row_t *r);

void rr_cert_set_filter(rr_cert_set_t *s, rr_cert_set_keep_fn keep, void *ctx);

void rr_cert_set_clear(rr_cert_set_t *s);

#endif
