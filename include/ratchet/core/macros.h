/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_MACROS_H
#define RR_MACROS_H

#ifdef __STDC_NO_ATOMICS__
#error "Ratchet Relay needs C11 atomics"
#endif

#define RR_CACHELINE 64

/* Silences -Wunused-parameter in plain C11, with no C23 or GNU attribute. */
#define RR_UNUSED(x) ((void) (x))

/* Lets the compiler check printf arguments. Other compilers get nothing. */
#if defined(__GNUC__)
#define RR_PRINTF_LIKE(fmt_idx, first_arg) __attribute__((format(printf, fmt_idx, first_arg)))
#else
#define RR_PRINTF_LIKE(fmt_idx, first_arg)
#endif

#endif
