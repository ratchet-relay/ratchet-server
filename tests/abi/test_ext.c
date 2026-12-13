/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ratchet/abi/ext.h"
#include "ratchet/abi/hooks.h"
#include "ratchet/abi/rr_ext.h"
#include "ratchet/core/log.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/platform/clock.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/dl.h"
#include "ratchet/platform/file.h"
#include "ratchet/platform/thread.h"
#include "testtime.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

typedef int (*int_fn)(void);
typedef int (*int1_fn)(int);
typedef const char *(*str_fn)(void);

static rr_status_t load_path(const char *path, rr_ext_manager_t **out)
{
	rr_ext_spec_t spec;

	spec.path = path;
	return rr_ext_load(&spec, 1, NULL, out);
}

static int call_int(const rr_dl_t *dl, const char *name)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, name, &fn) != RR_OK) {
		return -1000;
	}

	return ((int_fn) fn)();
}

static int call_int1(const rr_dl_t *dl, const char *name, int arg)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, name, &fn) != RR_OK) {
		return -1000;
	}

	return ((int1_fn) fn)(arg);
}

static int test_good(void)
{
	rr_ext_manager_t *m = NULL;
	rr_dl_t dl;

	rr_log_set_level(RR_LOG_INFO);
	CHECK(rr_dl_open(EXT_GOOD, &dl) == RR_OK);
	CHECK(load_path(EXT_GOOD, &m) == RR_OK && m != NULL);
	CHECK(call_int(&dl, "rr_test_ext_lines") == 0);

	RR_LOG_WARN("hello from the test");
	CHECK(call_int(&dl, "rr_test_ext_lines") == 1);

	rr_dl_fn_t last = NULL;

	CHECK(rr_dl_sym(&dl, "rr_test_ext_last_line", &last) == RR_OK);
	CHECK(strstr(((str_fn) last)(), "hello from the test") != NULL);
	CHECK(strstr(((str_fn) last)(), "[WARN ]") != NULL);

	/* Registration is only allowed while rr_ext_init runs. */
	CHECK(call_int(&dl, "rr_test_ext_late_register") == -1);

	CHECK(call_int(&dl, "rr_test_ext_shutdown_called") == 0);
	rr_ext_unload(m);
	CHECK(call_int(&dl, "rr_test_ext_shutdown_called") == 1);

	RR_LOG_WARN("after the unload");
	CHECK(call_int(&dl, "rr_test_ext_lines") == 1);
	rr_dl_close(&dl);
	return 0;
}

static int test_sink_that_logs(void)
{
	rr_ext_manager_t *m = NULL;
	rr_dl_t dl;

	CHECK(rr_dl_open(EXT_SINK_LOGS, &dl) == RR_OK);
	CHECK(load_path(EXT_SINK_LOGS, &m) == RR_OK);
	RR_LOG_WARN("one line");
	CHECK(call_int(&dl, "rr_test_ext_lines") == 1);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	return 0;
}

static void *log_main(void *arg)
{
	atomic_bool *stop = arg;

	while (!atomic_load(stop)) {
		RR_LOG_WARN("a line while the extensions change");
	}

	return NULL;
}

/* A thread logs while the sink of an extension comes and goes: no line runs in an unloaded one. */
static int test_unload_while_logging(void)
{
	atomic_bool stop = false;
	rr_thread_t logger;
	void *result = NULL;
	rr_dl_t dl;

	CHECK(rr_dl_open(EXT_GOOD, &dl) == RR_OK);
	CHECK(rr_thread_create(&logger, log_main, &stop) == RR_OK);

	for (int i = 0; i < 50; i++) {
		rr_ext_manager_t *m = NULL;

		CHECK(load_path(EXT_GOOD, &m) == RR_OK && m != NULL);
		rr_ext_unload(m);
	}

	atomic_store(&stop, true);
	CHECK(rr_thread_join(&logger, &result) == RR_OK && result == NULL);
	rr_dl_close(&dl);
	return 0;
}

static int test_refusals(void)
{
	rr_ext_manager_t *m = NULL;

	CHECK(load_path(EXT_BAD_ABI, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(load_path(EXT_NO_INIT, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(load_path(EXT_INIT_FAILS, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(load_path(EXT_BAD_NAME, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(load_path(EXT_NO_NAME, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(load_path("/nonexistent/rr/ext.so", &m) == RR_ERR_NOT_FOUND && m == NULL);

	CHECK(rr_ext_load(NULL, 0, NULL, &m) == RR_OK && m == NULL);
	return 0;
}

static int copy_file(const char *from, const char *to, unsigned mode)
{
	rr_file_t in;
	rr_file_t out;
	static uint8_t buf[1u << 20];
	size_t n = 0;

	rr_file_unlink(to);
	CHECK(rr_file_open(from, RR_FILE_READ, &in) == RR_OK);
	CHECK(rr_file_pread(&in, buf, sizeof(buf), 0, &n) == RR_OK && n > 0 && n < sizeof(buf));
	CHECK(rr_file_open(to, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &out) == RR_OK);
	CHECK(rr_file_pwrite(&out, buf, n, 0) == RR_OK);
	rr_file_close(&in);
	rr_file_close(&out);
	CHECK(chmod(to, (mode_t) mode) == 0);
	return 0;
}

static unsigned g_writable_warns;

static bool contains(const char *line, size_t len, const char *needle)
{
	size_t n = strlen(needle);

	for (size_t i = 0; i + n <= len; i++) {
		if (memcmp(line + i, needle, n) == 0) {
			return true;
		}
	}

	return false;
}

static void count_warn(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	(void) ctx;

	if (level == RR_LOG_WARN && contains(line, len, "can be written by group or others")) {
		g_writable_warns++;
	}
}

/* Any mode loads. A file or folder that group or others can write gets one WARN line. */
static int load_counting(const char *path, unsigned want_warns)
{
	rr_ext_manager_t *m = NULL;

	g_writable_warns = 0;
	rr_log_set_sink(count_warn, NULL);
	CHECK(load_path(path, &m) == RR_OK && m != NULL);
	rr_ext_unload(m);
	rr_log_set_sink(NULL, NULL);
	CHECK(g_writable_warns == want_warns);
	return 0;
}

static int test_file_mode(void)
{
	const char *copy = "test_ext_copy.so";
	const char *dir = "test_ext_dir";
	const char *in_dir = "test_ext_dir/x.so";

	CHECK(copy_file(EXT_GOOD, copy, 0755) == 0);
	CHECK(load_counting(copy, 0) == 0);
	CHECK(chmod(copy, 0666) == 0);
	CHECK(load_counting(copy, 1) == 0);
	CHECK(chmod(copy, 0620) == 0);
	CHECK(load_counting(copy, 1) == 0);
	rr_file_unlink(copy);

	rr_dir_remove(dir);
	CHECK(rr_dir_create(dir) == RR_OK);
	CHECK(chmod(dir, 0777) == 0);
	CHECK(copy_file(EXT_GOOD, in_dir, 0755) == 0);
	CHECK(load_counting(in_dir, 1) == 0);
	CHECK(chmod(in_dir, 0666) == 0);
	CHECK(load_counting(in_dir, 2) == 0);
	CHECK(chmod(dir, 0755) == 0);
	CHECK(chmod(in_dir, 0755) == 0);
	CHECK(load_counting(in_dir, 0) == 0);
	rr_file_unlink(in_dir);
	rr_dir_remove(dir);
	return 0;
}

static char g_cap[8][1100];
static unsigned g_cap_n;

static void cap_sink(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	(void) ctx;
	(void) level;

	if (g_cap_n < 8 && len < sizeof(g_cap[0])) {
		memcpy(g_cap[g_cap_n], line, len);
		g_cap[g_cap_n][len] = '\0';
		g_cap_n++;
	}
}

static size_t count_char(const char *s, char c)
{
	size_t n = 0;

	for (; *s != '\0'; s++) {
		n += *s == c ? 1u : 0u;
	}

	return n;
}

static size_t longest_run(const char *s, char c)
{
	size_t best = 0;
	size_t run = 0;

	for (; *s != '\0'; s++) {
		run = *s == c ? run + 1 : 0;
		best = run > best ? run : best;
	}

	return best;
}

/* The macros reach the server log with the extension name, the file and the line. */
static int test_log_macros(void)
{
	rr_ext_manager_t *m = NULL;
	rr_dl_t dl;

	rr_log_set_level(RR_LOG_INFO);
	CHECK(rr_dl_open(EXT_GOOD, &dl) == RR_OK);
	CHECK(load_path(EXT_GOOD, &m) == RR_OK && m != NULL);
	rr_log_set_sink(cap_sink, NULL);

	g_cap_n = 0;
	CHECK(call_int1(&dl, "rr_test_ext_log_macros", 0) == 0);
	CHECK(g_cap_n == 1 && strstr(g_cap[0], "macro 7 ok") != NULL);
	CHECK(strstr(g_cap[0], "[test_good/ext_test_module.c:") != NULL);
	CHECK(strstr(g_cap[0], "INFO") != NULL);

	/* A level that is off writes nothing. */
	g_cap_n = 0;
	CHECK(call_int1(&dl, "rr_test_ext_log_macros", 1) == 0 && g_cap_n == 0);

	/* A newline or a carriage return cannot make a second line. */
	g_cap_n = 0;
	CHECK(call_int1(&dl, "rr_test_ext_log_macros", 2) == 0);
	CHECK(g_cap_n == 1 && strstr(g_cap[0], "two lines") != NULL);
	CHECK(count_char(g_cap[0], '\n') == 1 && count_char(g_cap[0], '\r') == 0);

	/* A message is cut at 511 characters (512 bytes with the end mark). */
	g_cap_n = 0;
	CHECK(call_int1(&dl, "rr_test_ext_log_macros", 3) == 0);
	CHECK(g_cap_n == 1 && longest_run(g_cap[0], 'x') == RR_EXT_LOG_MAX - 1u);

	rr_log_set_sink(NULL, NULL);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	return 0;
}

/* rr_ext_setting_check reads a value as the server does. */
static int test_setting_check(void)
{
	static const rr_ext_setting_def_t defs[] = {
	    RR_EXT_U32("count", "5", 1, 100),
	    RR_EXT_SIZE("cache", "1MB", 1024, 1ull << 30),
	    RR_EXT_DURATION("every", "10s", 1000, 3600000),
	    RR_EXT_BOOL("on", "false"),
	    RR_EXT_ENUM("mode", "fast", "off,fast,full"),
	    RR_EXT_STRING("name", "x", 4),
	    RR_EXT_PATH("file", "a.dat", 100),
	};

	CHECK(rr_ext_setting_check(&defs[0], "5", "/d") && rr_ext_setting_check(&defs[0], "100", "/d"));
	CHECK(!rr_ext_setting_check(&defs[0], "0", "/d") &&
	      !rr_ext_setting_check(&defs[0], "101", "/d"));
	CHECK(!rr_ext_setting_check(&defs[0], "abc", "/d") &&
	      !rr_ext_setting_check(&defs[0], "", "/d"));
	CHECK(rr_ext_setting_check(&defs[1], "2MB", "/d") &&
	      !rr_ext_setting_check(&defs[1], "512", "/d"));
	CHECK(rr_ext_setting_check(&defs[2], "30s", "/d") &&
	      !rr_ext_setting_check(&defs[2], "30", "/d"));
	CHECK(rr_ext_setting_check(&defs[3], "true", "/d") &&
	      !rr_ext_setting_check(&defs[3], "yes", "/d"));
	CHECK(rr_ext_setting_check(&defs[4], "full", "/d") &&
	      !rr_ext_setting_check(&defs[4], "turbo", "/d"));
	CHECK(rr_ext_setting_check(&defs[5], "abcd", "/d") &&
	      !rr_ext_setting_check(&defs[5], "abcde", "/d"));
	CHECK(rr_ext_setting_check(&defs[6], "/abs/f", "/d") &&
	      rr_ext_setting_check(&defs[6], "rel/f", "/d"));
	CHECK(!rr_ext_setting_check(&defs[6], "rel/f", NULL) &&
	      !rr_ext_setting_check(&defs[6], "", "/d"));
	CHECK(!rr_ext_setting_check(NULL, "1", "/d") && !rr_ext_setting_check(&defs[0], NULL, "/d"));

	static const rr_ext_setting_def_t live[] = {
	    RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_U32, RR_EXT_SETTING_LIVE, "n", "5", 1, 100, NULL),
	    RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_SIZE, RR_EXT_SETTING_LIVE, "s", "1MB", 0, 0, NULL),
	    RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_SIZE, RR_EXT_SETTING_LIVE | RR_EXT_SETTING_DISK, "d",
		                     "1MB", 0, 0, NULL),
	    RR_EXT_SETTING_ENTRY(RR_EXT_SETTING_SIZE, RR_EXT_SETTING_LIVE | RR_EXT_SETTING_DISK_GLOBAL,
		                     "g", "1MB", 0, 0, NULL),
	};

	CHECK(rr_ext_setting_check(&live[0], "5", "/d") && rr_ext_setting_check(&live[1], "2MB", "/d"));
	CHECK(!rr_ext_setting_check(&live[2], "2MB", "/d") &&
	      !rr_ext_setting_check(&live[3], "2MB", "/d"));
	return 0;
}

static int test_hooks(void)
{
	rr_ext_manager_t *m = NULL;
	rr_dl_t dl;
	rr_ext_accept_event_t ev;
	rr_ext_disconnect_event_t d;

	CHECK(rr_dl_open(EXT_GOOD, &dl) == RR_OK);
	CHECK(!rr_hooks_active());
	CHECK(load_path(EXT_GOOD, &m) == RR_OK && m != NULL);
	CHECK(rr_hooks_active());

	/* A second registration and a late one are refused. */
	CHECK(call_int(&dl, "rr_test_ext_second_register") == -1);
	CHECK(call_int(&dl, "rr_test_ext_late_hooks") == -1);

	memset(&ev, 0, sizeof(ev));
	ev.connections = 7;
	CHECK(rr_hooks_before_accept(&ev) == RR_EXT_CONTINUE);
	CHECK(ev.start_us != 0 && ev.size == sizeof(ev));
	rr_hooks_after_accept(&ev, RR_EXT_ACCEPT_AT_LIMIT);

	memset(&d, 0, sizeof(d));
	d.established = 1;
	d.start_us = ev.start_us;
	rr_hooks_on_disconnect(&d);
	CHECK(d.end_us >= d.start_us);

	CHECK(call_int1(&dl, "rr_test_ext_hook_count", 0) == 1);
	CHECK(call_int1(&dl, "rr_test_ext_hook_count", 1) == 1);
	CHECK(call_int1(&dl, "rr_test_ext_hook_count", 2) == 1);
	CHECK(call_int1(&dl, "rr_test_ext_hook_count", 3) == RR_EXT_ACCEPT_AT_LIMIT);
	CHECK(call_int1(&dl, "rr_test_ext_hook_count", 4) == 7);
	CHECK(call_int1(&dl, "rr_test_ext_hook_count", 5) == 1);

	/* The storage hooks: each reaches the extension with its event. */
	{
		rr_ext_flush_event_t fl = {0};
		rr_ext_apply_event_t ap = {0};
		rr_ext_checkpoint_event_t cp = {0};
		rr_ext_compact_event_t co = {0};
		rr_ext_roll_event_t ro = {0};
		rr_ext_detach_event_t de = {0};

		fl.appended = 3;
		fl.synced_index = 9;
		fl.start_us = rr_hooks_now_us();
		ap.kind = RR_EXT_ENTRY_TOPIC_CREATE;
		ap.messages = 4;
		ap.start_us = rr_hooks_now_us();
		co.floor_index = 42;
		rr_hooks_after_flush(&fl, 0);
		rr_hooks_after_apply(&ap, 0);
		rr_hooks_after_checkpoint(&cp, 0);
		rr_hooks_after_compact(&co, 1);
		ro.base_offset = 77;
		de.files = 3;
		rr_hooks_after_roll(&ro, 0, RR_EXT_MASK_ALL);
		rr_hooks_after_detach(&de, 0, RR_EXT_MASK_ALL);
		rr_hooks_after_detach(&de, 1, RR_EXT_MASK_ALL);

		rr_ext_drop_event_t dr = {0};

		dr.files = 5;
		rr_hooks_after_drop(&dr, 0, RR_EXT_MASK_ALL);

		rr_ext_alter_event_t al = {0};

		al.settings_version = 4;
		rr_hooks_after_alter(&al, 0, RR_EXT_MASK_ALL);
		rr_ext_sample_event_t sa = {0};

		sa.sequence = 9;
		sa.value_size = 123;
		rr_hooks_after_sample(&sa, 0, RR_EXT_MASK_ALL);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 39) == 1);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 40) == 9);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 41) == 123);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 32) == 1);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 33) == 4);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 30) == 1);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 31) == 5);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 18) == 1);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 22) == 1);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 19) == 1);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 23) == RR_EXT_ENTRY_TOPIC_CREATE);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 24) == 4);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 20) == 1);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 21) == 1);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 25) == 42);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 26) == 1);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 28) == 77);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 27) == 2);
		CHECK(call_int1(&dl, "rr_test_ext_hook_count", 29) == 6);
	}

	rr_ext_unload(m);
	CHECK(!rr_hooks_active());
	CHECK(rr_hooks_before_accept(&ev) == RR_EXT_CONTINUE);
	CHECK(call_int1(&dl, "rr_test_ext_hook_count", 0) == 1);
	rr_dl_close(&dl);
	return 0;
}

