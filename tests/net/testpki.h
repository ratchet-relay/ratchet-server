#ifndef RRT_TESTPKI_H
#define RRT_TESTPKI_H

#include <openssl/evp.h>
#include <openssl/x509.h>

/* A throwaway certificate authority for tests. Certificates last one day. */
typedef struct rrt_ca {
	EVP_PKEY *key;
	X509 *cert;
} rrt_ca_t;

/* Return 0 on success. */
int rrt_ca_create(rrt_ca_t *ca, const char *common_name);
void rrt_ca_free(rrt_ca_t *ca);
int rrt_ca_write(const rrt_ca_t *ca, const char *cert_path);

/* A leaf certificate and key, with one URI SAN, written as PEM files. */
int rrt_issue(const rrt_ca_t *ca, const char *uri, const char *cert_path, const char *key_path);

#endif
