/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_EXTFILE_H
#define RR_EXTFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/crypto/crypto.h"

/*
 * A replicated file of an extension (scope global): opaque bytes that the core stores and never
 * reads, with a file version that the apply step moves. One file for each extension and name,
 * <base>/extensions/<extension>/global/<name>. The file has a magic, a format version, the file
 * version, the extension and file names, the data and a CRC32C, and is replaced atomically: a
 * temporary file, fsync, rename, then fsync of the folder. With a kek the data is sealed
 * (rr_crypto_seal, the head and the names are the AAD) and the head says so. The kek is
 * RR_KEY_BYTES long, or NULL for plain data: it must be given exactly when the file is sealed, else
 * RR_ERR_INVALID. A wrong kek or a changed file gives RR_ERR_CRYPTO. The caller serializes the
 * writes and removals of one extension. The extension name must pass rr_ext_name_valid and the file
 * name rr_extfile_name_valid.
 */

#define RR_EXTFILE_PATH_MAX 480u /* the longest base, in bytes */

/* RR_ERR_INVALID for a bad name, a version of 0, a base that is too long, or too much data. */
rr_status_t rr_extfile_write(const char *base, const char *ext, const char *name, uint32_t version,
                             const uint8_t *kek, const uint8_t *data, size_t len);

/*
 * *data is a new buffer that the caller frees with rr_free (NULL when *len is 0). RR_ERR_NOT_FOUND
 * when there is no file, RR_ERR_CORRUPT for a bad file.
 */
rr_status_t rr_extfile_read(const char *base, const char *ext, const char *name, uint32_t *version,
                            const uint8_t *kek, uint8_t **data, size_t *len);

/*
 * The file version, read from the head of the file only: *version is 0 when there is no file.
 * RR_ERR_CORRUPT for a bad head.
 */
rr_status_t rr_extfile_version(const char *base, const char *ext, const char *name,
                               uint32_t *version);

/*
 * Read the head of the extension file (or marker) at path. *sealed says whether it is sealed; when
 * it is, wrapped gets the wrapped key at the start of the sealed data. The CRC is not checked.
 * RR_ERR_NOT_FOUND when there is no file, RR_ERR_CORRUPT for a bad head.
 */
rr_status_t rr_extfile_wrapped_key(const char *path, uint8_t wrapped[RR_WRAPPED_KEY_BYTES],
                                   bool *sealed);

/*
 * Replace the wrapped key of the sealed file at path and make the CRC right again, so a node with
 * another KEK can open it. The data is not touched, and the key is not in the AAD. RR_ERR_INVALID
 * for a plain file, RR_ERR_CORRUPT for a bad head or CRC, RR_ERR_NOT_FOUND for no file. Not atomic:
 * for a file that no reader has yet.
 */
rr_status_t rr_extfile_set_wrapped_key(const char *path,
                                       const uint8_t wrapped[RR_WRAPPED_KEY_BYTES]);

/* A file that is not there is not an error. */
rr_status_t rr_extfile_remove(const char *base, const char *ext, const char *name);

/* Call fn for the name of each file, in no order. A missing folder is not an error. */
rr_status_t rr_extfile_list(const char *base, const char *ext,
                            rr_status_t (*fn)(const char *name, void *ctx), void *ctx);

/*
 * The bytes that the files of an extension take on disk (the head, the names, the data and the
 * CRC), without the file called skip (NULL for none). A folder that is not there counts as 0.
 */
rr_status_t rr_extfile_used(const char *base, const char *ext, const char *skip, uint64_t *bytes);

#endif
