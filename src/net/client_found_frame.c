#include <stdbool.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/net/client_frame.h"

static bool host_char_ok(char ch)
{
	return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
	       ch == '.' || ch == '-' || ch == ':' || ch == '_';
}

static bool address_valid(const char *host, size_t host_len, uint16_t port)
{
	if (port == 0 || host_len == 0 || host_len > RR_NET_MEMBER_HOST_MAX) {
		return false;
	}

	for (size_t i = 0; i < host_len; i++) {
		if (!host_char_ok(host[i])) {
			return false;
		}
	}

	return true;
}

/* The counts and the addresses of m, with no address twice. */
static bool list_valid(const rr_net_found_prepare_t *m)
{
	if (m->count < RR_NET_FOUND_NODES_MIN || m->count > RR_NET_FOUND_NODES_MAX ||
	    (m->voters != 3 && m->voters != 5) || m->voters > m->count ||
	    m->settings.min_voters > m->voters) {
		return false;
	}

	for (size_t i = 0; i < m->count; i++) {
		size_t len = strnlen(m->nodes[i].host, sizeof(m->nodes[i].host));

		if (!address_valid(m->nodes[i].host, len, m->nodes[i].port)) {
			return false;
		}

		for (size_t j = 0; j < i; j++) {
			if (m->nodes[j].port == m->nodes[i].port &&
			    strcmp(m->nodes[j].host, m->nodes[i].host) == 0) {
				return false;
			}
		}
	}

	return true;
}

rr_status_t rr_net_found_prepare_encode(const rr_net_found_prepare_t *m, uint8_t *out, size_t *len)
{
	size_t used = RR_NET_FOUND_PREPARE_FIXED;

	if (!list_valid(m)) {
		return RR_ERR_INVALID;
	}

	rr_put_le32(out, m->request_id);
	out[4] = m->voters;
	out[5] = m->count;

	if (rr_net_settings_encode(&m->settings, out + used) != RR_OK) {
		return RR_ERR_INVALID;
	}

	used += RR_NET_SETTINGS_BYTES;

	for (size_t i = 0; i < m->count; i++) {
		size_t host_len = strlen(m->nodes[i].host);

		rr_put_le16(out + used, m->nodes[i].port);
		out[used + 2] = (uint8_t) host_len;
		memcpy(out + used + RR_NET_FOUND_NODE_FIXED, m->nodes[i].host, host_len);
		used += RR_NET_FOUND_NODE_FIXED + host_len;
	}

	*len = used;
	return RR_OK;
}

rr_status_t rr_net_found_prepare_decode(const uint8_t *body, size_t len,
                                        rr_net_found_prepare_t *out)
{
	size_t used = RR_NET_FOUND_PREPARE_FIXED;

	if (len < RR_NET_FOUND_PREPARE_FIXED + RR_NET_SETTINGS_BYTES ||
	    body[5] > RR_NET_FOUND_NODES_MAX) {
		return RR_ERR_CORRUPT;
	}

	memset(out, 0, sizeof(*out));
	out->request_id = rr_get_le32(body);
	out->voters = body[4];
	out->count = body[5];

	if (rr_net_settings_decode(body + used, RR_NET_SETTINGS_BYTES, &out->settings) != RR_OK) {
		return RR_ERR_CORRUPT;
	}

	used += RR_NET_SETTINGS_BYTES;

	for (size_t i = 0; i < out->count; i++) {
		if (len - used < RR_NET_FOUND_NODE_FIXED) {
			return RR_ERR_CORRUPT;
		}

		size_t host_len = body[used + 2];

		if (host_len > RR_NET_MEMBER_HOST_MAX || len - used - RR_NET_FOUND_NODE_FIXED < host_len) {
			return RR_ERR_CORRUPT;
		}

		out->nodes[i].port = rr_get_le16(body + used);
		memcpy(out->nodes[i].host, body + used + RR_NET_FOUND_NODE_FIXED, host_len);

		if (strlen(out->nodes[i].host) != host_len) {
			return RR_ERR_CORRUPT;
		}

		used += RR_NET_FOUND_NODE_FIXED + host_len;
	}

	return used == len && list_valid(out) ? RR_OK : RR_ERR_CORRUPT;
}

uint32_t rr_net_found_digest(const uint8_t *prepare_body, size_t len)
{
	return rr_crc32c(prepare_body + 4, len - 4);
}

void rr_net_found_commit_encode(uint32_t request_id, uint32_t digest,
                                uint8_t out[RR_NET_FOUND_COMMIT_BYTES])
{
	rr_put_le32(out, request_id);
	rr_put_le32(out + 4, digest);
}

rr_status_t rr_net_found_commit_decode(const uint8_t *body, size_t len, uint32_t *request_id,
                                       uint32_t *digest)
{
	if (len != RR_NET_FOUND_COMMIT_BYTES) {
		return RR_ERR_CORRUPT;
	}

	*request_id = rr_get_le32(body);
	*digest = rr_get_le32(body + 4);
	return RR_OK;
}

void rr_net_found_id_encode(uint32_t request_id, uint8_t out[RR_NET_FOUND_ID_BYTES])
{
	rr_put_le32(out, request_id);
}

rr_status_t rr_net_found_id_decode(const uint8_t *body, size_t len, uint32_t *request_id)
{
	if (len != RR_NET_FOUND_ID_BYTES) {
		return RR_ERR_CORRUPT;
	}

	*request_id = rr_get_le32(body);
	return RR_OK;
}
