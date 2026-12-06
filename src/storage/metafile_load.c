#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/cert_payload.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/metafile.h"
#include "storage_metafile_internal.h"

/* A count, then each member. *end is where the members stop. */
static rr_status_t decode_members(const uint8_t *buf, size_t body, size_t pos, rr_meta_t *out,
                                  size_t *end)
{
	if (body - pos < 4u) {
		return RR_ERR_CORRUPT;
	}

	uint32_t count = rr_get_le32(buf + pos);

	pos += 4;

	if (count > RR_META_MEMBERS_MAX) {
		return RR_ERR_CORRUPT;
	}

	for (uint32_t i = 0; i < count; i++) {
		if (body - pos < RR_META_MEMBER_BYTES) {
			return RR_ERR_CORRUPT;
		}

		rr_meta_member_t *mb = &out->members[i];
		size_t host_len = buf[pos + 5];
		uint8_t flags = buf[pos + 4];

		mb->id = rr_get_le32(buf + pos);
		mb->voting = (flags & RR_META_MEMBER_VOTING) != 0;
		mb->read_only = (flags & RR_META_MEMBER_READ_ONLY) != 0;
		mb->port = rr_get_le16(buf + pos + 6);
		pos += RR_META_MEMBER_BYTES;

		if (mb->id == 0 || (flags & ~RR_META_MEMBER_FLAGS) != 0 || (mb->voting && mb->read_only) ||
		    host_len > RR_NODE_HOST_MAX || body - pos < host_len) {
			return RR_ERR_CORRUPT;
		}

		memcpy(mb->host, buf + pos, host_len);
		mb->host[host_len] = '\0';
		pos += host_len;
	}

	out->member_count = count;
	*end = pos;

	return RR_OK;
}

/* The settings after the members. *end is where they stop. */
static rr_status_t decode_settings(const uint8_t *buf, size_t body, size_t pos, rr_meta_t *out,
                                   size_t *end)
{
	if (body - pos < 4u) {
		return RR_ERR_CORRUPT;
	}

	uint32_t count = rr_get_le32(buf + pos);

	pos += 4;

	if (count > RR_META_SETTINGS_MAX ||
	    (uint64_t) count > (uint64_t) (body - pos) / RR_META_SETTING_BYTES) {
		return RR_ERR_CORRUPT;
	}

	for (uint32_t i = 0; i < count; i++) {
		out->settings[i].key = rr_get_le16(buf + pos);
		out->settings[i].value = rr_get_le64(buf + pos + 2);
		pos += RR_META_SETTING_BYTES;

		for (uint32_t j = 0; j < i; j++) {
			if (out->settings[j].key == out->settings[i].key) {
				return RR_ERR_CORRUPT;
			}
		}

		if (out->settings[i].key == 0) {
			return RR_ERR_CORRUPT;
		}
	}

	out->setting_count = count;
	*end = pos;
	return RR_OK;
}

/* The ACL table after the settings. *end is where the table stops. */
static rr_status_t decode_acl(const uint8_t *buf, size_t body, size_t pos, rr_meta_t *out,
                              size_t *end)
{
	if (body - pos < RR_META_ACL_HEAD_BYTES) {
		return RR_ERR_CORRUPT;
	}

	uint64_t version = rr_get_le64(buf + pos);
	uint32_t count = rr_get_le32(buf + pos + 8);

	pos += RR_META_ACL_HEAD_BYTES;

	if (count > RR_ACL_RULES_MAX) {
		return RR_ERR_CORRUPT;
	}

	rr_acl_rule_t *rules = NULL;

	if (count > 0) {
		rules = rr_zalloc(RR_MEM_TXLOG, count, sizeof(*rules));

		if (rules == NULL) {
			return RR_ERR_NOMEM;
		}
	}

	rr_status_t st = RR_OK;

	for (uint32_t i = 0; i < count && st == RR_OK; i++) {
		if (body - pos < RR_META_ACL_RULE_BYTES) {
			st = RR_ERR_CORRUPT;
			break;
		}

		size_t plen = rr_get_le16(buf + pos + 2);
		size_t tlen = rr_get_le16(buf + pos + 4);

		if (buf[pos + 1] != 0 || rr_get_le16(buf + pos + 6) != 0 || plen > RR_ACL_PRINCIPAL_MAX ||
		    tlen > RR_ACL_TOPIC_MAX || body - pos - RR_META_ACL_RULE_BYTES < plen + tlen) {
			st = RR_ERR_CORRUPT;
			break;
		}

		rules[i].actions = buf[pos];
		memcpy(rules[i].principal, buf + pos + RR_META_ACL_RULE_BYTES, plen);
		memcpy(rules[i].topic, buf + pos + RR_META_ACL_RULE_BYTES + plen, tlen);
		pos += RR_META_ACL_RULE_BYTES + plen + tlen;

		if (rr_acl_rule_check(&rules[i]) != RR_OK) {
			st = RR_ERR_CORRUPT;
		}
	}

	if (st == RR_OK) {
		st = rr_meta_set_acl(out, version, rules, count);
	}

	rr_free(rules);
	*end = pos;
	return st;
}