static int test_hook_chain(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t specs[2];
	rr_ext_accept_event_t ev;
	rr_dl_t reject;
	rr_dl_t good;

	specs[0].path = EXT_REJECT;
	specs[1].path = EXT_GOOD;
	CHECK(rr_dl_open(EXT_REJECT, &reject) == RR_OK);
	CHECK(rr_dl_open(EXT_GOOD, &good) == RR_OK);
	CHECK(rr_ext_load(specs, 2, NULL, &m) == RR_OK && m != NULL);

	memset(&ev, 0, sizeof(ev));
	CHECK(rr_hooks_before_accept(&ev) == RR_EXT_REJECT);
	rr_hooks_after_accept(&ev, RR_EXT_ACCEPT_REJECTED);

	/* The first reject stops the before chain. Every after hook still runs. */
	CHECK(call_int1(&reject, "rr_test_ext_hook_count", 0) == 1);
	CHECK(call_int1(&good, "rr_test_ext_hook_count", 0) == 0);
	CHECK(call_int1(&reject, "rr_test_ext_hook_count", 1) == 1);
	CHECK(call_int1(&good, "rr_test_ext_hook_count", 1) == 1);
	CHECK(call_int1(&good, "rr_test_ext_hook_count", 3) == RR_EXT_ACCEPT_REJECTED);

	rr_ext_unload(m);
	rr_dl_close(&reject);
	rr_dl_close(&good);
	return 0;
}

static int test_name_repeated(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t specs[2];
	const char *copy = "test_ext_same_name.so";

	CHECK(copy_file(EXT_GOOD, copy, 0755) == 0);
	specs[0].path = EXT_GOOD;
	specs[1].path = copy;
	CHECK(rr_ext_load(specs, 2, NULL, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(!rr_hooks_active());
	rr_file_unlink(copy);
	return 0;
}

static rr_status_t load_with(const char *path, const rr_ext_settings_t *st, rr_ext_manager_t **out)
{
	rr_ext_spec_t spec;

	spec.path = path;
	return rr_ext_load(&spec, 1, st, out);
}

/* One section [ext.<name>] with the given items, loaded with base_dir /data. */
static rr_status_t load_items(const char *path, const char *name, const rr_ext_item_t *items,
                              size_t count, rr_ext_manager_t **out)
{
	rr_ext_section_t sec = {name, 1, items, count};
	rr_ext_settings_t st = {"/data", &sec, 1, 0, NULL};

	return load_with(path, &st, out);
}

static uint64_t call_num(const rr_dl_t *dl, const char *name, int idx)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, name, &fn) != RR_OK) {
		return 999999;
	}

	return ((uint64_t (*)(int)) fn)(idx);
}

static void call_set(const rr_dl_t *dl, const char *name, int value)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, name, &fn) == RR_OK) {
		((void (*)(int)) fn)(value);
	}
}

static const char *call_text(const rr_dl_t *dl, int idx)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, "rr_test_ext_text", &fn) != RR_OK) {
		return "";
	}

	return ((const char *(*)(int) ) fn)(idx);
}

