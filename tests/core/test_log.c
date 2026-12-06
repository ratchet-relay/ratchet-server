/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <string.h>

#include "ratchet/core/log.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define TIME_LEN 24u

static char cap[RR_LOG_LINE_MAX + 1];
static size_t cap_len;
static int cap_count;
static rr_log_level_t cap_level;

static void capture(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	(void) ctx;
	memcpy(cap, line, len);
	cap[len] = '\0';
	cap_len = len;
	cap_level = level;
	cap_count++;
}

static void reset_capture(void)
{
	cap[0] = '\0';
	cap_len = 0;
	cap_count = 0;
}

static int test_time(void)
{
	char t[RR_LOG_TIME_BYTES];

	rr_log_format_time(0, t);
	CHECK(strcmp(t, "1970-01-01T00:00:00.000Z") == 0);
	rr_log_format_time(1700000000123ull, t);
	CHECK(strcmp(t, "2023-11-14T22:13:20.123Z") == 0);
	rr_log_format_time(951782400000ull, t);
	CHECK(strcmp(t, "2000-02-29T00:00:00.000Z") == 0);
	rr_log_format_time(4102444800000ull, t);
	CHECK(strcmp(t, "2100-01-01T00:00:00.000Z") == 0);
	rr_log_format_time(1709164799999ull, t);
	CHECK(strcmp(t, "2024-02-28T23:59:59.999Z") == 0);
	return 0;
}

static int test_names(void)
{
	rr_log_level_t lv;
	const char *names[] = {"trace", "debug", "info", "warn", "error"};

	for (int i = 0; i < 5; i++) {
		CHECK(rr_log_level_parse(names[i], &lv) == RR_OK && (int) lv == i);
		CHECK(strcmp(rr_log_level_name(lv), names[i]) == 0);
	}

	CHECK(rr_log_level_parse("INFO", &lv) == RR_ERR_INVALID);
	CHECK(rr_log_level_parse("warning", &lv) == RR_ERR_INVALID);
	CHECK(rr_log_level_parse("", &lv) == RR_ERR_INVALID);
	CHECK(rr_log_level_parse("off", &lv) == RR_ERR_INVALID);
	CHECK(strcmp(rr_log_level_name((rr_log_level_t) 99), "unknown") == 0);
	return 0;
}

static int test_filter(void)
{
	int side = 0;

	reset_capture();
	rr_log_set_level(RR_LOG_WARN);
	CHECK(rr_log_get_level() == RR_LOG_WARN);
	RR_LOG_TRACE("t");
	RR_LOG_DEBUG("d");
	RR_LOG_INFO("i");
	CHECK(cap_count == 0);
	RR_LOG_WARN("w");
	CHECK(cap_count == 1 && cap_level == RR_LOG_WARN);
	RR_LOG_ERROR("e");
	CHECK(cap_count == 2 && cap_level == RR_LOG_ERROR);

	reset_capture();
	rr_log_set_level(RR_LOG_TRACE);
	RR_LOG_TRACE("t");
	RR_LOG_DEBUG("d");
	RR_LOG_INFO("i");
	RR_LOG_WARN("w");
	RR_LOG_ERROR("e");
	CHECK(cap_count == 5);

	reset_capture();
	rr_log_set_level(RR_LOG_ERROR);
	RR_LOG_TRACE("%d", ++side);
	RR_LOG_WARN("%d", ++side);
	CHECK(side == 0 && cap_count == 0);
	return 0;
}

static int test_format(void)
{
	char want[128];

	rr_log_set_level(RR_LOG_TRACE);
	reset_capture();

	int line = __LINE__ + 1;
	RR_LOG_ERROR("code %d", 42);

	CHECK(cap_len > TIME_LEN + 2 && cap[cap_len - 1] == '\n');
	CHECK(cap[0] == '[' && cap[1] == '2' && cap[2] == '0' && cap[TIME_LEN + 1] == ']');
	CHECK(cap[5] == '-' && cap[8] == '-' && cap[11] == 'T' && cap[14] == ':' && cap[17] == ':');
	CHECK(cap[20] == '.' && cap[24] == 'Z');
	snprintf(want, sizeof(want), "[ERROR][test_log.c:%d] - code 42\n", line);
	CHECK(strcmp(cap + TIME_LEN + 2, want) == 0);

	reset_capture();
	line = __LINE__ + 1;
	RR_LOG_WARN("no arguments");
	snprintf(want, sizeof(want), "[WARN ][test_log.c:%d] - no arguments\n", line);
	CHECK(strcmp(cap + TIME_LEN + 2, want) == 0);
	return 0;
}

