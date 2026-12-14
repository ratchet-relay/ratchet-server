/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_CPU_H
#define RR_CPU_H

#include <stdbool.h>

/* True when this CPU has the CRC-32C instructions: ARMv8 CRC on aarch64, SSE4.2 on x86-64. */
bool rr_cpu_has_crc32c(void);

#endif