static int settings_values(const char *path)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_settings_t none = {"/data", NULL, 0, 0, NULL};
	rr_dl_t dl;
	rr_ext_item_t items[] = {{"count", "7", 3},  {"cache", "2MB", 4}, {"every", "30s", 5},
	                         {"on", "true", 6},  {"mode", "full", 7}, {"file", "/abs/y.dat", 8},
	                         {"token", "abc", 9}};

	CHECK(rr_dl_open(path, &dl) == RR_OK);

	/* No section: every setting takes its default, and a relative path starts at base_dir. */
	CHECK(load_with(path, &none, &m) == RR_OK && m != NULL);
	CHECK(call_num(&dl, "rr_test_ext_num", 0) == 5 &&
	      call_num(&dl, "rr_test_ext_num", 1) == 1048576);
	CHECK(call_num(&dl, "rr_test_ext_num", 2) == 10000 && call_num(&dl, "rr_test_ext_num", 3) == 0);
	CHECK(call_num(&dl, "rr_test_ext_num", 4) == 1 && strcmp(call_text(&dl, 0), "fast") == 0);
	CHECK(strcmp(call_text(&dl, 1), "/data/stats/x.dat") == 0);
	CHECK(strcmp(call_text(&dl, 2), "default-token") == 0);
	CHECK(call_int(&dl, "rr_test_ext_wrong_type") == 3);
	CHECK(call_int(&dl, "rr_test_ext_late_setting") == -1);
	CHECK(call_int(&dl, "rr_test_ext_late_table") == -1);
	rr_ext_unload(m);

	/* Values from the file, with units. */
	CHECK(load_items(path, "test_settings", items, 7, &m) == RR_OK && m != NULL);
	CHECK(call_num(&dl, "rr_test_ext_num", 0) == 7 &&
	      call_num(&dl, "rr_test_ext_num", 1) == 2097152);
	CHECK(call_num(&dl, "rr_test_ext_num", 2) == 30000 && call_num(&dl, "rr_test_ext_num", 3) == 1);
	CHECK(call_num(&dl, "rr_test_ext_num", 4) == 2 && strcmp(call_text(&dl, 0), "full") == 0);
	CHECK(strcmp(call_text(&dl, 1), "/abs/y.dat") == 0 && strcmp(call_text(&dl, 2), "abc") == 0);

	/* A reload sorts a new value by the declared flag, type, range and choices. */
	CHECK(rr_ext_setting_change(m, "test_settings", "lcount", "50", "/d") ==
	      RR_EXT_SETTING_CHANGE_LIVE);
	CHECK(rr_ext_setting_change(m, "test_settings", "lcount", "101", "/d") ==
	      RR_EXT_SETTING_CHANGE_INVALID);
	CHECK(rr_ext_setting_change(m, "test_settings", "lcount", "x", "/d") ==
	      RR_EXT_SETTING_CHANGE_INVALID);
	CHECK(rr_ext_setting_change(m, "test_settings", "lmode", "full", "/d") ==
	      RR_EXT_SETTING_CHANGE_LIVE);
	CHECK(rr_ext_setting_change(m, "test_settings", "lmode", "turbo", "/d") ==
	      RR_EXT_SETTING_CHANGE_INVALID);
	CHECK(rr_ext_setting_change(m, "test_settings", "count", "7", "/d") ==
	      RR_EXT_SETTING_CHANGE_RESTART);
	CHECK(rr_ext_setting_change(m, "test_settings", "nope", "1", "/d") ==
	      RR_EXT_SETTING_CHANGE_UNKNOWN);
	CHECK(rr_ext_setting_change(m, "other", "lcount", "1", "/d") == RR_EXT_SETTING_CHANGE_NO_EXT);
	CHECK(rr_ext_setting_change(NULL, "test_settings", "lcount", "1", "/d") ==
	      RR_EXT_SETTING_CHANGE_NO_EXT);

	/* Apply: all or nothing, the hook sees the new values, a refusal puts the old ones back. */
	rr_ext_setting_change_item_t one[] = {{"lcount", "5", "50"}};
	rr_ext_setting_change_item_t two[] = {{"lcount", "50", "60"}, {"lmode", "fast", "full"}};
	rr_ext_setting_change_item_t bad[] = {{"lcount", "50", "70"}, {"lmode", "fast", "turbo"}};
	rr_ext_setting_change_item_t slow[] = {{"count", "7", "8"}};

	CHECK(rr_ext_settings_apply(m, "test_settings", one, 1, "/d") == RR_OK);
	CHECK(call_num(&dl, "rr_test_ext_live_read", 0) == 50);
	CHECK(call_num(&dl, "rr_test_ext_sc", 0) == 1 && call_num(&dl, "rr_test_ext_sc", 1) == 50);
	CHECK(rr_ext_settings_apply(m, "test_settings", two, 2, "/d") == RR_OK);
	CHECK(call_num(&dl, "rr_test_ext_live_read", 0) == 60 &&
	      call_num(&dl, "rr_test_ext_live_read", 1) == 'f');
	CHECK(call_num(&dl, "rr_test_ext_sc", 2) == 2 && call_num(&dl, "rr_test_ext_sc", 3) == 'f');
	CHECK(rr_ext_settings_apply(m, "test_settings", bad, 2, "/d") == RR_ERR_INVALID);
	CHECK(rr_ext_settings_apply(m, "test_settings", slow, 1, "/d") == RR_ERR_INVALID);
	CHECK(call_num(&dl, "rr_test_ext_live_read", 0) == 60 &&
	      call_num(&dl, "rr_test_ext_sc", 0) == 2);
	call_set(&dl, "rr_test_ext_sc_result", 9);
	CHECK(rr_ext_settings_apply(m, "test_settings", one, 1, "/d") == RR_ERR_DENIED);
	CHECK(call_num(&dl, "rr_test_ext_live_read", 0) == 60 &&
	      call_num(&dl, "rr_test_ext_sc", 0) == 3);
	call_set(&dl, "rr_test_ext_sc_result", 0);
	CHECK(rr_ext_settings_apply(m, "nope", one, 1, "/d") == RR_ERR_NOT_FOUND);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	return 0;
}

static int test_settings_values(void)
{
	return settings_values(EXT_SETTINGS) != 0 || settings_values(EXT_SETTINGS_TABLE) != 0;
}

static int bad_item(const char *key, const char *value)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_item_t item = {key, value, 3};

	CHECK(load_items(EXT_SETTINGS, "test_settings", &item, 1, &m) == RR_ERR_INVALID && m == NULL);
	return 0;
}

