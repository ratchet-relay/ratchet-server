/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/client/rr_client.h"

_Static_assert(RRC_VERSION_MAJOR <= 0xFFFF, "major fits 16 bits");
_Static_assert(RRC_VERSION_MINOR <= 0xFFFF, "minor fits 16 bits");

uint32_t rrc_version(void)
{
	return RRC_VERSION;
}