static rr_status_t decode_prepared_rows(const uint8_t *buf, size_t body, size_t *posp,
                                        rr_meta_prepared_t *prep, uint32_t count)
{
	size_t pos = *posp;

	for (uint32_t i = 0; i < count; i++) {
		if (body - pos < RR_META_PREPARED_BYTES) {
			return RR_ERR_CORRUPT;
		}

		rr_meta_prepared_t *r = &prep[i];

		r->index = rr_get_le64(buf + pos);
		r->producer_id = rr_get_le64(buf + pos + 8);
		r->txn_seq = rr_get_le64(buf + pos + 16);
		r->prepare_ts_us = rr_get_le64(buf + pos + 24);
		r->payload_len = rr_get_le32(buf + pos + 32);
		r->msg_count = rr_get_le32(buf + pos + 36);
		memcpy(r->owner, buf + pos + 40, RR_PRINCIPAL_HASH_BYTES);

		if (rr_meta_owner_unknown(r->owner)) {
			return RR_ERR_CORRUPT;
		}

		pos += RR_META_PREPARED_BYTES;
	}

	*posp = pos;
	return RR_OK;
}

/* The prepared and decided tables after the ACL table. *end is where they stop. */
static rr_status_t decode_prepared(const uint8_t *buf, size_t body, size_t pos, rr_meta_t *out,
                                   size_t *end)
{
	size_t drow = RR_META_DECIDED_BYTES;
	rr_meta_prepared_t *prep = NULL;
	rr_meta_decided_t *dec = NULL;
	uint32_t count;
	uint32_t dcount = 0;

	if (body - pos < 4u) {
		return RR_ERR_CORRUPT;
	}

	count = rr_get_le32(buf + pos);
	pos += 4;

	if ((uint64_t) count > (uint64_t) (body - pos) / RR_META_PREPARED_BYTES) {
		return RR_ERR_CORRUPT;
	}

	if (count > 0) {
		prep = rr_zalloc(RR_MEM_TXLOG, count, sizeof(*prep));

		if (prep == NULL) {
			return RR_ERR_NOMEM;
		}
	}

	rr_status_t st = decode_prepared_rows(buf, body, &pos, prep, count);

	if (st == RR_OK && body - pos < 4u) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		dcount = rr_get_le32(buf + pos);
		pos += 4;

		if ((uint64_t) dcount > (uint64_t) (body - pos) / drow) {
			st = RR_ERR_CORRUPT;
		}
	}

	if (st == RR_OK && dcount > 0) {
		dec = rr_zalloc(RR_MEM_TXLOG, dcount, sizeof(*dec));
		st = dec == NULL ? RR_ERR_NOMEM : RR_OK;
	}

	for (uint32_t i = 0; i < dcount && st == RR_OK; i++) {
		dec[i].index = rr_get_le64(buf + pos);
		dec[i].decided_ts_us = rr_get_le64(buf + pos + 8);
		dec[i].outcome = buf[pos + 16];

		memcpy(dec[i].owner, buf + pos + 17, RR_PRINCIPAL_HASH_BYTES);
		pos += drow;
	}

	if (st == RR_OK) {
		st = rr_meta_set_prepared(out, prep, count);
	}

	if (st == RR_OK) {
		st = rr_meta_set_decided(out, dec, dcount);
	}

	rr_free(prep);
	rr_free(dec);
	*end = pos;
	return st == RR_ERR_INVALID ? RR_ERR_CORRUPT : st;
}

/*
 * The cursor table after the decided table, then the local cursors after it in the same layout
 * (local). *end is where the rows stop.
 */