static int test_settings_refused(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_item_t ok = {"count", "9", 3};
	rr_ext_section_t other = {"nobody", 4, &ok, 1};
	rr_ext_settings_t no_base = {NULL, NULL, 0, 0, NULL};
	rr_ext_settings_t stray = {"/data", &other, 1, 0, NULL};

	/* Out of range, not a number, a missing unit, a bad bool, a bad enum word, a long string. */
	CHECK(bad_item("count", "0") == 0 && bad_item("count", "101") == 0);
	CHECK(bad_item("count", "abc") == 0 && bad_item("count", "-1") == 0);
	CHECK(bad_item("cache", "512") == 0 && bad_item("cache", "1mb") == 0);
	CHECK(bad_item("every", "5") == 0 && bad_item("every", "999ms") == 0);
	CHECK(bad_item("on", "yes") == 0 && bad_item("mode", "turbo") == 0);
	CHECK(bad_item("mode", "fast,full") == 0 && bad_item("file", "") == 0);

	/* A key that the extension did not declare. */
	CHECK(bad_item("nokey", "1") == 0);

	/* A relative path with no base directory. */
	CHECK(load_with(EXT_SETTINGS, &no_base, &m) == RR_ERR_INVALID && m == NULL);

	/* A section that no loaded extension owns, also when no extension is listed. */
	CHECK(load_with(EXT_SETTINGS, &stray, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(rr_ext_load(NULL, 0, &stray, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(rr_ext_load(NULL, 0, &no_base, &m) == RR_OK && m == NULL);
	return 0;
}

static int test_settings_required(void)
{
	rr_ext_manager_t *m = NULL;
	rr_dl_t dl;
	rr_ext_item_t stray[] = {{"must", "hi", 3}, {"nokey", "1", 4}};
	rr_ext_item_t must = {"must", "hi", 3};
	rr_ext_settings_t none = {"/data", NULL, 0, 0, NULL};

	CHECK(rr_dl_open(EXT_SETTINGS_REQ, &dl) == RR_OK);

	/* An undeclared key is found after init returned, so the extension is shut down. */
	CHECK(call_int(&dl, "rr_test_ext_shutdown_called") == 0);
	CHECK(load_items(EXT_SETTINGS_REQ, "test_settings", stray, 2, &m) == RR_ERR_INVALID);
	CHECK(m == NULL && call_int(&dl, "rr_test_ext_shutdown_called") == 1);

	CHECK(load_with(EXT_SETTINGS_REQ, &none, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(load_items(EXT_SETTINGS_REQ, "test_settings", &must, 1, &m) == RR_OK && m != NULL);
	CHECK(strcmp(call_text(&dl, 3), "hi") == 0);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	return 0;
}

/* Every hook runs whatever the role of the node, and sees the group and the role it was given. */
static int test_event_role(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_roll_event_t ro = {.group_id = 7, .group_role = RR_EXT_ROLE_FOLLOWER};
	rr_ext_apply_event_t ap = {.group_id = 7, .group_role = RR_EXT_ROLE_LEARNER};
	rr_ext_flush_event_t fl = {.group_id = 8, .group_role = RR_EXT_ROLE_LEADER};
	rr_dl_t dl;

	CHECK(rr_dl_open(EXT_LEADER, &dl) == RR_OK);
	CHECK(load_path(EXT_LEADER, &m) == RR_OK && m != NULL);
	CHECK(call_int1(&dl, "rr_test_ext_role_group", 7) == 0);

	rr_hooks_after_roll(&ro, 0, RR_EXT_MASK_ALL);
	rr_hooks_after_apply(&ap, 0);
	rr_hooks_after_flush(&fl, 0);
	CHECK(call_int1(&dl, "rr_test_ext_hook_count", 26) == 1);
	CHECK(call_int1(&dl, "rr_test_ext_hook_count", 18) == 1);
	CHECK(call_int1(&dl, "rr_test_ext_hook_count", 19) == 1);

	/* Roll as a follower and apply as a learner of group 7; the flush of group 8 is not counted. */
	CHECK(call_int1(&dl, "rr_test_ext_role_count", 0 * 4 + 2) == 1);
	CHECK(call_int1(&dl, "rr_test_ext_role_count", 1 * 4 + 3) == 1);

	for (int which = 0; which < 5 * 4; which++) {
		CHECK(call_int1(&dl, "rr_test_ext_role_count", which) == (which == 2 || which == 7));
	}

	rr_ext_unload(m);
	rr_dl_close(&dl);
	return 0;
}

static int test_add_late(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t good = {EXT_LATE_A};
	rr_ext_spec_t other = {EXT_LATE_B};
	rr_ext_spec_t bad_init = {EXT_INIT_FAILS};
	rr_ext_spec_t sink = {EXT_SINK_LOGS};
	rr_ext_accept_event_t ev;
	rr_dl_t dgood;
	rr_dl_t dother;

	memset(&ev, 0, sizeof(ev));
	CHECK(rr_dl_open(EXT_LATE_A, &dgood) == RR_OK);
	CHECK(rr_dl_open(EXT_LATE_B, &dother) == RR_OK);

	/* A module that asks for a log sink cannot load after startup, and leaves no manager. */
	CHECK(rr_ext_add(&m, &sink, NULL) == RR_ERR_INVALID && m == NULL && !rr_hooks_active());

	/* The first add makes the manager. */
	CHECK(rr_ext_add(&m, &good, NULL) == RR_OK && m != NULL);
	CHECK(rr_hooks_active() && rr_ext_count(m) == 1 && rr_ext_has_path(m, EXT_LATE_A));
	CHECK(rr_hooks_before_accept(&ev) == RR_EXT_CONTINUE);
	CHECK(call_int1(&dgood, "rr_test_ext_hook_count", 0) == 1);

	CHECK(rr_ext_add(&m, &other, NULL) == RR_OK && rr_ext_count(m) == 2);
	CHECK(strcmp(rr_ext_path(m, 1), EXT_LATE_B) == 0 && rr_ext_path(m, 2) == NULL);
	CHECK(rr_hooks_before_accept(&ev) == RR_EXT_CONTINUE);
	CHECK(call_int1(&dgood, "rr_test_ext_hook_count", 0) == 2);
	CHECK(call_int1(&dother, "rr_test_ext_hook_count", 0) == 1);

	/* A repeat of a name, a failed init and a missing file change nothing. */
	CHECK(rr_ext_add(&m, &other, NULL) == RR_ERR_INVALID && rr_ext_count(m) == 2);
	CHECK(rr_ext_add(&m, &bad_init, NULL) == RR_ERR_INVALID && rr_ext_count(m) == 2);

	rr_ext_spec_t missing = {"/nonexistent/none.so"};

	CHECK(rr_ext_add(&m, &missing, NULL) == RR_ERR_NOT_FOUND && rr_ext_count(m) == 2);
	CHECK(rr_hooks_before_accept(&ev) == RR_EXT_CONTINUE);
	CHECK(call_int1(&dgood, "rr_test_ext_hook_count", 0) == 3);
	CHECK(call_int1(&dother, "rr_test_ext_hook_count", 0) == 2);

	rr_ext_unload(m);
	CHECK(!rr_hooks_active());
	rr_dl_close(&dgood);
	rr_dl_close(&dother);
	return 0;
}

/* A reader calls the hooks while the main thread adds an extension. TSan checks the publish. */
static void *reader_main(void *arg)
{
	atomic_bool *stop = arg;
	rr_ext_accept_event_t ev;

	memset(&ev, 0, sizeof(ev));

	while (!atomic_load(stop)) {
		if (rr_hooks_before_accept(&ev) != RR_EXT_CONTINUE) {
			return (void *) 1;
		}

		rr_hooks_after_accept(&ev, RR_EXT_ACCEPT_OK);
	}

	return NULL;
}

static int test_add_during_dispatch(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t good = {EXT_LATE_A};
	rr_ext_spec_t other = {EXT_LATE_B};
	atomic_bool stop;
	rr_thread_t reader;
	void *result = NULL;

	atomic_init(&stop, false);
	CHECK(rr_ext_add(&m, &good, NULL) == RR_OK);
	CHECK(rr_thread_create(&reader, reader_main, &stop) == RR_OK);
	rr_clock_sleep_ms(20);
	CHECK(rr_ext_add(&m, &other, NULL) == RR_OK);
	rr_clock_sleep_ms(20);
	atomic_store(&stop, true);
	CHECK(rr_thread_join(&reader, &result) == RR_OK && result == NULL);
	CHECK(rr_ext_count(m) == 2);
	rr_ext_unload(m);
	return 0;
}

/* A topic-scoped extension runs the hooks of a topic only when its bit is in the mask. */
typedef int (*fwrite_fn)(const char *, size_t);
typedef int (*fread_fn)(const char *, size_t *);
typedef int (*fname_fn)(const char *);
typedef int (*flist_fn)(const char *, int);

static int f_write(const rr_dl_t *dl, const char *name, size_t len)
{
	rr_dl_fn_t fn = NULL;

	return rr_dl_sym(dl, "rr_test_ext_fwrite", &fn) == RR_OK ? ((fwrite_fn) fn)(name, len) : -1000;
}

static int f_read(const rr_dl_t *dl, const char *name, size_t *len)
{
	rr_dl_fn_t fn = NULL;

	*len = 0;
	return rr_dl_sym(dl, "rr_test_ext_fread", &fn) == RR_OK ? ((fread_fn) fn)(name, len) : -1000;
}

static int f_remove(const rr_dl_t *dl, const char *name)
{
	rr_dl_fn_t fn = NULL;

	return rr_dl_sym(dl, "rr_test_ext_fremove", &fn) == RR_OK ? ((fname_fn) fn)(name) : -1000;
}

static int f_list(const rr_dl_t *dl, const char *must, int stop_after)
{
	rr_dl_fn_t fn = NULL;

	return rr_dl_sym(dl, "rr_test_ext_flist", &fn) == RR_OK ? ((flist_fn) fn)(must, stop_after)
	                                                        : -1000;
}

static int load_files(const char *base, const char *quota, rr_ext_manager_t **m)
{
	rr_ext_item_t item = {"quota", quota, 2};
	rr_ext_section_t sec = {"test_files", 1, &item, 1};
	rr_ext_settings_t st = {base, &sec, 1, 0, NULL};

	return load_with(EXT_FILES, &st, m) == RR_OK ? 0 : 1;
}

static int test_local_files(void)
{
	char base[64];
	char dir[200];
	char path[260];
	rr_ext_manager_t *m = NULL;
	rr_path_kind_t kind;
	rr_dl_t dl;
	size_t len = 0;
	char long_name[80];

	snprintf(base, sizeof(base), "files_base_%ld", (long) getpid());
	snprintf(dir, sizeof(dir), "%s/extensions/test_files/local", base);
	memset(long_name, 'a', sizeof(long_name));
	long_name[65] = '\0';

	CHECK(rr_dl_open(EXT_FILES, &dl) == RR_OK);
	CHECK(load_files(base, "1KB", &m) == 0 && m != NULL);

	/* Write, read back, replace; the quota counts the other files and skips the one replaced. */
	CHECK(f_write(&dl, "a", 600) == 0 && f_read(&dl, "a", &len) == 0 && len == 600);
	snprintf(path, sizeof(path), "%s/a", dir);
	CHECK(rr_path_kind(path, &kind) == RR_OK && kind == RR_PATH_FILE);
	CHECK(f_write(&dl, "b", 600) == RR_EXT_FILE_QUOTA);
	CHECK(f_read(&dl, "b", &len) == RR_EXT_FILE_NOT_FOUND);
	CHECK(f_write(&dl, "a", 900) == 0 && f_read(&dl, "a", &len) == 0 && len == 900);
	CHECK(f_write(&dl, "b", 124) == 0 && f_write(&dl, "b", 125) == RR_EXT_FILE_QUOTA);
	CHECK(f_write(&dl, "b", 100) == 0);
	CHECK(f_write(&dl, "z.dat", 0) == 0 && f_read(&dl, "z.dat", &len) == 0 && len == 0);

	/* list: every file once, no temporary file, and a stop is not an error. */
	CHECK(f_list(&dl, "b", 0) == 3 && f_list(&dl, "nope", 0) == -1);
	CHECK(f_list(&dl, NULL, 1) == 1);

	/* A bad name, a link and a missing file. */
	CHECK(f_write(&dl, "../x", 1) == RR_EXT_FILE_INVALID && f_write(&dl, "/x", 1) == -2);
	CHECK(f_write(&dl, ".hid", 1) == -2 && f_write(&dl, "UP", 1) == -2 &&
	      f_write(&dl, "", 1) == -2);
	CHECK(f_write(&dl, "a/b", 1) == -2 && f_write(&dl, long_name, 1) == -2);
	CHECK(f_read(&dl, "../a", &len) == -2 && f_remove(&dl, "..") == -2);
	CHECK(f_remove(&dl, "nope") == 0);
	snprintf(path, sizeof(path), "%s/link", dir);
	CHECK(symlink("a", path) == 0);
	CHECK(f_read(&dl, "link", &len) == RR_EXT_FILE_INVALID);
	CHECK(f_write(&dl, "link", 1) == RR_EXT_FILE_INVALID);
	CHECK(f_remove(&dl, "link") == 0 && rr_path_kind(path, &kind) == RR_ERR_NOT_FOUND);

	/* The files are still there after a restart. */
	rr_ext_unload(m);
	m = NULL;
	CHECK(load_files(base, "1KB", &m) == 0 && f_read(&dl, "a", &len) == 0 && len == 900);
	rr_ext_unload(m);
	m = NULL;

	/* A quota of 0 refuses every write but not a read or a remove. */
	CHECK(load_files(base, "0", &m) == 0);
	CHECK(f_write(&dl, "c", 1) == RR_EXT_FILE_QUOTA && f_read(&dl, "a", &len) == 0);
	CHECK(f_remove(&dl, "a") == 0 && f_remove(&dl, "b") == 0 && f_remove(&dl, "z.dat") == 0);
	CHECK(f_list(&dl, NULL, 0) == 0);
	rr_ext_unload(m);
	m = NULL;
	CHECK(rr_dir_remove(dir) == RR_OK);
	snprintf(path, sizeof(path), "%s/extensions/test_files", base);
	CHECK(rr_dir_remove(path) == RR_OK);
	snprintf(path, sizeof(path), "%s/extensions", base);
	CHECK(rr_dir_remove(path) == RR_OK && rr_dir_remove(base) == RR_OK);

	/* No data directory: no local files. */
	CHECK(load_with(EXT_FILES, NULL, &m) == RR_OK);
	CHECK(f_write(&dl, "a", 1) == RR_EXT_FILE_INVALID && f_list(&dl, NULL, 0) == -2);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	return 0;
}

typedef struct fake_seal {
	char aad[160];
	size_t aad_len;
	int seals;
	int opens;
} fake_seal_t;

#define FAKE_OVERHEAD 16u

static uint64_t fake_tag(const void *aad, size_t n)
{
	uint64_t h = 1469598103934665603ull;

	for (size_t i = 0; i < n; i++) {
		h = (h ^ ((const uint8_t *) aad)[i]) * 1099511628211ull;
	}

	return h;
}

static void fake_note(fake_seal_t *f, const void *aad, size_t aad_len)
{
	f->aad_len = aad_len <= sizeof(f->aad) ? aad_len : 0;
	memcpy(f->aad, aad, f->aad_len);
}

static int fake_seal_fn(void *ctx, const void *aad, size_t aad_len, const void *in, size_t len,
                        void *out)
{
	fake_seal_t *f = ctx;
	uint8_t *o = out;
	uint64_t tag = fake_tag(aad, aad_len);

	f->seals++;
	fake_note(f, aad, aad_len);

	for (size_t i = 0; i < 8; i++) {
		o[i] = (uint8_t) (tag >> (8u * i));
	}

	memcpy(o + 8, "SEALFAKE", 8);

	for (size_t i = 0; i < len; i++) {
		o[FAKE_OVERHEAD + i] = (uint8_t) (((const uint8_t *) in)[i] ^ 0x5au);
	}

	return 0;
}

static int fake_open_fn(void *ctx, const void *aad, size_t aad_len, const void *in, size_t in_len,
                        void *out)
{
	fake_seal_t *f = ctx;
	const uint8_t *p = in;
	uint64_t tag = fake_tag(aad, aad_len);

	f->opens++;
	fake_note(f, aad, aad_len);

	if (in_len < FAKE_OVERHEAD || memcmp(p + 8, "SEALFAKE", 8) != 0) {
		return -1;
	}

	for (size_t i = 0; i < 8; i++) {
		if (p[i] != (uint8_t) (tag >> (8u * i))) {
			return -1;
		}
	}

	for (size_t i = 0; i + FAKE_OVERHEAD < in_len; i++) {
		((uint8_t *) out)[i] = (uint8_t) (p[FAKE_OVERHEAD + i] ^ 0x5au);
	}

	return 0;
}

static int real_seal_fn(void *ctx, const void *aad, size_t aad_len, const void *in, size_t len,
                        void *out)
{
	return rr_crypto_seal(ctx, aad, aad_len, in, len, out) == RR_OK ? 0 : 1;
}

static int real_open_fn(void *ctx, const void *aad, size_t aad_len, const void *in, size_t in_len,
                        void *out)
{
	return rr_crypto_unseal(ctx, aad, aad_len, in, in_len, out) == RR_OK ? 0 : 1;
}

static int raw_read(const char *path, uint8_t *buf, size_t cap, size_t *n)
{
	rr_file_t f = {.fd = -1};
	uint64_t size = 0;

	*n = 0;

	if (rr_file_open(path, RR_FILE_READ, &f) != RR_OK) {
		return 1;
	}

	rr_status_t st = rr_file_size(&f, &size);

	if (st == RR_OK && size <= cap) {
		st = rr_file_pread(&f, buf, (size_t) size, 0, n);
	}

	rr_file_close(&f);
	return st == RR_OK && *n == size ? 0 : 1;
}

static int raw_write(const char *path, const char *data, size_t len)
{
	rr_file_t f = {.fd = -1};

	if (rr_file_open(path, RR_FILE_WRITE | RR_FILE_CREATE, &f) != RR_OK) {
		return 1;
	}

	rr_status_t st = rr_file_pwrite(&f, data, len, 0);

	rr_file_close(&f);
	return st == RR_OK ? 0 : 1;
}

static rr_status_t load_sealed(const char *base, const rr_ext_seal_t *seal, rr_ext_manager_t **m)
{
	rr_ext_item_t item = {"quota", "1KB", 2};
	rr_ext_section_t sec = {"test_files", 1, &item, 1};
	rr_ext_settings_t st = {base, &sec, 1, 0, seal};

	return load_with(EXT_FILES, &st, m);
}

static int test_sealed_files(void)
{
	static const char want_aad[] = "RRLFtest_files\0a";
	char base[64];
	char dir[200];
	char path[260];
	char other[260];
	uint8_t raw[2048];
	size_t n = 0;
	size_t len = 0;
	fake_seal_t fs;
	rr_ext_seal_t seal = {&fs, FAKE_OVERHEAD, fake_seal_fn, fake_open_fn};
	rr_ext_manager_t *m = NULL;
	rr_dl_t dl;

	memset(&fs, 0, sizeof(fs));
	snprintf(base, sizeof(base), "seal_base_%ld", (long) getpid());
	snprintf(dir, sizeof(dir), "%s/extensions/test_files/local", base);
	CHECK(rr_dl_open(EXT_FILES, &dl) == RR_OK);
	CHECK(load_sealed(base, &seal, &m) == RR_OK && m != NULL);

	/* The file on disk is 16 bytes longer than the data and holds no plain byte. */
	snprintf(path, sizeof(path), "%s/a", dir);
	CHECK(f_write(&dl, "a", 600) == 0 && fs.seals == 1);
	CHECK(raw_read(path, raw, sizeof(raw), &n) == 0 && n == 616);

	for (size_t i = FAKE_OVERHEAD; i < n; i++) {
		CHECK(raw[i] != 'x');
	}

	CHECK(f_read(&dl, "a", &len) == 0 && len == 600 && fs.opens == 1);
	CHECK(fs.aad_len == sizeof(want_aad) - 1u && memcmp(fs.aad, want_aad, fs.aad_len) == 0);

	/* The quota counts the stored bytes: 616 + 408 fits, 616 + 409 does not. */
	CHECK(f_write(&dl, "b", 392) == 0 && f_write(&dl, "b", 393) == RR_EXT_FILE_QUOTA);

	/* A file with no data is still sealed, and reads back as no data. */
	CHECK(f_remove(&dl, "b") == 0 && f_write(&dl, "z.dat", 0) == 0);
	snprintf(other, sizeof(other), "%s/z.dat", dir);
	CHECK(raw_read(other, raw, sizeof(raw), &n) == 0 && n == FAKE_OVERHEAD);
	CHECK(f_read(&dl, "z.dat", &len) == 0 && len == 0);

	/* A file that moved on disk does not open: the file name is in the AAD. */
	snprintf(other, sizeof(other), "%s/m", dir);
	CHECK(rr_file_rename(path, other) == RR_OK);
	CHECK(f_read(&dl, "m", &len) == RR_EXT_FILE_IO);

	/* A file shorter than the overhead. */
	snprintf(path, sizeof(path), "%s/short", dir);
	CHECK(raw_write(path, "abc", 3) == 0 && f_read(&dl, "short", &len) == RR_EXT_FILE_IO);
	CHECK(f_remove(&dl, "m") == 0 && f_remove(&dl, "short") == 0);

	/* A sealed file read with no seal is not plain data: the extension sees the stored bytes. */
	rr_ext_unload(m);
	m = NULL;
	CHECK(load_sealed(base, NULL, &m) == RR_OK);
	CHECK(f_read(&dl, "z.dat", &len) == -100 && len == FAKE_OVERHEAD);
	CHECK(f_write(&dl, "p", 600) == 0);
	rr_ext_unload(m);
	m = NULL;

	/* A plain file read with a seal does not open. */
	CHECK(load_sealed(base, &seal, &m) == RR_OK);
	CHECK(f_read(&dl, "p", &len) == RR_EXT_FILE_IO);
	CHECK(f_remove(&dl, "p") == 0 && f_remove(&dl, "z.dat") == 0);
	rr_ext_unload(m);
	m = NULL;

	/* The real AEAD: 68 bytes of overhead, and one changed byte on disk does not open. */
	uint8_t kek[RR_KEY_BYTES];
	rr_ext_seal_t real = {kek, RR_SEALED_OVERHEAD, real_seal_fn, real_open_fn};

	memset(kek, 0x42, sizeof(kek));
	CHECK(load_sealed(base, &real, &m) == RR_OK);
	snprintf(path, sizeof(path), "%s/r", dir);
	CHECK(f_write(&dl, "r", 100) == 0);
	CHECK(raw_read(path, raw, sizeof(raw), &n) == 0 && n == 100u + RR_SEALED_OVERHEAD);
	CHECK(f_read(&dl, "r", &len) == 0 && len == 100);
	raw[n - 1u] ^= 1u;
	CHECK(raw_write(path, (const char *) raw, n) == 0);
	CHECK(f_read(&dl, "r", &len) == RR_EXT_FILE_IO);
	CHECK(f_remove(&dl, "r") == 0);
	rr_ext_unload(m);
	m = NULL;

	/* A seal with no function or no overhead is refused at load. */
	rr_ext_seal_t no_fn = {&fs, FAKE_OVERHEAD, NULL, fake_open_fn};
	rr_ext_seal_t no_overhead = {&fs, 0, fake_seal_fn, fake_open_fn};

	CHECK(load_sealed(base, &no_fn, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(load_sealed(base, &no_overhead, &m) == RR_ERR_INVALID && m == NULL);

	CHECK(rr_dir_remove(dir) == RR_OK);
	snprintf(path, sizeof(path), "%s/extensions/test_files", base);
	CHECK(rr_dir_remove(path) == RR_OK);
	snprintf(path, sizeof(path), "%s/extensions", base);
	CHECK(rr_dir_remove(path) == RR_OK && rr_dir_remove(base) == RR_OK);
	rr_dl_close(&dl);
	return 0;
}

struct fake_propose {
	int rc;
	int calls;
	char ext[64];
	char topic[64];
	uint32_t version;
	size_t len;
};

static int fake_propose(void *ctx, const char *ext, const char *topic, uint32_t expected_version,
                        const uint8_t *blob, size_t len, uint32_t *new_version)
{
	struct fake_propose *f = ctx;

	f->calls++;
	snprintf(f->ext, sizeof(f->ext), "%s", ext);
	snprintf(f->topic, sizeof(f->topic), "%s", topic);
	f->version = expected_version;
	f->len = len;
	*new_version = expected_version + 1u;
	return f->rc + (blob == NULL ? 1000 : 0);
}

struct fake_blob {
	int rc;
	int calls;
	char ext[64];
	char topic[64];
};

static int fake_blob_get(void *ctx, const char *ext, const char *topic, uint8_t **blob, size_t *len,
                         uint32_t *version)
{
	struct fake_blob *f = ctx;

	f->calls++;
	snprintf(f->ext, sizeof(f->ext), "%s", ext);
	snprintf(f->topic, sizeof(f->topic), "%s", topic);

	if (f->rc != 0) {
		return f->rc;
	}

	*blob = rr_alloc(RR_MEM_EXT, 12);

	if (*blob == NULL) {
		return RR_EXT_PROPOSE_BUSY;
	}

	memcpy(*blob, "0123456789ab", 12);
	*len = 12;
	*version = 9;
	return 0;
}

typedef struct fake_file {
	int calls;
	char ext[64];
	char name[64];
	size_t len;
} fake_file_t;

static fake_file_t g_fake_file;

static int fake_file_write(void *ctx, const char *ext, const char *name, uint32_t expected_version,
                           const uint8_t *data, size_t len, bool remove, uint32_t *new_version)
{
	fake_file_t *f = ctx;

	(void) expected_version;
	(void) data;
	(void) remove;
	f->calls++;
	snprintf(f->ext, sizeof(f->ext), "%s", ext);
	snprintf(f->name, sizeof(f->name), "%s", name);
	f->len = len;
	*new_version = 7;
	return 0;
}

static int test_commands(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_command_info_t info;
	rr_ext_command_result_t res;
	rr_dl_t dl;
	uint8_t reply[16];

	CHECK(rr_dl_open(EXT_COMMANDS, &dl) == RR_OK);
	CHECK(rr_hooks_command_find("test_cmds", "echo", &info) == RR_ERR_NOT_FOUND);

	/* An extension with commands and no hooks is still found. */
	CHECK(load_path(EXT_COMMANDS, &m) == RR_OK && m != NULL);
	CHECK(call_int(&dl, "rr_test_ext_bad_regs") == 7 &&
	      call_int(&dl, "rr_test_ext_late_command") == -1);
	CHECK(!rr_hooks_active());
	CHECK(rr_hooks_command_find("test_cmds", "echo", &info) == RR_OK);
	CHECK(info.scope == RR_EXT_CMD_TOPIC && info.action == RR_EXT_ACTION_CONSUME);
	CHECK(rr_hooks_command_find("test_cmds", "fail", &info) == RR_OK);
	CHECK(info.scope == RR_EXT_CMD_GLOBAL && info.action == RR_EXT_ACTION_ADMIN);
	CHECK(rr_hooks_command_find("test_cmds", "late", &info) == RR_ERR_NOT_FOUND);
	CHECK(rr_hooks_command_find("test_cmds", "x1", &info) == RR_ERR_NOT_FOUND);
	CHECK(rr_hooks_command_find("nobody", "echo", &info) == RR_ERR_NOT_FOUND);
	CHECK(rr_hooks_command_find("test_cmds", NULL, &info) == RR_ERR_NOT_FOUND);

	/* A call: the handler gets the body, the reply comes back. */
	CHECK(rr_hooks_command_call("test_cmds", "echo", "orders", "alice", (const uint8_t *) "hello",
	                            5, reply, sizeof(reply), &res) == RR_OK);
	CHECK(res.code == 0 && res.reply_len == 5 && memcmp(reply, "hello", 5) == 0);
	CHECK(rr_hooks_command_call("test_cmds", "echo", "orders", "alice", NULL, 0, reply,
	                            sizeof(reply), &res) == RR_OK &&
	      res.code == 0 && res.reply_len == 0);

	/* The handler's own error code, and a text with the line break blanked. */
	CHECK(rr_hooks_command_call("test_cmds", "fail", "", "bob", NULL, 0, reply, sizeof(reply),
	                            &res) == RR_OK);
	CHECK(res.code == 7 && res.reply_len == 0 && strcmp(res.text, "bad thing bob") == 0);

	/* The scope: a topic op needs a topic, a global op needs none. */
	CHECK(rr_hooks_command_call("test_cmds", "echo", "", "alice", NULL, 0, reply, sizeof(reply),
	                            &res) == RR_ERR_INVALID);
	CHECK(rr_hooks_command_call("test_cmds", "fail", "orders", "bob", NULL, 0, reply, sizeof(reply),
	                            &res) == RR_ERR_INVALID);

	/* A reply past the room, a negative code, an unknown op and an oversize body. */
	CHECK(rr_hooks_command_call("test_cmds", "over", "", "bob", NULL, 0, reply, sizeof(reply),
	                            &res) == RR_ERR_INVALID);
	CHECK(rr_hooks_command_call("test_cmds", "neg", "", "bob", NULL, 0, reply, sizeof(reply),
	                            &res) == RR_ERR_INVALID);
	CHECK(rr_hooks_command_call("test_cmds", "nope", "", "bob", NULL, 0, reply, sizeof(reply),
	                            &res) == RR_ERR_NOT_FOUND);
	CHECK(rr_hooks_command_call("test_cmds", "echo", "orders", "alice", reply,
	                            RR_EXT_CMD_BODY_MAX + 1u, reply, sizeof(reply),
	                            &res) == RR_ERR_INVALID);
	CHECK(rr_hooks_command_call("test_cmds", "echo", "orders", "alice",
	                            (const uint8_t *) "0123456789abcdefg", 17, reply, sizeof(reply),
	                            &res) == RR_OK &&
	      res.code == 1);

	/* propose_blob: only inside a TOPIC handler that the server called with a propose function. */
	{
		struct fake_propose f = {0};
		rr_hooks_call_t call = {.propose = fake_propose, .ctx = &f};
		uint8_t body[8] = {2, 0, 0, 0, 'a', 'b', 'c', 'd'};

		CHECK(call_int(&dl, "rr_test_ext_propose_outside") == RR_EXT_PROPOSE_INVALID);
		CHECK(call_int(&dl, "rr_test_ext_gfile_outside") == RR_EXT_FILE_CONTEXT);

		/* A host thread may write, once the server has given the calls: it reaches the ops. */
		CHECK(call_int(&dl, "rr_test_ext_gfile_worker") == RR_EXT_FILE_INVALID);

		rr_hooks_file_ops_t ops = {.write = fake_file_write, .load = NULL, .ctx = &g_fake_file};

		g_fake_file = (fake_file_t) {0};
		rr_hooks_set_file_ops(&ops);
		CHECK(call_int(&dl, "rr_test_ext_gfile_worker") == 0);
		CHECK(g_fake_file.calls == 1 && strcmp(g_fake_file.ext, "test_cmds") == 0 &&
		      strcmp(g_fake_file.name, "g1") == 0 && g_fake_file.len == 1);
		rr_hooks_set_file_ops(NULL);
		CHECK(rr_hooks_command_call("test_cmds", "put", "orders", "alice", body, sizeof(body),
		                            reply, sizeof(reply), &res) == RR_OK);
		CHECK(res.code == -RR_EXT_PROPOSE_INVALID && f.calls == 0);
		CHECK(rr_hooks_command_run("test_cmds", "put", "orders", "alice", body, sizeof(body), reply,
		                           sizeof(reply), &call, &res) == RR_OK);
		CHECK(res.code == 0 && res.reply_len == 4 && reply[0] == 3 && f.calls == 1);
		CHECK(strcmp(f.ext, "test_cmds") == 0 && strcmp(f.topic, "orders") == 0 && f.version == 2 &&
		      f.len == 4);
		f.rc = RR_EXT_PROPOSE_CONFLICT;
		CHECK(rr_hooks_command_run("test_cmds", "put", "orders", "alice", body, sizeof(body), reply,
		                           sizeof(reply), &call, &res) == RR_OK);
		CHECK(res.code == -RR_EXT_PROPOSE_CONFLICT && f.calls == 2);
		CHECK(rr_hooks_command_run("test_cmds", "put", "orders", "alice", body, 2, reply,
		                           sizeof(reply), &call, &res) == RR_OK &&
		      res.code == 100 && f.calls == 2);
		f.rc = 0;
		CHECK(rr_hooks_command_run("test_cmds", "putg", "", "alice", body, sizeof(body), reply,
		                           sizeof(reply), &call, &res) == RR_OK);
		CHECK(res.code == -RR_EXT_PROPOSE_INVALID && f.calls == 2);
		CHECK(rr_hooks_command_run("test_cmds", "big", "orders", "alice", NULL, 0, reply,
		                           sizeof(reply), &call, &res) == RR_OK);
		CHECK(res.code == -RR_EXT_PROPOSE_TOO_BIG && f.calls == 2);
	}

	/* blob_get: only inside a TOPIC handler, and the reply is version, length and the blob. */
	{
		struct fake_blob f = {0};
		rr_hooks_call_t call = {.blob_get = fake_blob_get, .ctx = &f};

		CHECK(call_int(&dl, "rr_test_ext_blob_get_outside") == RR_EXT_PROPOSE_INVALID);
		CHECK(rr_hooks_command_call("test_cmds", "get", "orders", "alice", NULL, 0, reply,
		                            sizeof(reply), &res) == RR_OK);
		CHECK(res.code == -RR_EXT_PROPOSE_INVALID && f.calls == 0);
		CHECK(rr_hooks_command_run("test_cmds", "get", "orders", "alice", NULL, 0, reply,
		                           sizeof(reply), &call, &res) == RR_OK);
		CHECK(res.code == 0 && res.reply_len == 16 && reply[0] == 9 && reply[4] == 12 &&
		      memcmp(reply + 8, "01234567", 8) == 0 && f.calls == 1);
		CHECK(strcmp(f.ext, "test_cmds") == 0 && strcmp(f.topic, "orders") == 0);
		f.rc = RR_EXT_PROPOSE_NOT_ENABLED;
		CHECK(rr_hooks_command_run("test_cmds", "get", "orders", "alice", NULL, 0, reply,
		                           sizeof(reply), &call, &res) == RR_OK);
		CHECK(res.code == -RR_EXT_PROPOSE_NOT_ENABLED && f.calls == 2);
		f.rc = 0;
		CHECK(rr_hooks_command_run("test_cmds", "getg", "", "alice", NULL, 0, reply, sizeof(reply),
		                           &call, &res) == RR_OK);
		CHECK(res.code == -RR_EXT_PROPOSE_INVALID && f.calls == 2);
	}

	rr_ext_unload(m);
	CHECK(rr_hooks_command_find("test_cmds", "echo", &info) == RR_ERR_NOT_FOUND);
	rr_dl_close(&dl);
	return 0;
}

static int test_scope(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t specs[2] = {{EXT_SCOPED}, {EXT_LATE_A}};
	rr_ext_roll_event_t ro = {0};
	rr_ext_apply_event_t ap = {0};
	rr_dl_t scoped;
	rr_dl_t node;

	CHECK(rr_dl_open(EXT_SCOPED, &scoped) == RR_OK);
	CHECK(rr_dl_open(EXT_LATE_A, &node) == RR_OK);
	CHECK(rr_ext_load(specs, 2, NULL, &m) == RR_OK && m != NULL);
	CHECK(rr_hooks_has_scoped());
	CHECK(rr_hooks_ext_bit("test_scoped") == 1u && rr_hooks_ext_bit("test_late_a") == 2u);
	CHECK(rr_hooks_ext_bit("nobody") == 0);

	/* No bit: the scoped extension skips the topic hook, the node extension runs it. */
	rr_hooks_after_roll(&ro, 0, 0);
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 26) == 0);
	CHECK(call_int1(&node, "rr_test_ext_hook_count", 26) == 1);

	/* Its bit, or no filter: both run it. */
	rr_hooks_after_roll(&ro, 0, rr_hooks_ext_bit("test_scoped"));
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 26) == 1);
	rr_hooks_after_roll(&ro, 0, RR_EXT_MASK_ALL);
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 26) == 2);

	/* The other extension's bit does not help it. */
	rr_hooks_after_roll(&ro, 0, rr_hooks_ext_bit("test_late_a"));
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 26) == 2);

	/* A hook with no topic always runs. */
	rr_hooks_after_apply(&ap, 0);
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 19) == 1);

	rr_ext_unload(m);
	CHECK(!rr_hooks_has_scoped() && rr_hooks_ext_bit("test_scoped") == 0);
	rr_dl_close(&scoped);
	rr_dl_close(&node);
	return 0;
}

