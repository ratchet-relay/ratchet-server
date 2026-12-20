/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_STORAGE_VOTEFILE_INTERNAL_H
#define RR_STORAGE_VOTEFILE_INTERNAL_H

#define RR_VOTE_NAME "vote.mta"
#define RR_VOTE_TMP_NAME "vote.mta.tmp"
#define RR_VOTE_VERSION 1u
/* version, group id, term, voted_for, join floor, CRC32C */
#define RR_VOTE_BYTES 36u

_Static_assert(RR_VOTE_BYTES == 4u + 4u + 8u + 8u + 8u + 4u, "the layout in votefile.h");

#endif