static rr_status_t decode_cursors(const uint8_t *buf, size_t body, size_t pos, rr_meta_t *out,
                                  bool local, size_t *end)
{
	if (body - pos < 4u) {
		return RR_ERR_CORRUPT;
	}

	uint32_t count = rr_get_le32(buf + pos);

	pos += 4;

	if (count > RR_META_CURSORS_MAX ||
	    (uint64_t) count > (uint64_t) (body - pos) / RR_META_CURSOR_BYTES) {
		return RR_ERR_CORRUPT;
	}

	rr_meta_cursor_t *rows = NULL;

	if (count > 0) {
		rows = rr_zalloc(RR_MEM_TXLOG, count, sizeof(*rows));

		if (rows == NULL) {
			return RR_ERR_NOMEM;
		}
	}

	rr_status_t st = RR_OK;

	for (uint32_t i = 0; i < count && st == RR_OK; i++) {
		if (body - pos < RR_META_CURSOR_BYTES) {
			st = RR_ERR_CORRUPT;
			break;
		}

		size_t nlen = buf[pos + 16];

		if (buf[pos + 17] != 0 || rr_get_le16(buf + pos + 18) != 0 || nlen == 0 ||
		    nlen >= RR_TOPIC_NAME_MAX || body - pos - RR_META_CURSOR_BYTES < nlen) {
			st = RR_ERR_CORRUPT;
			break;
		}

		rows[i].topic_id = rr_get_le32(buf + pos);
		rows[i].generation = rr_get_le32(buf + pos + 4);
		rows[i].value = rr_get_le64(buf + pos + 8);
		memcpy(rows[i].name, buf + pos + RR_META_CURSOR_BYTES, nlen);
		pos += RR_META_CURSOR_BYTES + nlen;
	}

	if (st == RR_OK) {
		st = local ? rr_meta_set_local_cursors(out, rows, count)
		           : rr_meta_set_cursors(out, rows, count);
	}

	rr_free(rows);
	*end = pos;
	return st == RR_ERR_INVALID ? RR_ERR_CORRUPT : st;
}

/* The lease table after the local cursors. *end is where the rows stop. */
static rr_status_t decode_leases(const uint8_t *buf, size_t body, size_t pos, rr_meta_t *out,
                                 size_t *end)
{
	if (body - pos < 4u) {
		return RR_ERR_CORRUPT;
	}

	uint32_t count = rr_get_le32(buf + pos);

	pos += 4;

	if (count > RR_META_LEASES_MAX ||
	    (uint64_t) count > (uint64_t) (body - pos) / RR_META_LEASE_BYTES) {
		return RR_ERR_CORRUPT;
	}

	rr_meta_lease_t *rows = NULL;

	if (count > 0) {
		rows = rr_zalloc(RR_MEM_TXLOG, count, sizeof(*rows));

		if (rows == NULL) {
			return RR_ERR_NOMEM;
		}
	}

	rr_status_t st = RR_OK;

	for (uint32_t i = 0; i < count && st == RR_OK; i++) {
		if (body - pos < RR_META_LEASE_BYTES) {
			st = RR_ERR_CORRUPT;
			break;
		}

		size_t nlen = buf[pos + 16];

		if (buf[pos + 17] != 0 || rr_get_le16(buf + pos + 18) != 0 || nlen == 0 ||
		    nlen >= RR_TOPIC_NAME_MAX || body - pos - RR_META_LEASE_BYTES < nlen) {
			st = RR_ERR_CORRUPT;
			break;
		}

		rows[i].topic_id = rr_get_le32(buf + pos);
		rows[i].owner_node = rr_get_le32(buf + pos + 4);
		rows[i].owner_session = rr_get_le64(buf + pos + 8);
		memcpy(rows[i].name, buf + pos + RR_META_LEASE_BYTES, nlen);
		pos += RR_META_LEASE_BYTES + nlen;
	}

	if (st == RR_OK) {
		st = rr_meta_set_leases(out, rows, count);
	}

	rr_free(rows);
	*end = pos;
	return st == RR_ERR_INVALID ? RR_ERR_CORRUPT : st;
}