typedef int (*group_fn)(int, int, size_t);

static int group_call(const rr_dl_t *dl, int op, int g, size_t n)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, "rr_test_group", &fn) != RR_OK) {
		return -1000;
	}

	return ((group_fn) fn)(op, g, n);
}

static int g_leak_lines;

static void count_leak_line(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	(void) ctx;
	(void) level;
	(void) len;

	g_leak_lines += strstr(line, "allocation groups undestroyed") != NULL ? 1 : 0;
}

/* The pool is 1 MB: 16 chunks of 64 KB. Groups bump, destroy gives chunks back. */
static int test_groups(void)
{
	const size_t big = 600u * 1024u; /* a run of 10 chunks */
	rr_ext_manager_t *m = NULL;
	rr_dl_t dl;

	rr_ext_settings_t pool = {NULL, NULL, 0, 1024u * 1024u, NULL};

	CHECK(rr_dl_open(EXT_GROUPS, &dl) == RR_OK);
	CHECK(load_with(EXT_GROUPS, &pool, &m) == RR_OK && m != NULL);
	CHECK(group_call(&dl, 0, 0, 0) == 1 && group_call(&dl, 0, 1, 0) == 1);

	/* Small allocations are aligned, filled, and do not overlap. A zalloc is clear. */
	CHECK(group_call(&dl, 1, 0, 1) == 2 && group_call(&dl, 1, 0, 1) == 2);
	CHECK(group_call(&dl, 1, 0, 17) == 2 && group_call(&dl, 2, 0, 100) == 2);
	CHECK(group_call(&dl, 4, 0, 0) == 4);

	/* Many allocations spill over into more chunks. */
	for (int i = 0; i < 5; i++) {
		CHECK(group_call(&dl, 1, 0, 30000) == 2);
	}

	CHECK(group_call(&dl, 4, 0, 0) == 9);

	/* A size of 0, a size over the cap and a size that wraps are refused. */
	CHECK(group_call(&dl, 1, 0, 0) == 0);
	CHECK(group_call(&dl, 1, 0, 2u * 1024u * 1024u) == 0);
	CHECK(group_call(&dl, 1, 0, SIZE_MAX) == 0 && group_call(&dl, 1, 0, SIZE_MAX - 8u) == 0);

	/* Group 0 holds 3 chunks. A run of 10 more fits, a second one in group 1 does not. */
	CHECK(group_call(&dl, 1, 0, big) == 2);
	CHECK(group_call(&dl, 1, 1, big) == 0);
	CHECK(group_call(&dl, 1, 1, 100) == 2);
	CHECK(group_call(&dl, 4, 0, 0) == 11);

	/* Destroying group 0 gives its chunks back, so group 1 can take the run now. */
	CHECK(group_call(&dl, 3, 0, 0) == 0);
	CHECK(group_call(&dl, 4, 0, 0) == 1);
	CHECK(group_call(&dl, 1, 1, big) == 2);
	CHECK(group_call(&dl, 4, 0, 0) == 2);

	/* A pointer that is not a group is refused by all three calls, and a dead group too. */
	CHECK(group_call(&dl, 5, 0, 0) == 1);
	CHECK(group_call(&dl, 1, 0, 8) == 0);

	/* Group 1 stays alive: the unload reports it. */
	g_leak_lines = 0;
	rr_log_set_sink(count_leak_line, NULL);
	rr_ext_unload(m);
	rr_log_set_sink(rr_log_stderr_sink, NULL);
	CHECK(g_leak_lines == 1);
	rr_dl_close(&dl);
	return 0;
}

