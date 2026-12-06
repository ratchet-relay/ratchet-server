#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/platform/socket.h"
#include "testpki.h"

#define DAY_SECONDS (24 * 60 * 60)

static long next_serial = 1;

static EVP_PKEY *new_key(void)
{
	return EVP_PKEY_Q_keygen(NULL, NULL, "EC", "P-256");
}

static int fill_common(X509 *x, EVP_PKEY *pub, const char *cn)
{
	X509_NAME *name = X509_NAME_new();
	int ok = name != NULL &&
	         X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *) cn, -1,
	                                    -1, 0) == 1 &&
	         X509_set_subject_name(x, name) == 1;

	X509_NAME_free(name);

	return ok && X509_set_version(x, X509_VERSION_3) == 1 &&
	       ASN1_INTEGER_set(X509_get_serialNumber(x), next_serial++) == 1 &&
	       X509_gmtime_adj(X509_getm_notBefore(x), -60) != NULL &&
	       X509_gmtime_adj(X509_getm_notAfter(x), DAY_SECONDS) != NULL &&
	       X509_set_pubkey(x, pub) == 1;
}

int rrt_ca_create(rrt_ca_t *ca, const char *common_name)
{
	BASIC_CONSTRAINTS *bc = BASIC_CONSTRAINTS_new();
	int ok;

	memset(ca, 0, sizeof(*ca));
	ca->key = new_key();
	ca->cert = X509_new();

	if (bc == NULL || ca->key == NULL || ca->cert == NULL) {
		BASIC_CONSTRAINTS_free(bc);
		rrt_ca_free(ca);
		return 1;
	}

	bc->ca = 0xFF;
	ok = fill_common(ca->cert, ca->key, common_name) &&
	     X509_set_issuer_name(ca->cert, X509_get_subject_name(ca->cert)) == 1 &&
	     X509_add1_ext_i2d(ca->cert, NID_basic_constraints, bc, 1, 0) == 1 &&
	     X509_sign(ca->cert, ca->key, EVP_sha256()) > 0;
	BASIC_CONSTRAINTS_free(bc);

	if (!ok) {
		rrt_ca_free(ca);
		return 1;
	}

	return 0;
}

void rrt_ca_free(rrt_ca_t *ca)
{
	X509_free(ca->cert);
	EVP_PKEY_free(ca->key);
	ca->cert = NULL;
	ca->key = NULL;
}

static int write_cert(const X509 *x, const char *path)
{
	BIO *b = BIO_new_file(path, "w");
	int ok = b != NULL && PEM_write_bio_X509(b, x) == 1;

	BIO_free(b);
	return ok ? 0 : 1;
}

int rrt_ca_write(const rrt_ca_t *ca, const char *cert_path)
{
	return write_cert(ca->cert, cert_path);
}

static int add_conf_ext(X509 *x, X509 *issuer, int nid, const char *value)
{
	X509V3_CTX ctx;

	X509V3_set_ctx_nodb(&ctx);
	X509V3_set_ctx(&ctx, issuer, x, NULL, NULL, 0);

	X509_EXTENSION *ext = X509V3_EXT_conf_nid(NULL, &ctx, nid, value);
	int ok = ext != NULL && X509_add_ext(x, ext, -1) == 1;

	X509_EXTENSION_free(ext);
	return ok;
}

int rrt_ca_create_sub(rrt_ca_t *sub, const rrt_ca_t *parent, const char *common_name, int pathlen,
                      const char *domain)
{
	char bc[64];
	char nc[160];

	memset(sub, 0, sizeof(*sub));
	sub->key = new_key();
	sub->cert = X509_new();

	if (pathlen < 0) {
		snprintf(bc, sizeof(bc), "critical,CA:TRUE");
	} else {
		snprintf(bc, sizeof(bc), "critical,CA:TRUE,pathlen:%d", pathlen);
	}

	int ok = sub->key != NULL && sub->cert != NULL &&
	         fill_common(sub->cert, sub->key, common_name) &&
	         X509_set_issuer_name(sub->cert, X509_get_subject_name(parent->cert)) == 1 &&
	         add_conf_ext(sub->cert, parent->cert, NID_basic_constraints, bc) &&
	         add_conf_ext(sub->cert, parent->cert, NID_key_usage, "critical,keyCertSign,cRLSign");

	if (ok && domain != NULL) {
		snprintf(nc, sizeof(nc), "critical,permitted;URI:%s", domain);
		ok = add_conf_ext(sub->cert, parent->cert, NID_name_constraints, nc);
	}

	if (!ok || X509_sign(sub->cert, parent->key, EVP_sha256()) <= 0) {
		rrt_ca_free(sub);
		return 1;
	}

	return 0;
}

