#include "ratchet/net/node_address.h"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <string.h>

#include "net_conn_internal.h"
#include "ratchet/core/limits.h"
#include "ratchet/format/config_payload.h"

_Static_assert(RR_NODE_ADDRESS_HOST_MAX == RR_CONFIG_HOST_MAX, "one host limit for all layers");

static bool is_digit(char ch)
{
	return ch >= '0' && ch <= '9';
}

static bool is_alnum(char ch)
{
	return is_digit(ch) || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

static bool domain_ok(const char *s, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (!is_alnum(s[i]) && s[i] != '.' && s[i] != '-' && s[i] != '_') {
			return false;
		}
	}

	return len > 0;
}

static bool name_host_ok(const char *s, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (!is_alnum(s[i]) && s[i] != '.' && s[i] != '-' && s[i] != '_') {
			return false;
		}
	}

	return len > 0 && len <= RR_NODE_ADDRESS_HOST_MAX && !(len == 7 && memcmp(s, "0.0.0.0", 7) == 0);
}

static bool v6_host_ok(const char *s, size_t len)
{
	bool colon = false;

	for (size_t i = 0; i < len; i++) {
		bool hex = is_digit(s[i]) || (s[i] >= 'a' && s[i] <= 'f') || (s[i] >= 'A' && s[i] <= 'F');

		colon = colon || s[i] == ':';

		if (!hex && s[i] != ':' && s[i] != '.') {
			return false;
		}
	}

	return colon && len <= RR_NODE_ADDRESS_HOST_MAX && !(len == 2 && memcmp(s, "::", 2) == 0);
}

static bool port_ok(const char *s, size_t len, uint16_t *port)
{
	uint32_t v = 0;

	if (len == 0 || len > 5 || s[0] == '0') {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		if (!is_digit(s[i])) {
			return false;
		}

		v = v * 10u + (uint32_t) (s[i] - '0');
	}

	if (v > UINT16_MAX) {
		return false;
	}

	*port = (uint16_t) v;
	return true;
}

bool rr_net_node_uri_parse(const char *uri, size_t len, char *host, uint16_t *port)
{
	static const char scheme[] = "spiffe://";
	static const char marker[] = "/node/";
	const size_t scheme_len = sizeof(scheme) - 1u;
	const size_t marker_len = sizeof(marker) - 1u;

	if (len <= scheme_len || len > RR_SPIFFE_ID_MAX || memcmp(uri, scheme, scheme_len) != 0) {
		return false;
	}

	const char *rest = uri + scheme_len;
	size_t rest_len = len - scheme_len;
	const char *slash = memchr(rest, '/', rest_len);

	if (slash == NULL || !domain_ok(rest, (size_t) (slash - rest))) {
		return false;
	}

	size_t after = rest_len - (size_t) (slash - rest);

	if (after <= marker_len || memcmp(slash, marker, marker_len) != 0) {
		return false;
	}

	const char *addr = slash + marker_len;
	size_t addr_len = after - marker_len;
	const char *name = addr;
	size_t name_len;
	const char *colon;
	bool v6 = addr[0] == '[';

	if (v6) {
		const char *close = memchr(addr, ']', addr_len);

		if (close == NULL || close + 1 >= addr + addr_len || close[1] != ':') {
			return false;
		}

		name = addr + 1;
		name_len = (size_t) (close - name);
		colon = close + 1;
	} else {
		colon = memchr(addr, ':', addr_len);

		if (colon == NULL) {
			return false;
		}

		name_len = (size_t) (colon - addr);
	}

	uint16_t p = 0;

	if (!(v6 ? v6_host_ok(name, name_len) : name_host_ok(name, name_len)) ||
	    !port_ok(colon + 1, addr_len - (size_t) (colon + 1 - addr), &p)) {
		return false;
	}

	memcpy(host, name, name_len);
	host[name_len] = '\0';
	*port = p;
	return true;
}

bool rr_net_node_space(const char *uri, size_t len)
{
	static const char scheme[] = "spiffe://";
	static const char marker[] = "/node/";
	const size_t scheme_len = sizeof(scheme) - 1u;

	if (len <= scheme_len || memcmp(uri, scheme, scheme_len) != 0) {
		return false;
	}

	const char *slash = memchr(uri + scheme_len, '/', len - scheme_len);

	return slash != NULL && len - (size_t) (slash - uri) >= sizeof(marker) - 1u &&
	       memcmp(slash, marker, sizeof(marker) - 1u) == 0;
}

rr_status_t rr_net_x509_node_address(X509 *cert, char *host, uint16_t *port)
{
	GENERAL_NAMES *names = X509_get_ext_d2i(cert, NID_subject_alt_name, NULL, NULL);
	unsigned found = 0;

	for (int i = 0; names != NULL && i < sk_GENERAL_NAME_num(names); i++) {
		const GENERAL_NAME *g = sk_GENERAL_NAME_value(names, i);

		if (g->type != GEN_URI) {
			continue;
		}

		unsigned char *utf8 = NULL;
		int n = ASN1_STRING_to_UTF8(&utf8, g->d.uniformResourceIdentifier);
		char h[RR_NODE_ADDRESS_HOST_MAX + 1];
		uint16_t p = 0;

		if (n > 0 && rr_net_node_uri_parse((const char *) utf8, (size_t) n, h, &p)) {
			found++;
			memcpy(host, h, sizeof(h));
			*port = p;
		}

		OPENSSL_free(utf8);
	}

	GENERAL_NAMES_free(names);

	if (found == 0) {
		return RR_ERR_NOT_FOUND;
	}

	return found == 1 ? RR_OK : RR_ERR_INVALID;
}

rr_status_t rr_net_cert_node_address(const char *cert_path, char *host, uint16_t *port)
{
	BIO *bio = BIO_new_file(cert_path, "r");
	X509 *cert = bio != NULL ? PEM_read_bio_X509(bio, NULL, NULL, NULL) : NULL;
	rr_status_t st = cert != NULL ? rr_net_x509_node_address(cert, host, port) : RR_ERR_IO;

	X509_free(cert);
	BIO_free(bio);
	ERR_clear_error();
	return st;
}
