/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RRT_TESTPORT_H
#define RRT_TESTPORT_H

#include <stdint.h>

/*
 * Tests run in parallel (ctest -j): their ports come from one range below the ephemeral ports of
 * Linux (32768 and up) and macOS (49152 and up), so outgoing connections never take one.
 */
#define RRT_PORT_FIRST 20000u
#define RRT_PORT_LAST 32767u

/* The most ports one test process holds. */
#define RRT_PORTS_MAX 64u

/*
 * A port on 127.0.0.1 that no other test process holds and that binds now. The process holds it
 * until it exits (a lock file under /tmp/rr-test-ports-<uid>), so a forked child may use it.
 * Returns 0 when none is free or RRT_PORTS_MAX are held. Call it from one thread.
 * After rrt_port_rewind it first hands out the ports taken since rrt_port_mark again.
 */
uint16_t rrt_port_reserve(void);

/* 1 when this process now holds port (or held it already through rrt_port_try), else 0. */
int rrt_port_try(uint16_t port);

/* The ports held now stay with their users; rrt_port_rewind never hands them out again. */
void rrt_port_mark(void);

/* Ports taken since rrt_port_mark are handed out again: call it when nothing uses them. */
void rrt_port_rewind(void);

#endif