static unsigned g_debug_plus;
static unsigned g_denied_warns;
static unsigned g_high_warns;
static unsigned g_trace_calls;

static void count_memory_lines(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	(void) ctx;

	g_debug_plus += level == RR_LOG_DEBUG && contains(line, len, "test_groups memory +") ? 1 : 0;
	g_trace_calls += level == RR_LOG_TRACE && contains(line, len, "test_groups group_") ? 1 : 0;
	g_denied_warns += level == RR_LOG_WARN && contains(line, len, "memory request of") ? 1 : 0;
	g_high_warns += level == RR_LOG_WARN && contains(line, len, "the extension pool is") &&
	                        contains(line, len, "test_groups")
	                    ? 1
						: 0;
}

static uint64_t ext_used(void)
{
	rr_mem_stats_t e;

	rr_mem_get_stats(RR_MEM_EXT, &e);
	return e.used_bytes;
}

/* The pool limit is the tag limit. A commit is charged, a refusal changes nothing. */
static int test_ext_memory(void)
{
	const size_t chunk = 64u * 1024u;
	rr_ext_settings_t pool = {NULL, NULL, 0, 1024u * 1024u, NULL};
	rr_ext_mem_stats_t x;
	rr_ext_manager_t *m = NULL;
	rr_dl_t dl;

	CHECK(rr_dl_open(EXT_GROUPS, &dl) == RR_OK);
	CHECK(load_with(EXT_GROUPS, &pool, &m) == RR_OK && m != NULL);
	/* The init of the module did one alloc and one release. */
	CHECK(rr_ext_mem_stats(m, 0, &x) && x.used_bytes == 0 && x.alloc_calls == 1);
	CHECK(!rr_ext_mem_stats(m, 1, &x) && !rr_ext_mem_stats(NULL, 0, &x));

	/* The region is made at the first group_create: one chunk is charged. */
	uint64_t before = ext_used();

	CHECK(group_call(&dl, 0, 0, 0) == 1);
	CHECK(rr_ext_mem_stats(m, 0, &x) && x.used_bytes == chunk);
	CHECK(ext_used() >= before + chunk);

	uint64_t base = ext_used();

	/* Room for two more chunks. A group_alloc inside the chunk is counted, not charged. */
	rr_mem_set_tag_limit(RR_MEM_EXT, base + 2u * chunk);
	CHECK(group_call(&dl, 1, 0, 100) == 2);
	CHECK(rr_ext_mem_stats(m, 0, &x) && x.used_bytes == chunk && x.alloc_calls == 2);

	rr_log_set_level(RR_LOG_TRACE);
	rr_clock_sleep_ms(1100);
	g_debug_plus = g_denied_warns = g_high_warns = g_trace_calls = 0;
	rr_log_set_sink(count_memory_lines, NULL);

	/* 100 KB takes a run of 2 chunks, which fills the pool. The next one is refused. */
	CHECK(group_call(&dl, 1, 0, 100u * 1024u) == 2);
	CHECK(ext_used() == base + 2u * chunk);
	CHECK(group_call(&dl, 1, 0, 100u * 1024u) == 0);
	CHECK(group_call(&dl, 1, 0, 100u * 1024u) == 0);
	CHECK(ext_used() == base + 2u * chunk);
	CHECK(rr_ext_mem_stats(m, 0, &x) && x.used_bytes == 3u * chunk && x.peak_bytes == 3u * chunk);
	CHECK(x.denied_calls == 2 && x.alloc_calls == 3);

	rr_log_set_sink(rr_log_stderr_sink, NULL);
	rr_log_set_level(RR_LOG_INFO);
	CHECK(g_debug_plus == 1);
	CHECK(g_trace_calls >= 1);
	CHECK(g_denied_warns == 1 && g_high_warns == 1);

	/* A destroyed group gives its charge back. */
	CHECK(group_call(&dl, 3, 0, 0) == 0);
	CHECK(ext_used() == base - chunk);
	CHECK(rr_ext_mem_stats(m, 0, &x) && x.used_bytes == 0 && x.peak_bytes == 3u * chunk);

	/* The host alloc and release count size plus header, and obey the same limit. */
	rr_mem_set_tag_limit(RR_MEM_EXT, 0);
	uint64_t held = ext_used();

	CHECK(group_call(&dl, 6, 0, 1000) == 1);
	CHECK(rr_ext_mem_stats(m, 0, &x) && x.used_bytes == 1000u + RR_MEM_HEADER_BYTES);
	CHECK(ext_used() == held + 1000u + RR_MEM_HEADER_BYTES);
	CHECK(group_call(&dl, 7, 0, 0) == 0);
	CHECK(rr_ext_mem_stats(m, 0, &x) && x.used_bytes == 0 && x.denied_calls == 2);
	rr_mem_set_tag_limit(RR_MEM_EXT, held + 100u);
	CHECK(group_call(&dl, 6, 0, 1000) == 0);
	CHECK(rr_ext_mem_stats(m, 0, &x) && x.used_bytes == 0 && x.denied_calls == 3);
	rr_mem_set_tag_limit(RR_MEM_EXT, 0);

	rr_ext_unload(m);
	rr_dl_close(&dl);

	/* No pool in the settings gives 64 MB: a 2 MB allocation fits. */
	CHECK(rr_dl_open(EXT_GROUPS, &dl) == RR_OK);
	CHECK(load_path(EXT_GROUPS, &m) == RR_OK && m != NULL);
	CHECK(group_call(&dl, 0, 0, 0) == 1 && group_call(&dl, 1, 0, 2u * 1024u * 1024u) == 2);
	CHECK(group_call(&dl, 3, 0, 0) == 0);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	return 0;
}

