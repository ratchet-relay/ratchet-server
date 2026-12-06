/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_CRC32C_H
#define RR_CRC32C_H

#include <stddef.h>
#include <stdint.h>

/* CRC-32C (Castagnoli). Pass the previous result as crc to continue over more data. */
uint32_t rr_crc32c_update(uint32_t crc, const void *buf, size_t len);
uint32_t rr_crc32c(const void *buf, size_t len);

#endif