/* The config after the fixed topic fields. An empty name means no config, all zero. */
static rr_status_t decode_topic_def(const uint8_t *buf, size_t body, size_t *pos, uint32_t topic_id,
                                    uint32_t parts, rr_topic_def_t *def, bool *has)
{
	size_t p = *pos;

	if (body - p < RR_META_TOPIC_DEF_BYTES) {
		return RR_ERR_CORRUPT;
	}

	size_t name_len = buf[p];

	memset(def, 0, sizeof(*def));
	def->topic_id = topic_id;
	def->partition_count = parts;
	def->encrypted = buf[p + 1];
	def->max_message_bytes = rr_get_le32(buf + p + 4);
	def->segment_bytes = rr_get_le64(buf + p + 8);
	def->group_id = rr_get_le32(buf + p + 16);
	p += RR_META_TOPIC_DEF_BYTES;

	size_t ext_count = buf[p - RR_META_TOPIC_DEF_BYTES + 2];

	if (buf[p - RR_META_TOPIC_DEF_BYTES + 3] != 0 || ext_count > RR_TOPIC_EXTS_MAX ||
	    name_len >= RR_TOPIC_NAME_MAX || body - p < name_len) {
		return RR_ERR_CORRUPT;
	}

	memcpy(def->name, buf + p, name_len);
	p += name_len;
	*has = name_len > 0;
	def->ext_count = (uint32_t) ext_count;

	for (size_t j = 0; j < ext_count; j++) {
		if (body - p < 6 || body - p - 6 < buf[p + 1] || buf[p + 1] >= RR_EXT_NAME_BYTES) {
			return RR_ERR_CORRUPT;
		}

		def->exts[j].flags = buf[p];
		def->exts[j].blob_version = rr_get_le32(buf + p + 2);
		memcpy(def->exts[j].name, buf + p + 6, buf[p + 1]);
		p += 6u + buf[p + 1];
	}

	if (!*has && ext_count != 0) {
		return RR_ERR_CORRUPT;
	}

	if (*has ? rr_topic_def_check(def) != RR_OK
	         : (def->group_id != 0 || def->encrypted != 0 || def->max_message_bytes != 0 ||
	            def->segment_bytes != 0)) {
		return RR_ERR_CORRUPT;
	}

	*pos = p;
	return RR_OK;
}

/* The first sequence and the retention of each topic. */
static rr_status_t decode_retention(const uint8_t *buf, size_t body, size_t pos, rr_meta_t *out,
                                    size_t *end)
{
	if ((uint64_t) (body - pos) / RR_META_TOPIC_RETENTION_BYTES < out->topic_count) {
		return RR_ERR_CORRUPT;
	}

	for (size_t i = 0; i < out->topic_count; i++) {
		rr_meta_topic_t *t = &out->topics[i];
		uint64_t first_seq = rr_get_le64(buf + pos);
		uint64_t retention = rr_get_le64(buf + pos + 8);
		uint32_t version = rr_get_le32(buf + pos + 16);

		if (first_seq == 0 || first_seq > t->next_seq || (t->name[0] == '\0' && retention != 0) ||
		    (t->name[0] == '\0' && version != 0) ||
		    (t->name[0] == '\0' && rr_get_le32(buf + pos + 20) != 0)) {
			return RR_ERR_CORRUPT;
		}

		t->first_seq = first_seq;
		t->ext_version = rr_get_le32(buf + pos + 20);
		t->retention_ms = retention;
		t->settings_version = version;
		pos += RR_META_TOPIC_RETENTION_BYTES;
	}

	*end = pos;
	return RR_OK;
}

