#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "abi/ext.h"
#include "abi/hooks.h"
#include "core/log.h"
#include "crypto/crypto.h"
#include "platform/dl.h"
#include "platform/file.h"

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

static rr_status_t digest_of(const char *path, uint8_t out[RR_SHA256_BYTES])
{
	rr_file_t f;
	rr_status_t st = rr_file_open(path, RR_FILE_READ, &f);

	if (st != RR_OK) {
		return st;
	}

	st = rr_crypto_sha256_file(&f, out);
	rr_file_close(&f);
	return st;
}

static rr_status_t load_path(const char *path, rr_ext_manager_t **out)
{
	rr_ext_spec_t spec;

	spec.path = path;

	rr_status_t st = digest_of(path, spec.sha256);

	return st == RR_OK ? rr_ext_load(&spec, 1, NULL, out) : st;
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

static int test_refusals(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec;

	CHECK(load_path(EXT_BAD_ABI, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(load_path(EXT_NO_INIT, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(load_path(EXT_INIT_FAILS, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(load_path(EXT_BAD_NAME, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(load_path(EXT_NO_NAME, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(load_path("/nonexistent/rr/ext.so", &m) == RR_ERR_NOT_FOUND && m == NULL);

	spec.path = EXT_GOOD;
	CHECK(digest_of(EXT_GOOD, spec.sha256) == RR_OK);
	spec.sha256[5] ^= 1;
	CHECK(rr_ext_load(&spec, 1, NULL, &m) == RR_ERR_CORRUPT && m == NULL);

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

static int test_file_mode(void)
{
	rr_ext_manager_t *m = NULL;
	const char *copy = "test_ext_copy.so";

	CHECK(copy_file(EXT_GOOD, copy, 0666) == 0);
	CHECK(load_path(copy, &m) == RR_ERR_DENIED && m == NULL);
	CHECK(chmod(copy, 0620) == 0);
	CHECK(load_path(copy, &m) == RR_ERR_DENIED && m == NULL);
	CHECK(chmod(copy, 0755) == 0);
	CHECK(load_path(copy, &m) == RR_OK && m != NULL);
	rr_ext_unload(m);
	rr_file_unlink(copy);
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
		rr_hooks_after_roll(&ro, 0);
		rr_hooks_after_detach(&de, 0);
		rr_hooks_after_detach(&de, 1);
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
	CHECK(digest_of(EXT_REJECT, specs[0].sha256) == RR_OK);
	CHECK(digest_of(EXT_GOOD, specs[1].sha256) == RR_OK);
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
	CHECK(digest_of(EXT_GOOD, specs[0].sha256) == RR_OK);
	CHECK(digest_of(copy, specs[1].sha256) == RR_OK);
	CHECK(rr_ext_load(specs, 2, NULL, &m) == RR_ERR_INVALID && m == NULL);
	CHECK(!rr_hooks_active());
	rr_file_unlink(copy);
	return 0;
}

static rr_status_t load_with(const char *path, const rr_ext_settings_t *st, rr_ext_manager_t **out)
{
	rr_ext_spec_t spec;

	spec.path = path;

	rr_status_t rc = digest_of(path, spec.sha256);

	return rc == RR_OK ? rr_ext_load(&spec, 1, st, out) : rc;
}

/* One section [ext.<name>] with the given items, loaded with base_dir /data. */
static rr_status_t load_items(const char *path, const char *name, const rr_ext_item_t *items,
                              size_t count, rr_ext_manager_t **out)
{
	rr_ext_section_t sec = {name, 1, items, count};
	rr_ext_settings_t st = {"/data", &sec, 1};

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

static const char *call_text(const rr_dl_t *dl, int idx)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, "rr_test_ext_text", &fn) != RR_OK) {
		return "";
	}

	return ((const char *(*) (int) ) fn)(idx);
}

static int test_settings_values(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_settings_t none = {"/data", NULL, 0};
	rr_dl_t dl;
	rr_ext_item_t items[] = {{"count", "7", 3},  {"cache", "2MB", 4}, {"every", "30s", 5},
	                         {"on", "true", 6},  {"mode", "full", 7}, {"file", "/abs/y.dat", 8},
	                         {"token", "abc", 9}};

	CHECK(rr_dl_open(EXT_SETTINGS, &dl) == RR_OK);

	/* No section: every setting takes its default, and a relative path starts at base_dir. */
	CHECK(load_with(EXT_SETTINGS, &none, &m) == RR_OK && m != NULL);
	CHECK(call_num(&dl, "rr_test_ext_num", 0) == 5 &&
	      call_num(&dl, "rr_test_ext_num", 1) == 1048576);
	CHECK(call_num(&dl, "rr_test_ext_num", 2) == 10000 && call_num(&dl, "rr_test_ext_num", 3) == 0);
	CHECK(call_num(&dl, "rr_test_ext_num", 4) == 1 && strcmp(call_text(&dl, 0), "fast") == 0);
	CHECK(strcmp(call_text(&dl, 1), "/data/stats/x.dat") == 0);
	CHECK(strcmp(call_text(&dl, 2), "default-token") == 0);
	CHECK(call_int(&dl, "rr_test_ext_wrong_type") == 3);
	CHECK(call_int(&dl, "rr_test_ext_late_setting") == -1);
	rr_ext_unload(m);

	/* Values from the file, with units. */
	CHECK(load_items(EXT_SETTINGS, "test_settings", items, 7, &m) == RR_OK && m != NULL);
	CHECK(call_num(&dl, "rr_test_ext_num", 0) == 7 &&
	      call_num(&dl, "rr_test_ext_num", 1) == 2097152);
	CHECK(call_num(&dl, "rr_test_ext_num", 2) == 30000 && call_num(&dl, "rr_test_ext_num", 3) == 1);
	CHECK(call_num(&dl, "rr_test_ext_num", 4) == 2 && strcmp(call_text(&dl, 0), "full") == 0);
	CHECK(strcmp(call_text(&dl, 1), "/abs/y.dat") == 0 && strcmp(call_text(&dl, 2), "abc") == 0);
	rr_ext_unload(m);
	rr_dl_close(&dl);
	return 0;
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
	rr_ext_settings_t no_base = {NULL, NULL, 0};
	rr_ext_settings_t stray = {"/data", &other, 1};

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
	rr_ext_settings_t none = {"/data", NULL, 0};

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

int main(void)
{
	if (test_good() != 0 || test_sink_that_logs() != 0 || test_refusals() != 0 ||
	    test_file_mode() != 0 || test_hooks() != 0 || test_hook_chain() != 0 ||
	    test_name_repeated() != 0 || test_settings_values() != 0 || test_settings_refused() != 0 ||
	    test_settings_required() != 0) {
		return 1;
	}

	puts("ext: ok");
	return 0;
}
