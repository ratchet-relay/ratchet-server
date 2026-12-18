/* SPDX-License-Identifier: Apache-2.0 */

#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/format/hdrblock.h"

static int name_char_ok(uint8_t c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
	       c == '_' || c == '-';
}

static int name_ok(const uint8_t *name, size_t len)
{
	if (len == 0 || len > RR_HDR_NAME_MAX) {
		return 0;
	}

	for (size_t i = 0; i < len; i++) {
		if (!name_char_ok(name[i])) {
			return 0;
		}
	}

	return 1;
}

rr_status_t rr_hdrblock_encode(const rr_header_t *hdrs, size_t count, uint8_t *out, size_t cap,
                               size_t *len)
{
	if (count > 0 && hdrs == NULL) {
		return RR_ERR_INVALID;
	}

	size_t pos = RR_HDRBLOCK_MIN_BYTES;

	if (cap < pos || count > UINT16_MAX) {
		return RR_ERR_INVALID;
	}

	rr_put_le16(out, (uint16_t) count);

	for (size_t i = 0; i < count; i++) {
		const rr_header_t *h = &hdrs[i];

		if (!name_ok((const uint8_t *) h->name, h->name_len) || h->value_len > RR_HDR_VALUE_MAX ||
		    (h->value_len > 0 && h->value == NULL)) {
			return RR_ERR_INVALID;
		}

		size_t need = 2u + h->name_len + 2u + h->value_len;

		if (pos - RR_HDRBLOCK_MIN_BYTES + need > RR_HDR_ENTRIES_MAX_BYTES || cap - pos < need) {
			return RR_ERR_INVALID;
		}

		rr_put_le16(out + pos, h->name_len);
		memcpy(out + pos + 2, h->name, h->name_len);
		pos += 2u + h->name_len;
		rr_put_le16(out + pos, h->value_len);

		/* An empty value may have a null pointer, which memcpy must not get. */
		if (h->value_len > 0) {
			memcpy(out + pos + 2, h->value, h->value_len);
		}

		pos += 2u + h->value_len;
	}

	*len = pos;
	return RR_OK;
}

rr_status_t rr_hdrblock_parse(const uint8_t *in, size_t avail, size_t *len)
{
	if (avail < RR_HDRBLOCK_MIN_BYTES) {
		return RR_ERR_CORRUPT;
	}

	size_t count = rr_get_le16(in);
	size_t pos = RR_HDRBLOCK_MIN_BYTES;

	for (size_t i = 0; i < count; i++) {
		if (avail - pos < 2) {
			return RR_ERR_CORRUPT;
		}

		size_t name_len = rr_get_le16(in + pos);

		pos += 2;

		if (avail - pos < name_len + 2u || !name_ok(in + pos, name_len)) {
			return RR_ERR_CORRUPT;
		}

		pos += name_len;

		size_t value_len = rr_get_le16(in + pos);

		pos += 2;

		if (value_len > RR_HDR_VALUE_MAX || avail - pos < value_len) {
			return RR_ERR_CORRUPT;
		}

		pos += value_len;

		if (pos - RR_HDRBLOCK_MIN_BYTES > RR_HDR_ENTRIES_MAX_BYTES) {
			return RR_ERR_CORRUPT;
		}
	}

	*len = pos;
	return RR_OK;
}

/* The prefix is lower case. A letter of the name matches in either case. */
static int name_is_brokers(const uint8_t *name, size_t len)
{
	static const char prefix[] = RR_HDR_BROKER_PREFIX;

	if (len < sizeof(prefix) - 1u) {
		return 0;
	}

	for (size_t i = 0; i < sizeof(prefix) - 1u; i++) {
		uint8_t c = name[i];

		if (c >= 'A' && c <= 'Z') {
			c = (uint8_t) (c - 'A' + 'a');
		}

		if (c != (uint8_t) prefix[i]) {
			return 0;
		}
	}

	return 1;
}

/* Only for names of [A-Za-z0-9._-]: there OR 0x20 folds A-Z to a-z and keeps every other byte. */
static int names_equal_nocase(const uint8_t *a, const uint8_t *b, size_t len)
{
	const uint64_t fold = 0x2020202020202020u;
	size_t i = 0;

	for (; i + 8u <= len; i += 8u) {
		uint64_t x;
		uint64_t y;

		memcpy(&x, a + i, 8);
		memcpy(&y, b + i, 8);

		if ((x | fold) != (y | fold)) {
			return 0;
		}
	}

	for (; i < len; i++) {
		if ((a[i] | 0x20u) != (b[i] | 0x20u)) {
			return 0;
		}
	}

	return 1;
}

rr_status_t rr_hdrblock_client_check(const uint8_t *block, size_t len, size_t *count)
{
	size_t pos = RR_HDRBLOCK_MIN_BYTES;
	const uint8_t *names[RR_HDR_CLIENT_COUNT_MAX];
	size_t name_lens[RR_HDR_CLIENT_COUNT_MAX];

	*count = 0;

	if (block == NULL) {
		return RR_OK;
	}

	if (len < RR_HDRBLOCK_MIN_BYTES) {
		return RR_ERR_CORRUPT;
	}

	*count = rr_get_le16(block);

	if (*count > RR_HDR_CLIENT_COUNT_MAX) {
		return RR_ERR_LIMIT;
	}

	for (size_t i = 0; i < *count; i++) {
		if (len - pos < 2) {
			return RR_ERR_CORRUPT;
		}

		size_t name_len = rr_get_le16(block + pos);

		pos += 2;

		if (len - pos < name_len + 2u) {
			return RR_ERR_CORRUPT;
		}

		if (name_is_brokers(block + pos, name_len)) {
			return RR_ERR_DENIED;
		}

		for (size_t j = 0; j < i; j++) {
			if (name_lens[j] == name_len && names_equal_nocase(names[j], block + pos, name_len)) {
				return RR_ERR_EXISTS;
			}
		}

		names[i] = block + pos;
		name_lens[i] = name_len;
		pos += name_len;

		size_t value_len = rr_get_le16(block + pos);

		pos += 2;

		if (len - pos < value_len) {
			return RR_ERR_CORRUPT;
		}

		pos += value_len;
	}

	return RR_OK;
}

/* Read the entry at *pos and move *pos past it. 0 when the block ends inside it. */
static int entry_read(const uint8_t *block, size_t len, size_t *pos, rr_header_t *out)
{
	if (len - *pos < 2u) {
		return 0;
	}

	size_t name_len = rr_get_le16(block + *pos);
	size_t at = *pos + 2u;

	if (len - at < name_len + 2u) {
		return 0;
	}

	const uint8_t *name = block + at;
	size_t value_len = rr_get_le16(name + name_len);

	at += name_len + 2u;

	if (len - at < value_len) {
		return 0;
	}

	out->name = (const char *) name;
	out->name_len = (uint16_t) name_len;
	out->value = value_len != 0 ? block + at : NULL;
	out->value_len = (uint16_t) value_len;
	*pos = at + value_len;
	return 1;
}

rr_status_t rr_hdrblock_entry_at(const uint8_t *block, size_t len, size_t index, rr_header_t *out)
{
	if (block == NULL || len < RR_HDRBLOCK_MIN_BYTES) {
		return RR_ERR_CORRUPT;
	}

	if (index >= rr_get_le16(block)) {
		return RR_ERR_INVALID;
	}

	size_t pos = RR_HDRBLOCK_MIN_BYTES;

	for (size_t i = 0; i <= index; i++) {
		if (!entry_read(block, len, &pos, out)) {
			return RR_ERR_CORRUPT;
		}
	}

	return RR_OK;
}