static int test_sanitize(void)
{
	rr_log_set_level(RR_LOG_TRACE);
	reset_capture();
	RR_LOG_INFO("a\nb\tc\r%s\x7f", "x\ny");
	CHECK(strstr(cap, " a?b?c?x?y?\n") != NULL);
	CHECK(strchr(cap, '\n') == cap + cap_len - 1);
	return 0;
}

static int test_truncate(void)
{
	char big[3000];

	memset(big, 'x', sizeof(big) - 1);
	big[sizeof(big) - 1] = '\0';
	rr_log_set_level(RR_LOG_TRACE);
	reset_capture();
	RR_LOG_INFO("%s", big);
	CHECK(cap_count == 1 && cap_len == RR_LOG_LINE_MAX);
	CHECK(strcmp(cap + cap_len - 4, "...\n") == 0);
	CHECK(strchr(cap, '\n') == cap + cap_len - 1);
	return 0;
}

static int test_json(void)
{
	char want[160];

	rr_log_set_level(RR_LOG_TRACE);
	rr_log_set_format(RR_LOG_FORMAT_JSON);
	CHECK(rr_log_get_format() == RR_LOG_FORMAT_JSON);
	reset_capture();

	int line = __LINE__ + 1;
	RR_LOG_WARN("code %d \"q\" a\\b", 42);

	CHECK(strncmp(cap, "{\"timestamp\":\"20", 16) == 0 && cap[cap_len - 1] == '\n');
	snprintf(want, sizeof(want),
	         "\",\"status\":\"warn\",\"logger\":{\"name\":\"test_log.c\",\"line\":%d},"
	         "\"message\":\"code 42 \\\"q\\\" a\\\\b\"}\n",
	         line);
	CHECK(strcmp(cap + 38, want) == 0);

	reset_capture();
	RR_LOG_INFO("a\nb\tc\x7f");
	CHECK(strstr(cap, "\"message\":\"a?b?c?\"}\n") != NULL);
	CHECK(strchr(cap, '\n') == cap + cap_len - 1);

	reset_capture();
	rr_log_write(RR_LOG_INFO, "ext\"x", 0, "%s", "m");
	CHECK(strstr(cap, "\"name\":\"ext\\\"x\",\"line\":0}") != NULL);

	rr_log_set_format(RR_LOG_FORMAT_TEXT);
	return 0;
}

static int test_json_truncate(void)
{
	char big[3000];

	memset(big, '"', sizeof(big) - 1);
	big[sizeof(big) - 1] = '\0';
	rr_log_set_level(RR_LOG_TRACE);
	rr_log_set_format(RR_LOG_FORMAT_JSON);
	reset_capture();
	RR_LOG_INFO("%s", big);
	CHECK(cap_count == 1 && cap_len <= RR_LOG_LINE_MAX);
	CHECK(strcmp(cap + cap_len - 6, "...\"}\n") == 0);
	CHECK(strchr(cap, '\n') == cap + cap_len - 1);
	rr_log_set_format(RR_LOG_FORMAT_TEXT);
	return 0;
}

static int test_format_names(void)
{
	rr_log_format_t f;

	CHECK(rr_log_format_parse("text", &f) == RR_OK && f == RR_LOG_FORMAT_TEXT);
	CHECK(rr_log_format_parse("json", &f) == RR_OK && f == RR_LOG_FORMAT_JSON);
	CHECK(strcmp(rr_log_format_name(RR_LOG_FORMAT_JSON), "json") == 0);
	CHECK(strcmp(rr_log_format_name(RR_LOG_FORMAT_TEXT), "text") == 0);
	CHECK(rr_log_format_parse("JSON", &f) == RR_ERR_INVALID);
	CHECK(rr_log_format_parse("", &f) == RR_ERR_INVALID);
	return 0;
}

int main(void)
{
	rr_log_set_sink(capture, NULL);

	int rc = test_time() | test_names() | test_filter() | test_format() | test_sanitize() |
	         test_truncate() | test_json() | test_json_truncate() | test_format_names();

	rr_log_set_sink(NULL, NULL);

	if (rc == 0) {
		puts("log ok");
	}

	return rc;
}
