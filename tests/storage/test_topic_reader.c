#include <stdio.h>
#include <string.h>

#include "crypto/crypto.h"
#include "platform/file.h"
#include "storage/segment.h"
#include "storage/topic_reader.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define PARTS 3u

static const char *const paths[PARTS] = {"test_topic_reader_p0.tmp", "test_topic_reader_p1.tmp",
                                         "test_topic_reader_p2.tmp"};
static uint8_t kek[RR_KEY_BYTES];

static void cleanup(void)
{
	for (uint32_t p = 0; p < PARTS; p++) {
		rr_file_unlink(paths[p]);
	}
}

static int create_all(const uint8_t *k, rr_segment_t **segs)
{
	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_config_t cfg = {0};

		cfg.path = paths[p];
		cfg.group_id = 1;
		cfg.segment_id = p;
		cfg.partition_map_version = 1;
		cfg.kek = k;
		CHECK(rr_segment_create(&cfg, &segs[p]) == RR_OK);
	}

	return 0;
}

/* Message seq goes to partition seq % PARTS, as one record. The value holds the sequence. */
static int append_seq(rr_segment_t **segs, uint64_t seq)
{
	uint8_t value[8];
	rr_message_view_t m = {0};

	memcpy(value, &seq, sizeof(value));
	m.topic_seq = seq;
	m.commit_ts_us = 1000u + seq;
	m.key = "k";
	m.key_len = 1;
	m.value = value;
	m.value_len = sizeof(value);

	rr_offset_t last;

	CHECK(rr_segment_append_batch(segs[seq % PARTS], &m, 1, &last) == RR_OK);
	return 0;
}

static int append_range(rr_segment_t **segs, uint64_t first, uint64_t last)
{
	for (uint64_t s = first; s <= last; s++) {
		CHECK(append_seq(segs, s) == 0);
	}

	return 0;
}

static int expect_range(rr_topic_reader_t *r, uint64_t limit, uint64_t first, uint64_t last)
{
	for (uint64_t s = first; s <= last; s++) {
		rr_topic_msg_t m;
		bool got = false;
		uint64_t v;

		CHECK(rr_topic_reader_next(r, limit, &m, &got) == RR_OK);
		CHECK(got);
		CHECK(m.topic_seq == s);
		CHECK(m.partition == s % PARTS);
		CHECK(m.commit_ts_us == 1000u + s);
		CHECK(m.key_len == 1 && m.key[0] == 'k');
		CHECK(m.value_len == sizeof(v));
		memcpy(&v, m.value, sizeof(v));
		CHECK(v == s);
	}

	return 0;
}

static int expect_none(rr_topic_reader_t *r, uint64_t limit)
{
	rr_topic_msg_t m;
	bool got = true;

	CHECK(rr_topic_reader_next(r, limit, &m, &got) == RR_OK);
	CHECK(!got);
	return 0;
}

