#ifndef RR_CERT_PAYLOAD_H
#define RR_CERT_PAYLOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/limits.h"
#include "ratchet/core/status.h"

/*
 * A client certificate that the cluster has seen: a leaf by its principal, or a CA of its verified
 * chain by its subject. One row layout, little endian, serves meta.mta, a CERT_SEEN put and the
 * CERT_INFO reply: kind (1), flags (1), name length (2), last-seen day (4, UTC days since
 * 1970-01-01), not-before (8) and not-after (8) as signed Unix seconds, fingerprint (32, SHA-256
 * of the DER), issuer fingerprint (32, the next certificate up the verified chain, zero for none),
 * then the name. A row is keyed by kind and fingerprint.
 *
 * The payload of a CERT_SEEN log entry (cluster group only): version (1), reserved (1, zero), put
 * count (2), delete count (2), reserved (2, zero), the put rows, then the delete rows: kind (1),
 * reserved (3, zero), fingerprint (32). Puts and deletes are each strictly ascending by key, no key
 * is in both, and there is at least one row.
 */

#define RR_CERT_FP_BYTES 32u
#define RR_CERT_KIND_LEAF 1u
#define RR_CERT_KIND_CA 2u
#define RR_CERT_FLAG_NAME_CUT 1u /* a CA subject longer than RR_CERT_NAME_MAX, cut */

/*
 * A leaf name is a principal: the SPIFFE limit. A CA subject (RFC 2253 text) uses the same limit,
 * our own: RFC 5280 bounds each attribute but not the whole name, so a longer subject is cut.
 */
#define RR_CERT_NAME_MAX RR_SPIFFE_ID_MAX

#define RR_CERT_ROW_FIXED 88u
#define RR_CERT_ROW_MAX (RR_CERT_ROW_FIXED + RR_CERT_NAME_MAX)
#define RR_CERT_DELETE_BYTES 36u

#define RR_CERT_SEEN_VERSION 1u
#define RR_CERT_SEEN_FIXED 8u
/* Our own: below the smallest max_frame_bytes (65,536) with room for the AppendEntries fields. */
#define RR_CERT_SEEN_MAX_BYTES 49152u

/* Table bounds: as the ACL table, and the rows one principal keeps. */
#define RR_CERT_ROWS_MAX 4096u
#define RR_CERT_PER_PRINCIPAL_MAX 4u

_Static_assert(RR_CERT_ROW_MAX == 2136u, "the row size in the cert-expiry plan");
_Static_assert(RR_CERT_SEEN_FIXED + RR_CERT_ROW_MAX <= RR_CERT_SEEN_MAX_BYTES, "one row fits");

typedef struct rr_cert_row {
	uint8_t kind;
	uint8_t flags;
	uint16_t name_len;
	uint32_t last_day;
	int64_t not_before;
	int64_t not_after;
	uint8_t fp[RR_CERT_FP_BYTES];
	uint8_t issuer[RR_CERT_FP_BYTES];
	const char *name; /* name_len bytes, not terminated */
} rr_cert_row_t;

typedef struct rr_cert_del {
	uint8_t kind;
	uint8_t fp[RR_CERT_FP_BYTES];
} rr_cert_del_t;

/* The rows of a CERT_SEEN entry to encode. */
typedef struct rr_cert_seen {
	const rr_cert_row_t *puts;
	size_t put_count;
	const rr_cert_del_t *dels;
	size_t del_count;
} rr_cert_seen_t;

/* A checked CERT_SEEN payload. It points into the decoded bytes. */
typedef struct rr_cert_seen_view {
	const uint8_t *puts; /* the first put row */
	const uint8_t *dels; /* the first delete row */
	uint16_t put_count;
	uint16_t del_count;
} rr_cert_seen_view_t;

/*
 * True for a kind of 1 or 2, a flag only NAME_CUT on a CA, a name of 1 to RR_CERT_NAME_MAX bytes
 * (a leaf: 0x21 to 0x7E; a CA: 0x20 to 0x7E) and not-after not below not-before.
 */
bool rr_cert_row_valid(const rr_cert_row_t *r);

/* Below 0, 0 or above 0 as the key (kind, then fingerprint) of a orders before b's. */
int rr_cert_key_cmp(uint8_t kind_a, const uint8_t *fp_a, uint8_t kind_b, const uint8_t *fp_b);

/* RR_CERT_ROW_FIXED plus the name. */
size_t rr_cert_row_size(const rr_cert_row_t *r);

/* out has rr_cert_row_size bytes. The row is rr_cert_row_valid. */
void rr_cert_row_encode(const rr_cert_row_t *r, uint8_t *out);

/*
 * Decode one row from the front of in. *used is its size, out->name points into in.
 * RR_ERR_CORRUPT for a short buffer, a reserved byte or a row that rr_cert_row_valid refuses.
 */
rr_status_t rr_cert_row_decode(const uint8_t *in, size_t len, rr_cert_row_t *out, size_t *used);

/*
 * Encode a CERT_SEEN payload into out (cap bytes). RR_ERR_INVALID for no row, an invalid row, an
 * order or overlap that breaks the rules above, or more than RR_CERT_SEEN_MAX_BYTES.
 */
rr_status_t rr_cert_seen_encode(const rr_cert_seen_t *s, uint8_t *out, size_t cap, size_t *len);

/* Check a CERT_SEEN payload against every rule above. RR_ERR_CORRUPT when one breaks. */
rr_status_t rr_cert_seen_decode(const uint8_t *in, size_t len, rr_cert_seen_view_t *out);

/*
 * Read the put row at *pos (start at 0) of a checked view and move *pos past it. False after the
 * last.
 */
bool rr_cert_seen_next_put(const rr_cert_seen_view_t *v, size_t *pos, rr_cert_row_t *out);

/* The delete row i of a checked view, i below del_count. */
void rr_cert_seen_del(const rr_cert_seen_view_t *v, size_t i, rr_cert_del_t *out);

#endif
