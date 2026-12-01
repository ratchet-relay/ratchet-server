#include <stdio.h>
#include <string.h>

#include "ratchet/net/node_address.h"
#include "ratchet/platform/dir.h"
#include "testpki.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define DIR_NAME "testdata"

static bool parse(const char *uri, char *host, uint16_t *port)
{
	return rr_net_node_uri_parse(uri, strlen(uri), host, port);
}

static int test_parse(void)
{
	char host[RR_NODE_ADDRESS_HOST_MAX + 1];
	uint16_t port = 0;

	CHECK(parse("spiffe://rr.test/node/db2.internal:7443", host, &port));
	CHECK(strcmp(host, "db2.internal") == 0 && port == 7443);

	CHECK(parse("spiffe://a/node/localhost:1", host, &port));
	CHECK(strcmp(host, "localhost") == 0 && port == 1);

	CHECK(parse("spiffe://a/node/127.0.0.1:65535", host, &port));
	CHECK(strcmp(host, "127.0.0.1") == 0 && port == 65535);

	CHECK(parse("spiffe://a/node/[::1]:9000", host, &port));
	CHECK(strcmp(host, "::1") == 0 && port == 9000);

	char longest[160];

	memset(host, 'x', sizeof(host));
	snprintf(longest, sizeof(longest), "spiffe://a/node/%.*s:80", (int) RR_NODE_ADDRESS_HOST_MAX,
	         "hhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhh");
	CHECK(parse(longest, host, &port) && strlen(host) == RR_NODE_ADDRESS_HOST_MAX);

	snprintf(longest, sizeof(longest), "spiffe://a/node/%.*s:80", (int) RR_NODE_ADDRESS_HOST_MAX + 1,
	         "hhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhh");
	CHECK(!parse(longest, host, &port));

	const char *bad[] = {"",
	                     "spiffe://",
	                     "spiffe://a",
	                     "spiffe://a/node/",
	                     "spiffe://a/node/h",
	                     "spiffe://a/node/h:",
	                     "spiffe://a/node/:80",
	                     "spiffe://a/node/h:0",
	                     "spiffe://a/node/h:00080",
	                     "spiffe://a/node/h:080",
	                     "spiffe://a/node/h:65536",
	                     "spiffe://a/node/h:8x",
	                     "spiffe://a/node/h:80:81",
	                     "spiffe://a/node/h:80/",
	                     "spiffe://a/node/h:80?x",
	                     "spiffe://a/node/h h:80",
	                     "spiffe://a/node/a:b:80",
	                     "spiffe://a/node/0.0.0.0:80",
	                     "spiffe://a/node/[::]:80",
	                     "spiffe://a/node/[]:80",
	                     "spiffe://a/node/[::1:80",
	                     "spiffe://a/node/[::1]80",
	                     "spiffe://a/node/[zz]:80",
	                     "spiffe://a/node/[h]:80",
	                     "spiffe:///node/h:80",
	                     "spiffe://a b/node/h:80",
	                     "spiffe://a/client/h:80",
	                     "spiffe://a/node:h:80",
	                     "spiffe://a/x/node/h:80",
	                     "https://a/node/h:80"};

	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		if (parse(bad[i], host, &port)) {
			fprintf(stderr, "FAIL accepted: %s\n", bad[i]);
			return 1;
		}
	}

	return 0;
}

static int test_cert(void)
{
	rrt_ca_t ca;
	char host[RR_NODE_ADDRESS_HOST_MAX + 1];
	uint16_t port = 0;

	rr_dir_create(DIR_NAME);
	CHECK(rrt_ca_create(&ca, "node-address-ca") == 0);

	CHECK(rrt_issue(&ca, "spiffe://rr.test/node/db2.internal:7443", DIR_NAME "/na-ok.crt",
	                DIR_NAME "/na-ok.key") == 0);
	CHECK(rr_net_cert_node_address(DIR_NAME "/na-ok.crt", host, &port) == RR_OK);
	CHECK(strcmp(host, "db2.internal") == 0 && port == 7443);

	CHECK(rrt_issue(&ca, "spiffe://rr.test/client/alice", DIR_NAME "/na-client.crt",
	                DIR_NAME "/na-client.key") == 0);
	CHECK(rr_net_cert_node_address(DIR_NAME "/na-client.crt", host, &port) == RR_ERR_NOT_FOUND);

	CHECK(rrt_issue(&ca, "spiffe://rr.test/node/a:1,URI:spiffe://rr.test/node/b:2",
	                DIR_NAME "/na-two.crt", DIR_NAME "/na-two.key") == 0);
	CHECK(rr_net_cert_node_address(DIR_NAME "/na-two.crt", host, &port) == RR_ERR_INVALID);

	CHECK(rrt_issue(&ca, "spiffe://rr.test/node/a:1,URI:spiffe://rr.test/client/bob",
	                DIR_NAME "/na-mixed.crt", DIR_NAME "/na-mixed.key") == 0);
	CHECK(rr_net_cert_node_address(DIR_NAME "/na-mixed.crt", host, &port) == RR_OK);
	CHECK(strcmp(host, "a") == 0 && port == 1);

	CHECK(rr_net_cert_node_address(DIR_NAME "/na-missing.crt", host, &port) == RR_ERR_IO);
	CHECK(rr_net_cert_node_address(DIR_NAME "/na-ok.key", host, &port) == RR_ERR_IO);

	rrt_ca_free(&ca);
	return 0;
}

int main(void)
{
	if (test_parse() != 0 || test_cert() != 0) {
		return 1;
	}

	printf("node_address: all tests passed\n");
	return 0;
}
