/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/client/rr_client.h"

#include "client_version_string.h"

_Static_assert(RRC_VERSION_MAJOR <= 0x7FFF, "major fits bits 16-30");
_Static_assert(RRC_VERSION_MINOR <= 0xFF, "minor fits bits 8-15");
_Static_assert(RRC_VERSION_PATCH <= 0xFF, "patch fits bits 0-7");
_Static_assert(RRC_VERSION_DEV == 0 || RRC_VERSION_DEV == 1, "dev is 0 or 1");

uint32_t rrc_version(void)
{
	return RRC_VERSION;
}

const char *rrc_version_string(void)
{
	return RRC_BUILD_VERSION_STRING;
}
