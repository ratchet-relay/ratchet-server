#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "core/log.h"
#include "crypto/crypto.h"
#include "ext/ext.h"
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

	return st == RR_OK ? rr_ext_load(&spec, 1, out) : st;
}

static int call_int(const rr_dl_t *dl, const char *name)
{
	rr_dl_fn_t fn = NULL;

	if (rr_dl_sym(dl, name, &fn) != RR_OK) {
		return -1000;
	}

	return ((int_fn) fn)();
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
	CHECK(load_path("/nonexistent/rr/ext.so", &m) == RR_ERR_NOT_FOUND && m == NULL);

	spec.path = EXT_GOOD;
	CHECK(digest_of(EXT_GOOD, spec.sha256) == RR_OK);
	spec.sha256[5] ^= 1;
	CHECK(rr_ext_load(&spec, 1, &m) == RR_ERR_CORRUPT && m == NULL);

	CHECK(rr_ext_load(NULL, 0, &m) == RR_OK && m == NULL);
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

int main(void)
{
	if (test_good() != 0 || test_sink_that_logs() != 0 || test_refusals() != 0 ||
	    test_file_mode() != 0) {
		return 1;
	}

	puts("ext: ok");
	return 0;
}
