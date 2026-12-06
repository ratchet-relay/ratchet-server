/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_EXTBLOB_H
#define RR_EXTBLOB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/core/status.h"
#include "ratchet/crypto/crypto.h"

/*
 * The blob that an extension keeps for a topic: opaque bytes that the core stores and never reads.
 * One file for each extension and topic, <base>/extensions/<extension>/topics/<topic id>/state.ext.
 * The file has a magic, a version, the topic id, the extension name, the blob and a CRC32C, and is
 * replaced atomically: a temporary file, fsync, rename, then fsync of the folder. With a kek the
 * blob is sealed (rr_crypto_seal, the head and the name are the AAD) and the head says so. The kek
 * is RR_KEY_BYTES long, or NULL for a plain blob: the kek must be given exactly when the file is
 * sealed, else RR_ERR_INVALID. A wrong kek or a changed file gives RR_ERR_CRYPTO. The caller
 * serializes calls for one topic. The extension name must pass
 * rr_ext_name_valid.
 */

#define RR_EXTBLOB_PATH_MAX 480u /* the longest base, in bytes */

/* RR_ERR_INVALID for a bad name, a base that is too long, or a blob above RR_EXT_BLOB_MAX_BYTES. */
rr_status_t rr_extblob_write(const char *base, uint32_t topic_id, const char *ext_name,
                             const uint8_t *kek, const uint8_t *blob, size_t len);

/*
 * *blob is a new buffer that the caller frees with rr_free (NULL when *len is 0). RR_ERR_NOT_FOUND
 * when there is no file, RR_ERR_CORRUPT for a bad file.
 */
rr_status_t rr_extblob_read(const char *base, uint32_t topic_id, const char *ext_name,
                            const uint8_t *kek, uint8_t **blob, size_t *len);

/*
 * Read the head of the blob file at path. *sealed says whether it is sealed; when it is, wrapped
 * gets the wrapped key at the start of the sealed data. The CRC is not checked.
 * RR_ERR_NOT_FOUND when there is no file, RR_ERR_CORRUPT for a bad head.
 */
rr_status_t rr_extblob_wrapped_key(const char *path, uint8_t wrapped[RR_WRAPPED_KEY_BYTES],
                                   bool *sealed);

/*
 * Replace the wrapped key of the sealed file at path and make the CRC right again, so a node with
 * another KEK can open it. The data is not touched, and the key is not in the AAD. RR_ERR_INVALID
 * for a plain file, RR_ERR_CORRUPT for a bad head or CRC, RR_ERR_NOT_FOUND for no file. Not atomic:
 * for a file that no reader has yet.
 */
rr_status_t rr_extblob_set_wrapped_key(const char *path,
                                       const uint8_t wrapped[RR_WRAPPED_KEY_BYTES]);

/* A file that is not there is not an error. Removes the folder of the topic when it is empty. */
rr_status_t rr_extblob_remove(const char *base, uint32_t topic_id, const char *ext_name);

/* Delete the files of every extension for the topic. Missing files are not an error. */
rr_status_t rr_extblob_remove_topic(const char *base, uint32_t topic_id);

#endif
