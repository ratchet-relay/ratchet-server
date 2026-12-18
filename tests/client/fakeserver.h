/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RRT_FAKESERVER_H
#define RRT_FAKESERVER_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/platform/socket.h"
#include "ratchet/platform/thread.h"

/*
 * A scripted TLS server on 127.0.0.1 for the frames that a real server never sends on demand. One
 * thread runs the steps in order. A step that fails ends the script, and fs_join reports it.
 */
typedef enum fs_op {
	FS_ACCEPT, /* close the connection, take the next one, run TLS and the hello */
	FS_EXPECT, /* read one frame of this type; its body goes to capture when not NULL */
	FS_SEND,   /* send a frame of this type with data as its body */
	FS_RAW,    /* send data as it is */
	FS_SLEEP,  /* wait ms */
	FS_CLOSE,  /* close the connection */
	FS_KEYS,   /* send a TLS key update: a record that carries no frame data */
	FS_END,    /* the client ends the TLS session: nothing else arrives, and no bare close */
	FS_REFUSE, /* as FS_ACCEPT, but answer the hello with an ERROR frame of body data, then close */
	/* answer every frame of this type with an ERROR (its own request id) whose code is the 2-byte
	   little-endian data, until the client closes or ends the session; counted in fs->repeats */
	FS_ERROR_ALL,
	/* refuse each new connection as FS_REFUSE until none comes for ms: a client that stops */
	FS_REFUSE_ALL,
	FS_UNLISTEN, /* stop listening: a new connection is refused at once */
	FS_ANSWER    /* as FS_ACCEPT, but answer the hello with a frame of this type and data as body */
} fs_op_t;

#define FS_CAPTURE_BYTES 512u

typedef struct fs_capture {
	uint8_t body[FS_CAPTURE_BYTES];
	size_t len;
} fs_capture_t;

typedef struct fs_step {
	fs_op_t op;
	uint8_t type;
	const uint8_t *data;
	size_t len;
	uint32_t ms;
	fs_capture_t *capture;
} fs_step_t;

typedef struct fs {
	rr_socket_t listener;
	rr_thread_t thread;
	const fs_step_t *steps;
	size_t count;
	uint16_t port;
	char cert[160];
	char key[160];
	char ca[160];
	atomic_size_t done;    /* steps that ran */
	atomic_size_t repeats; /* frames answered or connections refused by the *_ALL steps */
} fs_t;

/* Listen on a port of its own (fs->port). Returns 0 on success. */
int fs_listen(fs_t *fs);

/* Start the script on a listening server. The steps and their data must not change after this. */
int fs_start(fs_t *fs, const char *cert, const char *key, const char *ca, const fs_step_t *steps,
             size_t count);

/* Wait for the script to end and close everything. Returns 0 when every step ran. */
int fs_join(fs_t *fs);

#endif
