/* One source, built several ways. The variant macros pick what the module gets wrong. */
#include <stdint.h>
#include <string.h>

#include "abi/rr_ext.h"

static int g_lines;
static int g_shutdown_called;
static char g_last[256];
static const rr_ext_host_t *g_host;
static int g_before;
static int g_after;
static int g_disc;
static int g_last_result = -1;
static uint32_t g_last_connections;
static uint32_t g_last_established;
static int g_second_register = 1;
static int g_n[8]; /* publish before and after, commit before and after, txn begin and abort */
static int g_last_publish;
static int g_last_commit;
static int g_last_kind;
static int g_last_reason;
static int g_last_index;
static int g_last_timing;

RR_EXT_EXPORT int rr_test_ext_lines(void);
RR_EXT_EXPORT int rr_test_ext_shutdown_called(void);
RR_EXT_EXPORT const char *rr_test_ext_last_line(void);
RR_EXT_EXPORT int rr_test_ext_late_register(void);
RR_EXT_EXPORT int rr_test_ext_late_hooks(void);
RR_EXT_EXPORT int rr_test_ext_hook_count(int which);
RR_EXT_EXPORT int rr_test_ext_second_register(void);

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

static int before_accept(void *ext_ctx, rr_ext_accept_event_t *ev)
{
	(void) ext_ctx;

	g_before++;
	g_last_connections = ev->connections;
#ifdef VARIANT_REJECT
	return RR_EXT_REJECT;
#else
	return RR_EXT_CONTINUE;
#endif
}

static void after_accept(void *ext_ctx, const rr_ext_accept_event_t *ev, int result,
                         uint64_t end_us)
{
	(void) ext_ctx;

	g_after++;
	g_last_result = ev->start_us != 0 && end_us >= ev->start_us ? result : -2;
}

static void on_disconnect(void *ext_ctx, const rr_ext_disconnect_event_t *ev)
{
	(void) ext_ctx;

	g_disc++;
	g_last_established = ev->end_us >= ev->start_us ? ev->established : 99u;
}

static int before_publish(void *ext_ctx, rr_ext_publish_event_t *ev)
{
	(void) ext_ctx;

	g_n[0]++;
#ifdef VARIANT_VETO
	return strcmp(ev->topic, "vetoed") == 0 ? RR_EXT_REJECT : RR_EXT_CONTINUE;
#else
	(void) ev;
	return RR_EXT_CONTINUE;
#endif
}

static void after_publish(void *ext_ctx, const rr_ext_publish_event_t *ev, int result,
                          uint64_t end_us)
{
	(void) ext_ctx;

	g_n[1]++;
	g_last_publish = result;
	g_last_timing = ev->start_us != 0 && end_us >= ev->start_us ? 1 : 0;
}

static int before_commit(void *ext_ctx, rr_ext_commit_event_t *ev)
{
	(void) ext_ctx;

	g_n[2]++;
#ifdef VARIANT_VETO
	return ev->messages == 3 ? RR_EXT_REJECT : RR_EXT_CONTINUE;
#else
	(void) ev;
	return RR_EXT_CONTINUE;
#endif
}

static void after_commit(void *ext_ctx, const rr_ext_commit_event_t *ev, int result,
                         uint64_t end_us)
{
	(void) ext_ctx;

	g_n[3]++;
	g_last_commit = result;
	g_last_kind = (int) ev->kind;
	g_last_index = ev->log_index != 0 ? 1 : 0;
	g_last_timing = ev->start_us != 0 && end_us >= ev->start_us ? 1 : 0;
}

static void on_txn_begin(void *ext_ctx, const rr_ext_txn_event_t *ev)
{
	(void) ext_ctx;
	(void) ev;

	g_n[4]++;
}

static void on_txn_abort(void *ext_ctx, const rr_ext_txn_event_t *ev)
{
	(void) ext_ctx;

	g_n[5]++;
	g_last_reason = (int) ev->reason;
}

static const rr_ext_hooks_t g_hooks = {.size = sizeof(rr_ext_hooks_t),
                                       .before_accept = before_accept,
                                       .after_accept = after_accept,
                                       .on_disconnect = on_disconnect,
                                       .before_publish = before_publish,
                                       .after_publish = after_publish,
                                       .before_commit = before_commit,
                                       .after_commit = after_commit,
                                       .on_txn_begin = on_txn_begin,
                                       .on_txn_abort = on_txn_abort};

int rr_test_ext_late_hooks(void)
{
	return g_host->register_hooks(g_host->host_ctx, &g_hooks);
}

/*
 * 0 accept before, 1 accept after, 2 disconnect, 3 last accept result, 4 last connections, 5 last
 * established, 6 to 11 counts of publish before and after, commit before and after, txn begin and
 * abort, 12 last publish result, 13 last commit result, 14 last commit kind, 15 last abort reason,
 * 16 last commit index set, 17 last event timing sane
 */
int rr_test_ext_hook_count(int which)
{
	switch (which) {
	case 0:
		return g_before;
	case 1:
		return g_after;
	case 2:
		return g_disc;
	case 3:
		return g_last_result;
	case 4:
		return (int) g_last_connections;
	case 5:
		return (int) g_last_established;
	case 12:
		return g_last_publish;
	case 13:
		return g_last_commit;
	case 14:
		return g_last_kind;
	case 15:
		return g_last_reason;
	case 16:
		return g_last_index;
	case 17:
		return g_last_timing;
	default:
		return which >= 6 && which <= 11 ? g_n[which - 6] : -1;
	}
}

int rr_test_ext_second_register(void)
{
	return g_second_register;
}

#ifdef VARIANT_OTHER
const char *rr_ext_name(void)
{
	return "test_other";
}
#elif defined(VARIANT_BAD_NAME)
const char *rr_ext_name(void)
{
	return "Bad-Name";
}
#elif defined(VARIANT_REJECT)
const char *rr_ext_name(void)
{
	return "test_reject";
}
#elif defined(VARIANT_VETO)
const char *rr_ext_name(void)
{
	return "test_veto";
}
#elif !defined(VARIANT_NO_NAME)
const char *rr_ext_name(void)
{
	return "test_good";
}
#endif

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

	if (host->register_hooks(host->host_ctx, &g_hooks) != 0) {
		return 2;
	}

	g_second_register = host->register_hooks(host->host_ctx, &g_hooks);
	return host->register_log_sink(host->host_ctx, sink, NULL);
#endif
}
#endif

void rr_ext_shutdown(void *ctx)
{
	(void) ctx;
	g_shutdown_called = 1;
}
