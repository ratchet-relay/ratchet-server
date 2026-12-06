/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_ASSERT_H
#define RR_ASSERT_H

_Noreturn void rr_assert_fail(const char *expr, const char *file, int line);

/* Use only for broken invariants. Never use it for input or I/O errors. */
#define RR_ASSERT(cond) ((cond) ? (void) 0 : rr_assert_fail(#cond, __FILE__, __LINE__))

#endif
