/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_TOPIC_MARKS_H
#define RR_TOPIC_MARKS_H

#include <stdatomic.h>
#include <stdint.h>

/*
 * The range of a topic that can be read: sequences from first up to, not including, visible. The
 * thread that applies entries stores both with release order. Any thread that holds a reference
 * loads them with acquire order, also after the topic or its apply step is gone.
 */
typedef struct rr_topic_marks {
	_Atomic uint64_t visible;
	_Atomic uint64_t first;
	_Atomic uint32_t refs;
} rr_topic_marks_t;

/* The caller holds the first reference. NULL when there is no memory. */
rr_topic_marks_t *rr_topic_marks_create(uint64_t visible, uint64_t first);

/* Call it only while another reference is held. */
void rr_topic_marks_retain(rr_topic_marks_t *m);

/* Any thread. NULL does nothing. */
void rr_topic_marks_release(rr_topic_marks_t *m);

#endif