typedef int (*thr_fn)(int, int);

static int thr_call(const rr_dl_t *dl, int op, int a)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, "rr_test_thr", &fn) != RR_OK) {
		return -1000;
	}

	return ((thr_fn) fn)(op, a);
}

static unsigned g_left_threads;
static unsigned g_left_mutexes;
static unsigned g_left_conds;

static void count_left(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	(void) ctx;

	g_left_threads += level == RR_LOG_WARN && contains(line, len, "left 1 threads running") ? 1 : 0;
	g_left_mutexes += level == RR_LOG_WARN && contains(line, len, "left 1 mutexes") ? 1 : 0;
	g_left_conds +=
	    level == RR_LOG_WARN && contains(line, len, "left 1 condition variables") ? 1 : 0;
}

/* The host owns the handles: a limit of 16 threads, a join for each, and a clean-up at unload. */
static int test_threads(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_mem_stats_t x;
	rr_dl_t dl;

	CHECK(rr_dl_open(EXT_THREADS, &dl) == RR_OK);
	CHECK(load_path(EXT_THREADS, &m) == RR_OK && m != NULL);
	CHECK(thr_call(&dl, 0, 0) == 1);
	CHECK(thr_call(&dl, 4, 0) == 1);
	CHECK(thr_call(&dl, 5, 0) == 1);

	for (int i = 0; i < 16; i++) {
		CHECK(thr_call(&dl, 1, i) == 0);
	}

	CHECK(thr_call(&dl, 1, 16) == RR_EXT_THREAD_LIMIT);
	CHECK(thr_call(&dl, 2, 1) == 0);

	for (int i = 0; i < 16; i++) {
		CHECK(thr_call(&dl, 3, i) == 100 + i);
	}

	/* A joined handle is gone, and its place is free again. */
	CHECK(thr_call(&dl, 5, 3) == 1);
	CHECK(thr_call(&dl, 1, 0) == 0 && thr_call(&dl, 3, 0) == 100);

	CHECK(thr_call(&dl, 6, 0) == 0);
	CHECK(rr_ext_mem_stats(m, 0, &x) && x.used_bytes == 0);
	g_left_threads = g_left_mutexes = g_left_conds = 0;
	rr_log_set_sink(count_left, NULL);
	rr_ext_unload(m);
	rr_log_set_sink(rr_log_stderr_sink, NULL);
	CHECK(g_left_threads == 0 && g_left_mutexes == 0 && g_left_conds == 0);
	rr_dl_close(&dl);

	/* A live thread, a mutex and a condition at unload: the host joins and frees them. */
	m = NULL;
	CHECK(rr_dl_open(EXT_THREADS, &dl) == RR_OK);
	CHECK(load_path(EXT_THREADS, &m) == RR_OK && m != NULL);
	CHECK(thr_call(&dl, 0, 0) == 1 && thr_call(&dl, 2, 0) == 0);
	CHECK(thr_call(&dl, 1, 1) == 0);
	g_left_threads = g_left_mutexes = g_left_conds = 0;
	rr_log_set_sink(count_left, NULL);
	rr_ext_unload(m);
	rr_log_set_sink(rr_log_stderr_sink, NULL);
	CHECK(g_left_threads == 1 && g_left_mutexes == 1 && g_left_conds == 1);
	rr_dl_close(&dl);
	return 0;
}

typedef int (*cell_fn)(int, int, int);

static int cell_call(const rr_dl_t *dl, int op, int a, int b)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, "rr_test_cell", &fn) != RR_OK) {
		return -1000;
	}

	return ((cell_fn) fn)(op, a, b);
}

static unsigned g_left_cells;
static unsigned g_left_versions;

static void count_cells(void *ctx, rr_log_level_t level, const char *line, size_t len)
{
	(void) ctx;

	g_left_cells += level == RR_LOG_WARN && contains(line, len, "left 1 cells") ? 1 : 0;
	g_left_versions +=
	    level == RR_LOG_WARN && contains(line, len, "left 1 versions pinned") ? 1 : 0;
}

#define CHUNK (64u * 1024u)