static int test_merge_and_start(const uint8_t *k)
{
	rr_segment_t *segs[PARTS];
	rr_topic_reader_t *r;

	cleanup();
	CHECK(create_all(k, segs) == 0);
	CHECK(append_range(segs, 1, 40) == 0);

	CHECK(rr_topic_reader_open(paths, PARTS, k, 1, &r) == RR_OK);
	CHECK(expect_range(r, 41, 1, 40) == 0);
	CHECK(expect_none(r, 41) == 0);
	rr_topic_reader_close(r);

	CHECK(rr_topic_reader_open(paths, PARTS, k, 17, &r) == RR_OK);
	CHECK(expect_range(r, 41, 17, 40) == 0);
	rr_topic_reader_close(r);

	CHECK(rr_topic_reader_open(paths, PARTS, k, 41, &r) == RR_OK);
	CHECK(expect_none(r, 100) == 0);
	rr_topic_reader_close(r);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

static int test_limit_and_growth(const uint8_t *k)
{
	rr_segment_t *segs[PARTS];
	rr_topic_reader_t *r;

	cleanup();
	CHECK(create_all(k, segs) == 0);
	CHECK(append_range(segs, 1, 12) == 0);
	CHECK(rr_topic_reader_open(paths, PARTS, k, 1, &r) == RR_OK);

	CHECK(expect_range(r, 10, 1, 9) == 0);
	CHECK(expect_none(r, 10) == 0);
	CHECK(expect_range(r, 13, 10, 12) == 0);
	CHECK(expect_none(r, 13) == 0);

	CHECK(append_range(segs, 13, 20) == 0);
	CHECK(expect_none(r, 13) == 0);
	CHECK(expect_range(r, 21, 13, 20) == 0);
	CHECK(expect_none(r, 21) == 0);

	rr_topic_reader_close(r);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

static int test_partial_tail(const uint8_t *k)
{
	rr_segment_t *segs[PARTS];
	rr_topic_reader_t *r;

	cleanup();
	CHECK(create_all(k, segs) == 0);
	CHECK(append_range(segs, 1, 9) == 0);

	FILE *f = fopen(paths[1], "ab");

	CHECK(f != NULL);

	uint8_t junk[20] = {0x11, 0x22, 0x33};

	CHECK(fwrite(junk, 1, sizeof(junk), f) == sizeof(junk));
	CHECK(fclose(f) == 0);

	CHECK(rr_topic_reader_open(paths, PARTS, k, 1, &r) == RR_OK);
	CHECK(expect_range(r, 10, 1, 9) == 0);
	CHECK(expect_none(r, 10) == 0);
	rr_topic_reader_close(r);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

static int test_peek(void)
{
	rr_segment_t *segs[PARTS];
	rr_topic_reader_t *r;
	rr_topic_msg_t m;
	bool got = false;

	cleanup();
	CHECK(create_all(NULL, segs) == 0);
	CHECK(append_range(segs, 1, 6) == 0);
	CHECK(rr_topic_reader_open(paths, PARTS, NULL, 1, &r) == RR_OK);

	CHECK(rr_topic_reader_peek(r, 7, &m, &got) == RR_OK && got && m.topic_seq == 1);
	CHECK(rr_topic_reader_peek(r, 7, &m, &got) == RR_OK && got && m.topic_seq == 1);
	CHECK(rr_topic_reader_next(r, 7, &m, &got) == RR_OK && got && m.topic_seq == 1);
	CHECK(rr_topic_reader_peek(r, 7, &m, &got) == RR_OK && got && m.topic_seq == 2);
	CHECK(rr_topic_reader_next(r, 7, &m, &got) == RR_OK && got && m.topic_seq == 2);
	CHECK(expect_range(r, 7, 3, 6) == 0);
	CHECK(rr_topic_reader_peek(r, 7, &m, &got) == RR_OK && !got);
	rr_topic_reader_close(r);

	for (uint32_t p = 0; p < PARTS; p++) {
		rr_segment_close(segs[p]);
	}

	cleanup();
	return 0;
}

static int test_errors(void)
{
	rr_topic_reader_t *r = NULL;
	const char *missing[1] = {"test_topic_reader_none.tmp"};

	CHECK(rr_topic_reader_open(missing, 1, NULL, 1, &r) == RR_ERR_NOT_FOUND);
	CHECK(rr_topic_reader_open(NULL, 1, NULL, 1, &r) == RR_ERR_INVALID);
	CHECK(rr_topic_reader_open(missing, 0, NULL, 1, &r) == RR_ERR_INVALID);
	return 0;
}

int main(void)
{
	memset(kek, 0x5A, sizeof(kek));

	CHECK(test_merge_and_start(NULL) == 0);
	CHECK(test_merge_and_start(kek) == 0);
	CHECK(test_limit_and_growth(NULL) == 0);
	CHECK(test_limit_and_growth(kek) == 0);
	CHECK(test_partial_tail(NULL) == 0);
	CHECK(test_partial_tail(kek) == 0);
	CHECK(test_peek() == 0);
	CHECK(test_errors() == 0);
	return 0;
}