/* The join floor and the group table, at the end. */
static rr_status_t decode_groups(const uint8_t *buf, size_t body, size_t pos, rr_meta_t *out,
                                 size_t *end)
{
	if (body - pos < RR_META_GROUPS_HEAD_BYTES) {
		return RR_ERR_CORRUPT;
	}

	uint32_t hwm = rr_get_le32(buf + pos + 8);
	uint32_t count = rr_get_le32(buf + pos + 12);
	rr_meta_group_t *rows = NULL;
	rr_status_t st = RR_OK;

	out->join_floor = rr_get_le64(buf + pos);
	pos += RR_META_GROUPS_HEAD_BYTES;

	if (count > RR_META_GROUPS_MAX) {
		return RR_ERR_CORRUPT;
	}

	if (count > 0) {
		rows = rr_zalloc(RR_MEM_TXLOG, count, sizeof(*rows));

		if (rows == NULL) {
			return RR_ERR_NOMEM;
		}
	}

	for (uint32_t i = 0; i < count && st == RR_OK; i++) {
		const uint8_t *h = buf + pos;
		size_t used = 0;

		if (body - pos < RR_META_GROUP_BYTES || body - pos - RR_META_GROUP_BYTES < h[4] ||
		    h[9] != 0 || h[10] != 0 || h[11] != 0) {
			st = RR_ERR_CORRUPT;
			break;
		}

		size_t n = h[4];

		rows[i].id = rr_get_le32(h);
		rows[i].place.flags = h[5];
		rows[i].place.preferred_leader = rr_get_le32(h + 12);
		rows[i].changed_index = rr_get_le64(h + 16);
		memcpy(rows[i].name, h + RR_META_GROUP_BYTES, n);
		pos += RR_META_GROUP_BYTES + n;
		st = rr_group_place_tail_decode(buf + pos, body - pos, h[6], h[7], h[8], &rows[i].place,
		                                &used);
		pos += used;
	}

	if (st == RR_OK) {
		st = rr_meta_set_groups(out, hwm, rows, count);
	}

	if (st == RR_OK &&
	    (body - pos < 1u || body - pos - 1u < (size_t) buf[pos] * RR_GROUP_MEMBER_BYTES)) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = rr_group_members_decode(buf + pos + 1, buf[pos], &out->applied_members);
		pos += 1u + (size_t) buf[pos] * RR_GROUP_MEMBER_BYTES;
	}

	rr_free(rows);
	*end = pos;
	return st == RR_ERR_INVALID ? RR_ERR_CORRUPT : st;
}

/* The certificate table, after the applied members. */
static rr_status_t decode_certs(const uint8_t *buf, size_t body, size_t pos, rr_meta_t *out,
                                size_t *end)
{
	if (body - pos < RR_META_CERTS_HEAD_BYTES) {
		return RR_ERR_CORRUPT;
	}

	uint64_t version = rr_get_le64(buf + pos);
	uint32_t count = rr_get_le32(buf + pos + 8);
	rr_cert_row_t *rows = NULL;
	rr_status_t st = RR_OK;

	pos += RR_META_CERTS_HEAD_BYTES;

	if (count > RR_CERT_ROWS_MAX) {
		return RR_ERR_CORRUPT;
	}

	if (count > 0) {
		rows = rr_alloc(RR_MEM_TXLOG, count * sizeof(*rows));

		if (rows == NULL) {
			return RR_ERR_NOMEM;
		}
	}

	for (uint32_t i = 0; i < count && st == RR_OK; i++) {
		size_t used = 0;

		st = rr_cert_row_decode(buf + pos, body - pos, &rows[i], &used);
		pos += used;
	}

	if (st == RR_OK) {
		st = rr_meta_set_certs(out, version, rows, count);
	}

	rr_free(rows);
	*end = pos;
	return st == RR_ERR_INVALID ? RR_ERR_CORRUPT : st;
}