/* A published version never changes. An old version is freed with its last pin. */
static int test_cells(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_mem_stats_t x;
	rr_ext_mem_stats_t y;
	rr_dl_t dl;

	CHECK(rr_dl_open(EXT_CELLS, &dl) == RR_OK);
	CHECK(load_path(EXT_CELLS, &m) == RR_OK && m != NULL);
	CHECK(cell_call(&dl, 0, 0, 0) == 1);
	CHECK(cell_call(&dl, 2, 0, 0) == -1);
	CHECK(cell_call(&dl, 6, 0, 0) == 1);
	CHECK(rr_ext_mem_stats(m, 0, &x));
	CHECK(cell_call(&dl, 1, 0, 11) == 0);
	CHECK(cell_call(&dl, 2, 0, 0) == 11);

	/* The pinned version stays whole after a newer one is published. */
	CHECK(cell_call(&dl, 1, 0, 22) == 0);
	CHECK(rr_ext_mem_stats(m, 0, &y) && y.used_bytes >= x.used_bytes + 2u * CHUNK);
	CHECK(cell_call(&dl, 3, 0, 0) == 11);
	CHECK(cell_call(&dl, 2, 0, 1) == 22);
	CHECK(cell_call(&dl, 4, 1, 0) == 0);

	/* The last pin frees the old version, and its group goes back to the pool. */
	CHECK(cell_call(&dl, 4, 0, 0) == 0);
	CHECK(rr_ext_mem_stats(m, 0, &y) && y.used_bytes < x.used_bytes + 2u * CHUNK);
	CHECK(y.used_bytes >= x.used_bytes + CHUNK);

	/* A destroyed cell frees its current version. */
	CHECK(cell_call(&dl, 5, 0, 0) == 0);
	CHECK(rr_ext_mem_stats(m, 0, &y) && y.used_bytes <= x.used_bytes);

	/* Readers pin and check every byte while the writer publishes new versions. */
	CHECK(cell_call(&dl, 0, 0, 0) == 1 && cell_call(&dl, 1, 0, 1) == 0);
	CHECK(cell_call(&dl, 7, 0, 0) == 0 && cell_call(&dl, 7, 1, 0) == 0);

	uint64_t start = 0;
	uint64_t now = 0;

	CHECK(rr_clock_monotonic_us(&start) == RR_OK);

	/* A busy runner may not have run a reader yet: keep publishing until one has read. */
	for (int i = 2; i < 300 || cell_call(&dl, 9, 0, 0) == 0; i++) {
		CHECK(cell_call(&dl, 1, 0, i % 250 + 1) == 0);
		CHECK(rr_clock_monotonic_us(&now) == RR_OK && now - start < rrt_ms(10000) * 1000u);
	}

	CHECK(cell_call(&dl, 8, 0, 0) == (1 << 16));
	rr_ext_unload(m);
	rr_dl_close(&dl);

	/* A cell and a pinned version at unload: the host frees both and logs a WARN. */
	m = NULL;
	CHECK(rr_dl_open(EXT_CELLS, &dl) == RR_OK);
	CHECK(load_path(EXT_CELLS, &m) == RR_OK && m != NULL);
	CHECK(cell_call(&dl, 0, 0, 0) == 1 && cell_call(&dl, 1, 0, 5) == 0);
	CHECK(cell_call(&dl, 2, 0, 0) == 5);
	g_left_cells = g_left_versions = 0;
	rr_log_set_sink(count_cells, NULL);
	rr_ext_unload(m);
	rr_log_set_sink(rr_log_stderr_sink, NULL);
	CHECK(g_left_cells == 1 && g_left_versions == 1);
	rr_dl_close(&dl);
	return 0;
}

static int test_topic_ext_changed(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t specs[2] = {{EXT_SCOPED}, {EXT_LATE_A}};
	static const uint8_t blob[3] = {'a', 'b', 'c'};
	rr_ext_topic_change_event_t ev = {0};
	rr_dl_t scoped;
	rr_dl_t node;

	CHECK(rr_dl_open(EXT_SCOPED, &scoped) == RR_OK);
	CHECK(rr_dl_open(EXT_LATE_A, &node) == RR_OK);
	CHECK(rr_ext_load(specs, 2, NULL, &m) == RR_OK && m != NULL);

	/* Enable with a blob: only the named extension is told, though its topic mask is empty. */
	ev.topic_id = 7;
	ev.old_version = 1;
	ev.new_version = 2;
	ev.now_enabled = 1;
	ev.blob_changed = 1;
	ev.blob_bytes = 3;
	ev.blob = blob;
	ev.topic = "orders";
	ev.ext = "test_scoped";
	rr_hooks_on_topic_ext_changed(&ev);
	CHECK(ev.size == sizeof(ev) && ev.start_us != 0);
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 34) == 1);
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 35) == 14);
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 36) == 3);
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 37) == 102);
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 38) == 7);
	CHECK(call_int1(&node, "rr_test_ext_hook_count", 34) == 0);

	/* Disable: the extension is told that it left. */
	ev.old_version = 2;
	ev.new_version = 3;
	ev.was_enabled = 1;
	ev.now_enabled = 0;
	ev.blob_changed = 0;
	ev.blob_bytes = 0;
	ev.blob = NULL;
	rr_hooks_on_topic_ext_changed(&ev);
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 34) == 2);
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 35) == 1);
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 37) == 203);

	/* A name that is not loaded reaches nobody. */
	ev.ext = "nobody";
	rr_hooks_on_topic_ext_changed(&ev);
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 34) == 2);
	CHECK(call_int1(&node, "rr_test_ext_hook_count", 34) == 0);

	rr_ext_unload(m);
	ev.ext = "test_scoped";
	rr_hooks_on_topic_ext_changed(&ev);
	CHECK(call_int1(&scoped, "rr_test_ext_hook_count", 34) == 2);
	rr_dl_close(&scoped);
	rr_dl_close(&node);
	return 0;
}

static int test_validate(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t specs[2] = {{EXT_VALIDATE}, {EXT_VALIDATE_B}};
	rr_ext_validate_event_t ev = {.size = sizeof(ev), .topic = "orders", .principal = "p"};
	rr_ext_verdict_t v;
	uint32_t a = 0;
	uint32_t b = 0;
	uint32_t both = 0;

	CHECK(rr_ext_load(specs, 2, NULL, &m) == RR_OK && m != NULL);
	a = rr_hooks_ext_bit("test_valid");
	b = rr_hooks_ext_bit("test_valid_b");
	both = a | b;
	CHECK(a == 1u && b == 2u);

	/* An accepted message: no tag, then the tag of the extension that set one. */
	ev.value = (const uint8_t *) "ok";
	ev.value_bytes = 2;
	CHECK(rr_hooks_validate_publish(&ev, both, &v) == RR_EXT_CONTINUE && v.payload_tag == 0);
	ev.value = (const uint8_t *) "tag7";
	ev.value_bytes = 4;
	CHECK(rr_hooks_validate_publish(&ev, both, &v) == RR_EXT_CONTINUE && v.payload_tag == 7);
	ev.value = (const uint8_t *) "tag9";
	CHECK(rr_hooks_validate_publish(&ev, both, &v) == RR_EXT_CONTINUE && v.payload_tag == 9);

	/* The first reject wins: its code, name and a text with the line break blanked. */
	ev.value = (const uint8_t *) "bad";
	ev.value_bytes = 3;
	CHECK(rr_hooks_validate_publish(&ev, both, &v) == RR_EXT_REJECT);
	CHECK(v.code == 5 && strcmp(v.ext, "test_valid") == 0 && strcmp(v.text, "no way orders") == 0);

	/* A reject with code 0 becomes code 1, and the tag of an earlier extension is dropped. */
	ev.value = (const uint8_t *) "both";
	ev.value_bytes = 4;
	CHECK(rr_hooks_validate_publish(&ev, both, &v) == RR_EXT_REJECT);
	CHECK(v.code == 1 && v.payload_tag == 0 && strcmp(v.ext, "test_valid_b") == 0);
	CHECK(strcmp(v.text, "late") == 0);

	/* A text with no end mark is cut to 255 bytes. */
	ev.value = (const uint8_t *) "full";
	CHECK(rr_hooks_validate_publish(&ev, both, &v) == RR_EXT_REJECT);
	CHECK(v.code == 2 && strlen(v.text) == sizeof(v.text) - 1u);

	/* The scoped extension runs only for a topic that enabled it. */
	ev.value = (const uint8_t *) "bad";
	ev.value_bytes = 3;
	CHECK(rr_hooks_validate_publish(&ev, b, &v) == RR_EXT_CONTINUE && v.code == 0);
	CHECK(rr_hooks_validate_publish(&ev, RR_EXT_MASK_ALL, &v) == RR_EXT_REJECT && v.code == 5);

	/* An empty key is NULL with a length of 0. */
	ev.key = NULL;
	ev.key_bytes = 0;
	ev.value = (const uint8_t *) "none";
	ev.value_bytes = 4;
	CHECK(rr_hooks_validate_publish(&ev, both, &v) == RR_EXT_CONTINUE);

	rr_ext_unload(m);
	CHECK(rr_hooks_validate_publish(&ev, both, &v) == RR_EXT_CONTINUE && v.payload_tag == 0);
	return 0;
}

/* The load check runs after the batch: a missing dependency refuses the load, with no manager. */
static int test_load_check(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t both[2] = {{EXT_CHECK}, {EXT_GOOD}};
	rr_ext_spec_t alone = {EXT_CHECK};
	rr_ext_spec_t late_a = {EXT_LATE_A};
	rr_ext_spec_t check = {EXT_CHECK};
	rr_ext_accept_event_t ev;
	rr_dl_t dcheck;

	memset(&ev, 0, sizeof(ev));
	CHECK(rr_dl_open(EXT_CHECK, &dcheck) == RR_OK);

	CHECK(rr_ext_load(&alone, 1, NULL, &m) == RR_ERR_INVALID && m == NULL && !rr_hooks_active());
	CHECK(call_int1(&dcheck, "rr_test_ext_check_calls", 0) == 1);

	/* The order of the specs does not matter: the check runs after every init. */
	CHECK(rr_ext_load(both, 2, NULL, &m) == RR_OK && m != NULL && rr_ext_count(m) == 2);
	CHECK(call_int1(&dcheck, "rr_test_ext_check_calls", 0) == 2);

	/* A late add is checked too, and it passes when its dependency is loaded. */
	rr_ext_unload(m);
	m = NULL;
	CHECK(rr_ext_load(&(rr_ext_spec_t) {EXT_GOOD}, 1, NULL, &m) == RR_OK);
	CHECK(rr_ext_add(&m, &check, NULL) == RR_OK && rr_ext_count(m) == 2);
	CHECK(call_int1(&dcheck, "rr_test_ext_check_calls", 0) == 3);
	rr_ext_unload(m);

	/* A refused add leaves the manager as it was, and its hooks keep running. */
	m = NULL;
	CHECK(rr_ext_add(&m, &late_a, NULL) == RR_OK && rr_ext_count(m) == 1);
	CHECK(rr_ext_add(&m, &check, NULL) == RR_ERR_INVALID && rr_ext_count(m) == 1);
	CHECK(rr_ext_path(m, 1) == NULL && rr_hooks_before_accept(&ev) == RR_EXT_CONTINUE);
	CHECK(call_int1(&dcheck, "rr_test_ext_check_calls", 0) == 4);
	rr_ext_unload(m);
	rr_dl_close(&dcheck);
	return 0;
}

int main(void)
{
	if (test_good() != 0 || test_sink_that_logs() != 0 || test_unload_while_logging() != 0 ||
	    test_refusals() != 0 || test_file_mode() != 0 || test_hooks() != 0 ||
	    test_hook_chain() != 0 || test_name_repeated() != 0 || test_log_macros() != 0 ||
	    test_setting_check() != 0 || test_settings_values() != 0 || test_settings_refused() != 0 ||
	    test_settings_required() != 0 || test_event_role() != 0 || test_add_late() != 0 ||
	    test_add_during_dispatch() != 0 || test_scope() != 0 || test_local_files() != 0 ||
	    test_sealed_files() != 0 || test_commands() != 0 || test_validate() != 0 ||
	    test_topic_ext_changed() != 0 || test_groups() != 0 || test_ext_memory() != 0 ||
	    test_threads() != 0 || test_cells() != 0 || test_load_check() != 0) {
		return 1;
	}

	puts("ext: ok");
	return 0;
}