int rrt_ca_append(const rrt_ca_t *ca, const char *cert_path)
{
	BIO *b = BIO_new_file(cert_path, "a");
	int ok = b != NULL && PEM_write_bio_X509(b, ca->cert) == 1;

	BIO_free(b);
	return ok ? 0 : 1;
}

static int add_uri_san(X509 *x, const char *uri)
{
	char value[256];
	X509V3_CTX ctx;

	snprintf(value, sizeof(value), "URI:%s", uri);
	X509V3_set_ctx_nodb(&ctx);
	X509V3_set_ctx(&ctx, NULL, x, NULL, NULL, 0);

	X509_EXTENSION *ext = X509V3_EXT_conf_nid(NULL, &ctx, NID_subject_alt_name, value);
	int ok = ext != NULL && X509_add_ext(x, ext, -1) == 1;

	X509_EXTENSION_free(ext);
	return ok;
}

int rrt_issue(const rrt_ca_t *ca, const char *uri, const char *cert_path, const char *key_path)
{
	EVP_PKEY *key = new_key();
	X509 *x = X509_new();
	int rc = 1;

	if (key != NULL && x != NULL && fill_common(x, key, "node") &&
	    X509_set_issuer_name(x, X509_get_subject_name(ca->cert)) == 1 && add_uri_san(x, uri) &&
	    X509_sign(x, ca->key, EVP_sha256()) > 0 && write_cert(x, cert_path) == 0) {
		BIO *b = BIO_new_file(key_path, "w");

		rc =
		    (b != NULL && PEM_write_bio_PrivateKey(b, key, NULL, NULL, 0, NULL, NULL) == 1) ? 0 : 1;
		BIO_free(b);
	}

	X509_free(x);
	EVP_PKEY_free(key);
	return rc;
}

void rrt_node_uri(char *out, size_t cap, const char *host, uint16_t port)
{
	bool v6 = strchr(host, ':') != NULL;

	snprintf(out, cap, "spiffe://rr.test/node/%s%s%s:%u", v6 ? "[" : "", host, v6 ? "]" : "",
	         (unsigned) port);
}

int rrt_issue_node(const rrt_ca_t *ca, const char *host, uint16_t port, const char *cert_path,
                   const char *key_path)
{
	char uri[160];

	rrt_node_uri(uri, sizeof(uri), host, port);
	return rrt_issue(ca, uri, cert_path, key_path);
}

uint16_t rrt_free_port(void)
{
	rr_socket_t s;
	uint16_t port = 0;

	rr_socket_init();

	if (rr_socket_listen("127.0.0.1", 0, &s) == RR_OK) {
		rr_socket_port(&s, &port);
		rr_socket_close(&s);
	}

	return port;
}

X509 *rrt_issue_x509(const rrt_ca_t *ca, const char *uri, long not_before_s, long not_after_s)
{
	EVP_PKEY *key = new_key();
	X509 *x = X509_new();
	bool ok = key != NULL && x != NULL && fill_common(x, key, "leaf") &&
	          X509_gmtime_adj(X509_getm_notBefore(x), not_before_s) != NULL &&
	          X509_gmtime_adj(X509_getm_notAfter(x), not_after_s) != NULL &&
	          X509_set_issuer_name(x, X509_get_subject_name(ca->cert)) == 1 &&
	          add_uri_san(x, uri) && X509_sign(x, ca->key, EVP_sha256()) > 0;

	EVP_PKEY_free(key);

	if (!ok) {
		X509_free(x);
		return NULL;
	}

	return x;
}