static rr_status_t decode(const uint8_t *buf, size_t size, uint32_t group_id, rr_meta_t *out)
{
	if (size < RR_META_FIXED_BYTES + RR_META_CRC_BYTES) {
		return RR_ERR_CORRUPT;
	}

	size_t body = size - RR_META_CRC_BYTES;

	if (rr_get_le32(buf + body) != rr_crc32c(buf, body)) {
		return RR_ERR_CORRUPT;
	}

	uint32_t version = rr_get_le32(buf + 4);

	if (rr_get_le32(buf) != RR_META_MAGIC || version != RR_META_VERSION ||
	    rr_get_le32(buf + 8) != group_id) {
		return RR_ERR_CORRUPT;
	}

	out->term = rr_get_le64(buf + 12);
	out->voted_for = rr_get_le64(buf + 20);
	out->applied_index = rr_get_le64(buf + 28);
	out->last_commit_time = rr_get_le64(buf + 36);
	out->members_index = rr_get_le64(buf + 52);

	uint32_t topics = rr_get_le32(buf + 44);
	uint32_t hwm = rr_get_le32(buf + 48);
	size_t pos = RR_META_FIXED_BYTES;
	uint64_t *offsets = NULL;
	rr_status_t st = RR_OK;

	for (uint32_t i = 0; i < topics && st == RR_OK; i++) {
		if (body - pos < RR_META_TOPIC_BYTES) {
			st = RR_ERR_CORRUPT;
			break;
		}

		uint32_t topic_id = rr_get_le32(buf + pos);
		uint32_t parts = rr_get_le32(buf + pos + 4);
		uint64_t next_seq = rr_get_le64(buf + pos + 8);

		pos += RR_META_TOPIC_BYTES;

		rr_topic_def_t def;
		bool has_def = false;

		st = decode_topic_def(buf, body, &pos, topic_id, parts, &def, &has_def);

		if (st != RR_OK) {
			break;
		}

		if (parts == 0 || next_seq == 0 || (uint64_t) (body - pos) / 16u < parts ||
		    rr_meta_find_topic(out, topic_id) != NULL) {
			st = RR_ERR_CORRUPT;
			break;
		}

		offsets = rr_alloc(RR_MEM_TXLOG, (size_t) parts * sizeof(uint64_t));

		if (offsets == NULL) {
			st = RR_ERR_NOMEM;
			break;
		}

		for (uint32_t j = 0; j < parts; j++) {
			offsets[j] = rr_get_le64(buf + pos);
			pos += 8;
		}

		st = rr_meta_set_topic(out, topic_id, next_seq, parts, offsets);

		/* The lengths are read into the same array: it is copied by the setter. */
		for (uint32_t j = 0; j < parts; j++) {
			offsets[j] = rr_get_le64(buf + pos);
			pos += 8;
		}

		if (st == RR_OK) {
			st = rr_meta_set_topic_active_bytes(out, topic_id, offsets, parts);
			st = st == RR_ERR_INVALID ? RR_ERR_CORRUPT : st;
		}

		rr_free(offsets);
		offsets = NULL;

		if (st == RR_OK && has_def) {
			st = rr_meta_set_topic_def(out, &def);
		}
	}

	/* set_topic raised the mark to the largest id: the saved mark may not be lower. */
	if (st == RR_OK && out->topic_id_hwm > hwm) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		out->topic_id_hwm = hwm;
		st = decode_members(buf, body, pos, out, &pos);
	}

	if (st == RR_OK) {
		st = decode_settings(buf, body, pos, out, &pos);
	}

	if (st == RR_OK) {
		st = decode_acl(buf, body, pos, out, &pos);
	}

	if (st == RR_OK) {
		st = decode_prepared(buf, body, pos, out, &pos);
	}

	if (st == RR_OK) {
		st = decode_cursors(buf, body, pos, out, false, &pos);
	}

	if (st == RR_OK) {
		st = decode_cursors(buf, body, pos, out, true, &pos);
	}

	if (st == RR_OK) {
		st = decode_leases(buf, body, pos, out, &pos);
	}

	if (st == RR_OK) {
		st = decode_retention(buf, body, pos, out, &pos);
	}

	if (st == RR_OK) {
		st = decode_groups(buf, body, pos, out, &pos);
	}

	if (st == RR_OK) {
		st = decode_certs(buf, body, pos, out, &pos);
	}

	if (st == RR_OK && pos != body) {
		st = RR_ERR_CORRUPT;
	}

	return st;
}

rr_status_t rr_meta_load(const char *dir, uint32_t group_id, rr_meta_t *out)
{
	char path[RR_META_DIR_MAX + 32];
	rr_file_t f = {.fd = -1};
	uint8_t *buf = NULL;

	rr_meta_init(out, group_id);

	rr_status_t st = rr_meta_path(path, sizeof(path), dir, RR_META_NAME);

	if (st != RR_OK) {
		return st;
	}

	st = rr_file_open(path, RR_FILE_READ, &f);

	if (st != RR_OK) {
		return st;
	}

	uint64_t size = 0;

	st = rr_file_size(&f, &size);

	if (st == RR_OK && (size > RR_META_MAX_BYTES || size == 0)) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		buf = rr_alloc(RR_MEM_TXLOG, (size_t) size);
		st = buf == NULL ? RR_ERR_NOMEM : RR_OK;
	}

	size_t nread = 0;

	if (st == RR_OK) {
		st = rr_file_pread(&f, buf, (size_t) size, 0, &nread);
	}

	if (st == RR_OK && nread != (size_t) size) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = decode(buf, (size_t) size, group_id, out);
	}

	rr_file_close(&f);
	rr_free(buf);

	if (st != RR_OK) {
		rr_meta_free(out);
	}

	return st;
}
