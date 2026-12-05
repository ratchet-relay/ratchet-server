#ifndef RR_BENCH_TOOL_H
#define RR_BENCH_TOOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/config/config.h"
#include "ratchet/core/status.h"
#include "ratchet/format/record.h"

#define BENCH_FIXTURE_TOPIC "bench"
#define BENCH_FIXTURE_MANIFEST "fixture.ini"
#define BENCH_FIXTURE_VERSION 1u

/* Message number i of a seed, from 0. The same seed and number always give the same bytes. */
void bench_data_id(uint64_t seed, uint64_t i, uint8_t id[RR_IDEM_KEY_BYTES]);
void bench_data_value(uint64_t seed, uint64_t i, uint8_t *out, size_t len);

/* Message i has topic sequence i + 1. */
typedef struct bench_fixture {
	const char *dir;
	uint64_t seed;
	uint64_t data_bytes; /* message values in all */
	uint64_t segment_bytes;
	uint32_t message_bytes;
	uint32_t partitions;
	uint32_t batch; /* messages per transaction. A transaction holds fewer when they are large */
	bool encryption;
} bench_fixture_t;

void bench_fixture_defaults(bench_fixture_t *f);

/* Prints the first bad value to stderr and returns RR_ERR_INVALID. */
rr_status_t bench_fixture_check(const bench_fixture_t *f);

/* The config of a server on the fixture. RR_ERR_INVALID when the path is too long. */
rr_status_t bench_fixture_config(const char *dir, bool encryption, rr_config_t *cfg);

uint64_t bench_fixture_messages(const bench_fixture_t *f);

/*
 * Build the fixture with a server in this process. RR_ERR_EXISTS when the folder is not empty. The
 * manifest is written last: a fixture without one is not complete. Prints the reason of a failure.
 */
rr_status_t bench_fixture_build(const bench_fixture_t *f);

/* argv[0] is the name of the subcommand. Returns a CLI_EXIT_* code. */
int bench_make_fixture(int argc, char **argv);

#endif
