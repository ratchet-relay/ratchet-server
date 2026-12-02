#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "config_parse_internal.h"

static char *trim_blanks(char *s)
{
	while (*s == ' ' || *s == '\t') {
		s++;
	}

	char *e = s + strlen(s);

	while (e > s && (e[-1] == ' ' || e[-1] == '\t')) {
		e--;
	}

	*e = '\0';
	return s;
}

/* A name has letters, digits and . - _ ; an IPv6 address has hex digits, : and . */
static bool host_chars_ok(const char *host, size_t len, bool v6)
{
	for (size_t i = 0; i < len; i++) {
		char ch = host[i];
		bool digit = ch >= '0' && ch <= '9';
		bool alpha = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
		bool hex = digit || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');

		if (v6 ? !(hex || ch == ':' || ch == '.')
		       : !(digit || alpha || ch == '.' || ch == '-' || ch == '_')) {
			return false;
		}
	}

	return len > 0;
}

/* The reason fits why_cap bytes; why is "" until a reason is set. */
static rr_status_t refuse(char *why, size_t why_cap, const char *item, const char *reason)
{
	snprintf(why, why_cap, "%s: %s", item, reason);
	return RR_ERR_INVALID;
}

/* host:port, or [v6]:port. The host has no blanks and fits the field. */
static rr_status_t parse_address(char *addr, rr_peer_config_t *peer, char *why, size_t why_cap)
{
	char item[RR_NODE_HOST_MAX + 32];

	snprintf(item, sizeof(item), "%s", addr);

	char *colon = strrchr(addr, ':');

	if (colon == NULL || colon == addr) {
		return refuse(why, why_cap, item, "expected host:port");
	}

	*colon = '\0';

	char *host = addr;
	size_t len = strlen(host);
	uint64_t port;

	if (host[0] == '[') {
		if (len < 3 || host[len - 1] != ']') {
			return refuse(why, why_cap, item, "expected [address]:port");
		}

		host[len - 1] = '\0';
		host++;
		len -= 2;
	} else if (strchr(host, ':') != NULL) {
		return refuse(why, why_cap, item, "an IPv6 address needs brackets");
	}

	if (len > RR_NODE_HOST_MAX) {
		char reason[64];

		snprintf(reason, sizeof(reason), "host length = %zu, at most %u bytes", len,
		         RR_NODE_HOST_MAX);
		return refuse(why, why_cap, item, reason);
	}

	if (!host_chars_ok(host, len, host != addr)) {
		return refuse(why, why_cap, item, "host has a character that is not allowed");
	}

	if (rr_config_parse_u64(colon + 1, &port) != RR_OK || port == 0 || port > UINT16_MAX) {
		return refuse(why, why_cap, item, "port must be 1 to 65535");
	}

	memcpy(peer->host, host, len + 1);
	peer->port = (uint16_t) port;
	return RR_OK;
}

static rr_status_t parse_peer(char *item, rr_peer_config_t *peer, char *why, size_t why_cap)
{
	return parse_address(trim_blanks(item), peer, why, why_cap);
}

rr_status_t rr_config_parse_peers(const char *value, rr_peer_config_t *out, uint32_t *count,
                                  char *why, size_t why_cap)
{
	char buf[1100];
	uint32_t n = *count;

	why[0] = '\0';

	if (strlen(value) >= sizeof(buf)) {
		snprintf(why, why_cap, "value length = %zu, at most %zu bytes", strlen(value),
		         sizeof(buf) - 1u);
		return RR_ERR_INVALID;
	}

	memcpy(buf, value, strlen(value) + 1);

	if (trim_blanks(buf)[0] == '\0') {
		return RR_OK;
	}

	char *item = buf;

	for (;;) {
		char *comma = strchr(item, ',');

		if (comma != NULL) {
			*comma = '\0';
		}

		if (n == RR_PEERS_MAX) {
			snprintf(why, why_cap, "more than %u peers", RR_PEERS_MAX);
			return RR_ERR_INVALID;
		}

		rr_peer_config_t peer;

		memset(&peer, 0, sizeof(peer));

		if (parse_peer(item, &peer, why, why_cap) != RR_OK) {
			return RR_ERR_INVALID;
		}

		for (uint32_t i = 0; i < n; i++) {
			if (out[i].port == peer.port && strcmp(out[i].host, peer.host) == 0) {
				return refuse(why, why_cap, peer.host, "peer is listed twice");
			}
		}

		out[n++] = peer;

		if (comma == NULL) {
			break;
		}

		item = comma + 1;
	}

	*count = n;
	return RR_OK;
}
