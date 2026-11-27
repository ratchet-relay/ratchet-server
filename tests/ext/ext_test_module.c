/* One source, built several ways. The variant macros pick what the module gets wrong. */
#include <stdint.h>
#include <string.h>

#include "ext/rr_ext.h"

static int g_lines;
static int g_shutdown_called;
static char g_last[256];
static const rr_ext_host_t *g_host;

RR_EXT_EXPORT int rr_test_ext_lines(void);
RR_EXT_EXPORT int rr_test_ext_shutdown_called(void);
RR_EXT_EXPORT const char *rr_test_ext_last_line(void);
RR_EXT_EXPORT int rr_test_ext_late_register(void);

int rr_test_ext_lines(void)
{
	return g_lines;
}

int rr_test_ext_shutdown_called(void)
{
	return g_shutdown_called;
}

const char *rr_test_ext_last_line(void)
{
	return g_last;
}

static void sink(void *sink_ctx, int level, const char *line, size_t len)
{
	(void) sink_ctx;
	(void) level;

	g_lines++;
	size_t n = len < sizeof(g_last) - 1 ? len : sizeof(g_last) - 1;

	memcpy(g_last, line, n);
	g_last[n] = '\0';

#ifdef VARIANT_SINK_LOGS
	g_host->log(g_host->host_ctx, RR_EXT_LOG_WARN, "from inside the sink");
#endif
}

int rr_test_ext_late_register(void)
{
	return g_host->register_log_sink(g_host->host_ctx, sink, NULL);
}

#ifdef VARIANT_BAD_ABI
uint32_t rr_ext_abi_version(void)
{
	return RR_EXT_ABI_VERSION + 98u;
}
#else
uint32_t rr_ext_abi_version(void)
{
	return RR_EXT_ABI_VERSION;
}
#endif

#ifndef VARIANT_NO_INIT
int rr_ext_init(const rr_ext_host_t *host, void **ctx)
{
#ifdef VARIANT_INIT_FAILS
	(void) host;
	(void) ctx;
	return 3;
#else
	void *p = host->alloc(host->host_ctx, 16);

	if (p == NULL || host->size < sizeof(*host) || host->abi_version != RR_EXT_ABI_VERSION) {
		return 1;
	}

	host->release(host->host_ctx, p);
	g_host = host;
	*ctx = &g_lines;
	host->log(host->host_ctx, RR_EXT_LOG_INFO, "test extension started");
	return host->register_log_sink(host->host_ctx, sink, NULL);
#endif
}
#endif

void rr_ext_shutdown(void *ctx)
{
	(void) ctx;
	g_shutdown_called = 1;
}
