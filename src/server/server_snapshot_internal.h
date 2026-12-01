#ifndef RR_SERVER_SNAPSHOT_INTERNAL_H
#define RR_SERVER_SNAPSHOT_INTERNAL_H

#include <stdbool.h>
#include <stdint.h>

#include "ratchet/server/snapshot.h"

struct rr_server;

/* The bytes of the record that comes before the data of file f in the stream. */
static inline uint64_t rr_srvsnap_record_len(const rr_snapshot_file_t *f)
{
	return 2u + f->name_len + 8u + 1u + (f->encrypted != 0 ? RR_KEY_BYTES : 0u);
}

/*
 * True when the held manifest lists the segment file. Raft thread. The retention step skips such a
 * file.
 */
bool rr_srvsnap_pinned(const struct rr_server *srv, const char *topic, uint32_t part,
                       uint64_t base);

#endif
