#ifndef RRT_TESTPKI_H
#define RRT_TESTPKI_H

#include <openssl/evp.h>
#include <openssl/x509.h>
#include <stddef.h>
#include <stdint.h>

/* A throwaway certificate authority for tests. Certificates last one day. */
typedef struct rrt_ca {
	EVP_PKEY *key;
	X509 *cert;
} rrt_ca_t;

/* Return 0 on success. */
int rrt_ca_create(rrt_ca_t *ca, const char *common_name);
void rrt_ca_free(rrt_ca_t *ca);
int rrt_ca_write(const rrt_ca_t *ca, const char *cert_path);

/*
 * A CA signed by parent, for client certificates. pathlen < 0 sets no path length. domain, when not
 * NULL, limits it to URI names under that host.
 */
int rrt_ca_create_sub(rrt_ca_t *sub, const rrt_ca_t *parent, const char *common_name, int pathlen,
                      const char *domain);
/* Append the CA certificate to a PEM file: a leaf file then holds its chain. */
int rrt_ca_append(const rrt_ca_t *ca, const char *cert_path);

/* A leaf certificate and key, with one URI SAN, written as PEM files. */
int rrt_issue(const rrt_ca_t *ca, const char *uri, const char *cert_path, const char *key_path);

/*
 * A leaf certificate in memory with one URI SAN, valid from now + not_before_s to now +
 * not_after_s. NULL on a failure.
 */
X509 *rrt_issue_x509(const rrt_ca_t *ca, const char *uri, long not_before_s, long not_after_s);

/* A leaf certificate with the node address host:port: spiffe://rr.test/node/<host>:<port>. */
int rrt_issue_node(const rrt_ca_t *ca, const char *host, uint16_t port, const char *cert_path,
                   const char *key_path);

/* The URI of that node name, for tests that build a certificate by hand. */
void rrt_node_uri(char *out, size_t cap, const char *host, uint16_t port);

/* A TCP port on 127.0.0.1 that was free a moment ago, or 0. */
uint16_t rrt_free_port(void);

#endif
