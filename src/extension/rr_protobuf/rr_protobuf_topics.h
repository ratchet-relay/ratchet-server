/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_TOPICS_H
#define RR_PROTOBUF_TOPICS_H

#include "ratchet/abi/rr_ext.h"
#include "ratchet/abi/rr_ext_hooks.h"
#include "rr_protobuf_set.h"

/*
 * The validation state of each topic that enables the extension. A state is built from the blob of
 * the topic, never changed, and swapped in one step through a host cell, so a reader sees the old
 * state or the new one. The apply thread is the only writer. Readers run on any thread.
 */

typedef struct rr_pb_state {
	rr_pb_set_t set;
} rr_pb_state_t;

/* The codes of rr_pb_topics_changed, as on_topic_ext_changed returns them. */
#define RR_PB_EXT_CORRUPT 1 /* the blob does not decode */
#define RR_PB_EXT_COMPILE 2 /* a stored version does not compile */
#define RR_PB_EXT_COMPAT 3  /* a stored version breaks a compatibility rule */
#define RR_PB_EXT_LIMIT 4   /* more accepted versions than the table holds */
#define RR_PB_EXT_NOMEM 5
#define RR_PB_EXT_HOST 6 /* the host refused a cell */

typedef struct rr_pb_topics rr_pb_topics_t;

/* An allocator of the library that takes its memory from one host group. */
typedef struct {
	const rr_ext_host_t *host;
	rr_ext_group_t *group;
} rr_pb_group_alloc_t;

void *rr_pb_group_alloc(void *ctx, size_t size);

rr_pb_topics_t *rr_pb_topics_new(const rr_ext_host_t *host);

/* Retires every cell. No reader may run. */
void rr_pb_topics_free(rr_pb_topics_t *t);

/*
 * The topic got a new blob, was enabled, or was disabled. An enabled topic with no blob gets a
 * state with no version. A failure keeps the old state and returns RR_PB_EXT_*.
 */
int rr_pb_topics_changed(rr_pb_topics_t *t, const rr_ext_topic_change_event_t *ev);

/* The topic was dropped. */
void rr_pb_topics_dropped(rr_pb_topics_t *t, uint32_t topic_id);

/*
 * The state of a topic, pinned, or NULL when the topic has none. Give *pin to rr_pb_topics_unpin
 * when done: the state is valid until then. Any thread.
 */
const rr_pb_state_t *rr_pb_topics_pin(rr_pb_topics_t *t, const char *topic, rr_ext_version_t **pin);
void rr_pb_topics_unpin(rr_pb_topics_t *t, rr_ext_version_t *pin);

#endif
