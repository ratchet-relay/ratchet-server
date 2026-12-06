#include <openssl/err.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>
#include <stdio.h>
#include <string.h>

#include "net_cert_internal.h"
#include "net_conn_internal.h"
#include "ratchet/core/log.h"

static X509_STORE *load_store(const char *ca)
{
	X509_STORE *store = X509_STORE_new();

	if (store != NULL && X509_STORE_load_file(store, ca) != 1) {
		X509_STORE_free(store);
		return NULL;
	}

	return store;
}

static void log_tls_failure(const char *cert, const char *key, const char *ca, const char *node_ca)
{
	char why[128];

	ERR_error_string_n(ERR_peek_last_error(), why, sizeof(why));
	RR_LOG_ERROR("cannot load the TLS files: %s (tls_cert = %s, tls_key = %s, tls_ca = %s, "
	             "peer_tls_ca = %s)",
	             why, cert, key, ca, node_ca);
	ERR_clear_error();
}

rr_status_t rr_net_tls_create(const char *cert, const char *key, const char *ca,
                              const char *node_ca, rr_net_tls_t *out)
{
	memset(out, 0, sizeof(*out));

	if (node_ca == NULL || node_ca[0] == '\0') {
		node_ca = ca;
	}

	SSL_CTX *ctx = SSL_CTX_new(TLS_method());

	if (ctx == NULL) {
		return RR_ERR_CRYPTO;
	}

	if (SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1 ||
	    SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION) != 1 ||
	    SSL_CTX_set_ciphersuites(ctx, "TLS_AES_256_GCM_SHA384") != 1 ||
	    SSL_CTX_set_num_tickets(ctx, 0) != 1) {
		SSL_CTX_free(ctx);
		return RR_ERR_CRYPTO;
	}

	SSL_CTX_set_mode(ctx, SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

	/*
	 * The handshake trusts both CAs, because the kind of peer is not known until its first frame.
	 * The check after that frame (rr_net_tls_check_chain) decides which CA may vouch for it.
	 */
	out->client_store = load_store(ca);
	out->node_store = strcmp(ca, node_ca) == 0 ? NULL : load_store(node_ca);

	if (SSL_CTX_use_certificate_chain_file(ctx, cert) != 1 ||
	    SSL_CTX_use_PrivateKey_file(ctx, key, SSL_FILETYPE_PEM) != 1 ||
	    SSL_CTX_check_private_key(ctx) != 1 || SSL_CTX_load_verify_locations(ctx, ca, NULL) != 1 ||
	    SSL_CTX_load_verify_locations(ctx, node_ca, NULL) != 1 || out->client_store == NULL ||
	    (out->node_store == NULL && strcmp(ca, node_ca) != 0)) {
		log_tls_failure(cert, key, ca, node_ca);
		SSL_CTX_free(ctx);
		X509_STORE_free(out->client_store);
		X509_STORE_free(out->node_store);
		memset(out, 0, sizeof(*out));
		return RR_ERR_CRYPTO;
	}

	SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
	SSL_CTX_set_verify_depth(ctx, RR_NET_VERIFY_DEPTH);

	out->ctx = ctx;
	out->separate_node_ca = out->node_store != NULL;
	return RR_OK;
}

void rr_net_tls_destroy(rr_net_tls_t *t)
{
	SSL_CTX_free(t->ctx);
	X509_STORE_free(t->client_store);
	X509_STORE_free(t->node_store);
	t->ctx = NULL;
	t->client_store = NULL;
	t->node_store = NULL;
}

rr_status_t rr_net_tls_check_chain(const rr_net_tls_t *t, const SSL *ssl, rr_net_ca_t ca,
                                   bool peer_is_server, struct rr_net_cert_seen *seen,
                                   const char *principal)
{
	X509_STORE *store =
	    ca == RR_NET_CA_NODE && t->node_store != NULL ? t->node_store : t->client_store;
	X509 *cert = SSL_get1_peer_certificate(ssl);
	X509_STORE_CTX *sc = X509_STORE_CTX_new();
	rr_status_t st = RR_ERR_DENIED;

	if (cert != NULL && sc != NULL &&
	    X509_STORE_CTX_init(sc, store, cert, SSL_get_peer_cert_chain(ssl)) == 1 &&
	    X509_STORE_CTX_set_default(sc, peer_is_server ? "ssl_server" : "ssl_client") == 1) {
		X509_STORE_CTX_set_depth(sc, RR_NET_VERIFY_DEPTH);
		st = X509_verify_cert(sc) == 1 ? RR_OK : RR_ERR_DENIED;
	}

	if (st == RR_OK && seen != NULL) {
		rr_net_cert_seen_chain(seen, X509_STORE_CTX_get0_chain(sc), principal);
	}

	ERR_clear_error();
	X509_STORE_CTX_free(sc);
	X509_free(cert);
	return st;
}
