/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_STATUS_H
#define RR_STATUS_H

typedef enum rr_status {
	RR_OK = 0,
	RR_ERR_INVALID = -1,
	RR_ERR_IO = -2,
	RR_ERR_NOMEM = -3,
	RR_ERR_CRYPTO = -4,
	RR_ERR_CORRUPT = -5,
	RR_ERR_NOT_FOUND = -6,
	RR_ERR_TIMEOUT = -7,
	RR_ERR_DENIED = -8,
	RR_ERR_UNIMPL = -9,
	RR_ERR_NOSPACE = -10,
	RR_ERR_EXISTS = -11,
	RR_ERR_CONFLICT = -12,   /* a version check failed */
	RR_ERR_LIMIT = -13,      /* a fixed capacity is full */
	RR_ERR_CONFIRM = -14,    /* a change that reduces something was not confirmed */
	RR_ERR_EXT_MISSING = -15 /* an extension is not loaded on this node */
} rr_status_t;

#endif
