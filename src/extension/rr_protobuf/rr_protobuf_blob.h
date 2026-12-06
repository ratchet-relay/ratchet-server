/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_BLOB_H
#define RR_PROTOBUF_BLOB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "rr_protobuf_compile.h"

/*
 * The topic blob: the source bundle of every version of a topic, with its state. All integers are
 * little endian.
 *   blob    = u32 format (1), u32 count, u32 next_version, count * version
 *   version = u32 number, u8 state, 3 zero bytes, bundle
 *   bundle  = u16 root_len, root, u16 file_count, file_count * file
 *   file    = u16 name_len, u32 text_len, name, text
 * Numbers rise in the blob and stay below next_version. An empty buffer is a blob with no version.
 * Decoded names and texts point into the buffer, which must outlive them. No thread owns it.
 */

#define RR_PB_BLOB_FORMAT 1u

typedef enum { RR_PB_VS_ACTIVE = 0, RR_PB_VS_DEPRECATED = 1, RR_PB_VS_RETIRED = 2 } rr_pb_vstate_t;

typedef enum {
	RR_PB_BLOB_OK = 0,
	RR_PB_BLOB_CORRUPT, /* a bad format, count, length, order or state, or bytes left over */
	RR_PB_BLOB_LIMIT,   /* over a size or count limit */
	RR_PB_BLOB_NOMEM
} rr_pb_blob_err_t;

typedef struct {
	uint32_t number;
	uint8_t state;
	rr_pb_str_t root; /* the full name of the root message */
	rr_pb_source_t *files;
	uint16_t file_count;
} rr_pb_ver_t;

/* A purged version keeps its number and the state RETIRED; its text is gone. */
static inline bool rr_pb_ver_purged(const rr_pb_ver_t *v)
{
	return v->root.len == 0 && v->file_count == 0;
}

typedef struct {
	uint32_t next_version;
	rr_pb_ver_t *versions;
	uint32_t count;
} rr_pb_blob_t;

/* buf is exactly one bundle. The number and the state of *out are not set. */
rr_pb_blob_err_t rr_pb_bundle_decode(const rr_pb_alloc_t *alloc, const uint8_t *buf, size_t len,
                                     rr_pb_ver_t *out);

/* The size of the encoded bundle, or 0 when it breaks a limit. */
size_t rr_pb_bundle_size(const rr_pb_ver_t *v);

/* The bytes written, or 0 when the bundle breaks a limit or cap is too small. */
size_t rr_pb_bundle_encode(const rr_pb_ver_t *v, uint8_t *out, size_t cap);

rr_pb_blob_err_t rr_pb_blob_decode(const rr_pb_alloc_t *alloc, const uint8_t *buf, size_t len,
                                   rr_pb_blob_t *out);

/* The size of the encoded blob, or 0 when it breaks a limit. */
size_t rr_pb_blob_size(const rr_pb_blob_t *b);

/* The bytes written, or 0 when the blob breaks a limit or cap is too small. */
size_t rr_pb_blob_encode(const rr_pb_blob_t *b, uint8_t *out, size_t cap);

#endif
