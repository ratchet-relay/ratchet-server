#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/format/cert_payload.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/format/file_header.h"
#include "ratchet/platform/dir.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/metafile.h"
#include "storage_metafile_internal.h"

/* Add the bytes of a count and its rows to *total. */
static rr_status_t cursors_size(const rr_meta_cursor_t *rows, size_t count, uint64_t *total)
{
	if (count > RR_META_CURSORS_MAX || (count > 0 && rows == NULL)) {
		return RR_ERR_INVALID;
	}

	*total += 4u;

	for (size_t i = 0; i < count; i++) {
		size_t nlen = strnlen(rows[i].name, RR_TOPIC_NAME_MAX);

		if (rows[i].topic_id == 0 || nlen == 0 || nlen >= RR_TOPIC_NAME_MAX) {
			return RR_ERR_INVALID;
		}

		*total += RR_META_CURSOR_BYTES + nlen;
	}

	return RR_OK;
}

static uint8_t *encode_cursors(const rr_meta_cursor_t *rows, size_t count, uint8_t *p)
{
	rr_put_le32(p, (uint32_t) count);
	p += 4;

	for (size_t i = 0; i < count; i++) {
		size_t nlen = strlen(rows[i].name);

		rr_put_le32(p, rows[i].topic_id);
		rr_put_le32(p + 4, rows[i].generation);
		rr_put_le64(p + 8, rows[i].value);
		p[16] = (uint8_t) nlen;
		p[17] = 0;
		rr_put_le16(p + 18, 0);
		memcpy(p + RR_META_CURSOR_BYTES, rows[i].name, nlen);
		p += RR_META_CURSOR_BYTES + nlen;
	}

	return p;
}

static rr_status_t leases_size(const rr_meta_t *m, uint64_t *total)
{
	if (m->lease_count > RR_META_LEASES_MAX || (m->lease_count > 0 && m->leases == NULL)) {
		return RR_ERR_INVALID;
	}

	*total += 4u;

	for (size_t i = 0; i < m->lease_count; i++) {
		size_t nlen = strnlen(m->leases[i].name, RR_TOPIC_NAME_MAX);

		if (m->leases[i].topic_id == 0 || nlen == 0 || nlen >= RR_TOPIC_NAME_MAX) {
			return RR_ERR_INVALID;
		}

		*total += RR_META_LEASE_BYTES + nlen;
	}

	return RR_OK;
}

static uint8_t *encode_leases(const rr_meta_t *m, uint8_t *p)
{
	rr_put_le32(p, (uint32_t) m->lease_count);
	p += 4;

	for (size_t i = 0; i < m->lease_count; i++) {
		size_t nlen = strlen(m->leases[i].name);

		rr_put_le32(p, m->leases[i].topic_id);
		rr_put_le32(p + 4, m->leases[i].owner_node);
		rr_put_le64(p + 8, m->leases[i].owner_session);
		p[16] = (uint8_t) nlen;
		p[17] = 0;
		rr_put_le16(p + 18, 0);
		memcpy(p + RR_META_LEASE_BYTES, m->leases[i].name, nlen);
		p += RR_META_LEASE_BYTES + nlen;
	}

	return p;
}

static rr_status_t encoded_size(const rr_meta_t *m, size_t *out)
{
	uint64_t total = RR_META_FIXED_BYTES + RR_META_CRC_BYTES + 4u;

	if (m->member_count > RR_META_MEMBERS_MAX) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < m->member_count; i++) {
		size_t host_len = strnlen(m->members[i].host, RR_NODE_HOST_MAX + 1u);

		if (host_len > RR_NODE_HOST_MAX || m->members[i].id == 0 ||
		    (m->members[i].voting && m->members[i].read_only)) {
			return RR_ERR_INVALID;
		}

		total += RR_META_MEMBER_BYTES + host_len;
	}

	if (m->setting_count > RR_META_SETTINGS_MAX) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < m->setting_count; i++) {
		for (size_t j = 0; j < i; j++) {
			if (m->settings[j].key == m->settings[i].key) {
				return RR_ERR_INVALID;
			}
		}

		if (m->settings[i].key == 0) {
			return RR_ERR_INVALID;
		}
	}

	total += 4u + (uint64_t) m->setting_count * RR_META_SETTING_BYTES;

	for (size_t i = 0; i < m->topic_count; i++) {
		const rr_meta_topic_t *t = &m->topics[i];

		size_t name_len = strnlen(t->name, RR_TOPIC_NAME_MAX);

		if (t->partition_count == 0 || t->next_seq == 0 || t->next_offsets == NULL ||
		    t->active_bytes == NULL || t->first_seq == 0 || name_len >= RR_TOPIC_NAME_MAX ||
		    t->topic_id > m->topic_id_hwm) {
			return RR_ERR_INVALID;
		}

		if (rr_topic_exts_check(t->exts, t->ext_count) != RR_OK ||
		    (t->name[0] == '\0' && (t->ext_count != 0 || t->ext_version != 0))) {
			return RR_ERR_INVALID;
		}

		for (uint32_t j = 0; j < t->partition_count; j++) {
			if (t->active_bytes[j] != 0 && t->active_bytes[j] < RR_FILE_HEADER_BYTES) {
				return RR_ERR_INVALID;
			}
		}

		total += RR_META_TOPIC_BYTES + RR_META_TOPIC_DEF_BYTES + name_len +
		         RR_META_TOPIC_RETENTION_BYTES + 16u * (uint64_t) t->partition_count;

		for (size_t j = 0; j < t->ext_count; j++) {
			total += 6u + strlen(t->exts[j].name);
		}

		if (total > RR_META_MAX_BYTES) {
			return RR_ERR_INVALID;
		}
	}

	if (m->acl_count > RR_ACL_RULES_MAX || (m->acl_count > 0 && m->acl_rules == NULL)) {
		return RR_ERR_INVALID;
	}

	total += RR_META_ACL_HEAD_BYTES;

	for (size_t i = 0; i < m->acl_count; i++) {
		if (rr_acl_rule_check(&m->acl_rules[i]) != RR_OK) {
			return RR_ERR_INVALID;
		}

		total += RR_META_ACL_RULE_BYTES + strlen(m->acl_rules[i].principal) +
		         strlen(m->acl_rules[i].topic);
	}

	if ((m->prepared_count > 0 && m->prepared == NULL) ||
	    (m->decided_count > 0 && m->decided == NULL) || m->prepared_count > RR_META_MAX_BYTES ||
	    m->decided_count > RR_META_MAX_BYTES) {
		return RR_ERR_INVALID;
	}

	total += 8u + (uint64_t) m->decided_count * RR_META_DECIDED_BYTES +
	         (uint64_t) m->prepared_count * RR_META_PREPARED_BYTES;

	for (size_t i = 0; i < m->prepared_count; i++) {
		if (rr_meta_owner_unknown(m->prepared[i].owner)) {
			return RR_ERR_INVALID;
		}
	}

	uint64_t cursor_bytes = 0;

	if (cursors_size(m->cursors, m->cursor_count, &cursor_bytes) != RR_OK ||
	    cursors_size(m->local_cursors, m->local_cursor_count, &cursor_bytes) != RR_OK ||
	    leases_size(m, &cursor_bytes) != RR_OK) {
		return RR_ERR_INVALID;
	}

	total += cursor_bytes + RR_META_GROUPS_HEAD_BYTES;

	if (m->group_count > RR_META_GROUPS_MAX || (m->group_count > 0 && m->groups == NULL)) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < m->group_count; i++) {
		total += RR_META_GROUP_BYTES + strlen(m->groups[i].name) +
		         rr_group_place_tail_bytes(&m->groups[i].place);
	}

	if (!rr_group_members_valid(&m->applied_members)) {
		return RR_ERR_INVALID;
	}

	total += 1u + (uint64_t) m->applied_members.count * RR_GROUP_MEMBER_BYTES;
	total += RR_META_CERTS_HEAD_BYTES;

	if (m->cert_count > RR_CERT_ROWS_MAX || (m->cert_count > 0 && m->certs == NULL)) {
		return RR_ERR_INVALID;
	}

	for (size_t i = 0; i < m->cert_count; i++) {
		total += rr_cert_row_size(&m->certs[i]);
	}

	if (total > RR_META_MAX_BYTES) {
		return RR_ERR_INVALID;
	}

	*out = (size_t) total;
	return RR_OK;
}

static void encode(const rr_meta_t *m, uint8_t *buf, size_t size)
{
	uint8_t *p = buf;

	rr_put_le32(p, RR_META_MAGIC);
	rr_put_le32(p + 4, RR_META_VERSION);
	rr_put_le32(p + 8, m->group_id);
	rr_put_le64(p + 12, m->term);
	rr_put_le64(p + 20, m->voted_for);
	rr_put_le64(p + 28, m->applied_index);
	rr_put_le64(p + 36, m->last_commit_time);
	rr_put_le32(p + 44, (uint32_t) m->topic_count);
	rr_put_le32(p + 48, m->topic_id_hwm);
	rr_put_le64(p + 52, m->members_index);
	p += RR_META_FIXED_BYTES;

	for (size_t i = 0; i < m->topic_count; i++) {
		const rr_meta_topic_t *t = &m->topics[i];

		rr_put_le32(p, t->topic_id);
		rr_put_le32(p + 4, t->partition_count);
		rr_put_le64(p + 8, t->next_seq);
		p += RR_META_TOPIC_BYTES;

		size_t name_len = strlen(t->name);

		p[0] = (uint8_t) name_len;
		p[1] = t->encrypted;
		p[2] = (uint8_t) t->ext_count;
		p[3] = 0;
		rr_put_le32(p + 4, t->max_message_bytes);
		rr_put_le64(p + 8, t->segment_bytes);
		rr_put_le32(p + 16, t->group_id);
		memcpy(p + RR_META_TOPIC_DEF_BYTES, t->name, name_len);
		p += RR_META_TOPIC_DEF_BYTES + name_len;

		for (size_t j = 0; j < t->ext_count; j++) {
			size_t n = strlen(t->exts[j].name);

			p[0] = t->exts[j].flags;
			p[1] = (uint8_t) n;
			rr_put_le32(p + 2, t->exts[j].blob_version);
			memcpy(p + 6, t->exts[j].name, n);
			p += 6 + n;
		}

		for (uint32_t j = 0; j < t->partition_count; j++) {
			rr_put_le64(p, t->next_offsets[j]);
			p += 8;
		}

		for (uint32_t j = 0; j < t->partition_count; j++) {
			rr_put_le64(p, t->active_bytes[j]);
			p += 8;
		}
	}

	rr_put_le32(p, (uint32_t) m->member_count);
	p += 4;

	for (size_t i = 0; i < m->member_count; i++) {
		const rr_meta_member_t *mb = &m->members[i];
		size_t host_len = strlen(mb->host);

		rr_put_le32(p, mb->id);
		p[4] = (uint8_t) ((mb->voting ? RR_META_MEMBER_VOTING : 0u) |
		                  (mb->read_only ? RR_META_MEMBER_READ_ONLY : 0u));
		p[5] = (uint8_t) host_len;
		rr_put_le16(p + 6, mb->port);
		memcpy(p + RR_META_MEMBER_BYTES, mb->host, host_len);
		p += RR_META_MEMBER_BYTES + host_len;
	}

	rr_put_le32(p, (uint32_t) m->setting_count);
	p += 4;

	for (size_t i = 0; i < m->setting_count; i++) {
		rr_put_le16(p, m->settings[i].key);
		rr_put_le64(p + 2, m->settings[i].value);
		p += RR_META_SETTING_BYTES;
	}

	rr_put_le64(p, m->acl_version);
	rr_put_le32(p + 8, (uint32_t) m->acl_count);
	p += RR_META_ACL_HEAD_BYTES;

	for (size_t i = 0; i < m->acl_count; i++) {
		const rr_acl_rule_t *r = &m->acl_rules[i];
		size_t plen = strlen(r->principal);
		size_t tlen = strlen(r->topic);

		p[0] = r->actions;
		p[1] = 0;
		rr_put_le16(p + 2, (uint16_t) plen);
		rr_put_le16(p + 4, (uint16_t) tlen);
		rr_put_le16(p + 6, 0);
		memcpy(p + RR_META_ACL_RULE_BYTES, r->principal, plen);
		memcpy(p + RR_META_ACL_RULE_BYTES + plen, r->topic, tlen);
		p += RR_META_ACL_RULE_BYTES + plen + tlen;
	}

	rr_put_le32(p, (uint32_t) m->prepared_count);
	p += 4;

	for (size_t i = 0; i < m->prepared_count; i++) {
		const rr_meta_prepared_t *r = &m->prepared[i];

		rr_put_le64(p, r->index);
		rr_put_le64(p + 8, r->producer_id);
		rr_put_le64(p + 16, r->txn_seq);
		rr_put_le64(p + 24, r->prepare_ts_us);
		rr_put_le32(p + 32, r->payload_len);
		rr_put_le32(p + 36, r->msg_count);
		memcpy(p + 40, r->owner, RR_PRINCIPAL_HASH_BYTES);
		p += RR_META_PREPARED_BYTES;
	}

	rr_put_le32(p, (uint32_t) m->decided_count);
	p += 4;

	for (size_t i = 0; i < m->decided_count; i++) {
		rr_put_le64(p, m->decided[i].index);
		rr_put_le64(p + 8, m->decided[i].decided_ts_us);
		p[16] = m->decided[i].outcome;
		memcpy(p + 17, m->decided[i].owner, RR_PRINCIPAL_HASH_BYTES);
		p += RR_META_DECIDED_BYTES;
	}

	p = encode_cursors(m->cursors, m->cursor_count, p);
	p = encode_cursors(m->local_cursors, m->local_cursor_count, p);
	p = encode_leases(m, p);

	for (size_t i = 0; i < m->topic_count; i++) {
		rr_put_le64(p, m->topics[i].first_seq);
		rr_put_le64(p + 8, m->topics[i].retention_ms);
		rr_put_le32(p + 16, m->topics[i].settings_version);
		rr_put_le32(p + 20, m->topics[i].ext_version);
		p += RR_META_TOPIC_RETENTION_BYTES;
	}

	rr_put_le64(p, m->join_floor);
	rr_put_le32(p + 8, m->group_id_hwm);
	rr_put_le32(p + 12, (uint32_t) m->group_count);
	p += RR_META_GROUPS_HEAD_BYTES;

	for (size_t i = 0; i < m->group_count; i++) {
		const rr_meta_group_t *g = &m->groups[i];
		size_t n = strlen(g->name);

		memset(p, 0, RR_META_GROUP_BYTES);
		rr_put_le32(p, g->id);
		p[4] = (uint8_t) n;
		p[5] = g->place.flags;
		p[6] = g->place.members.count;
		p[7] = (uint8_t) strlen(g->place.zone);
		p[8] = g->place.tag_count;
		rr_put_le32(p + 12, g->place.preferred_leader);
		rr_put_le64(p + 16, g->changed_index);
		memcpy(p + RR_META_GROUP_BYTES, g->name, n);
		p += RR_META_GROUP_BYTES + n;
		rr_group_place_tail_encode(&g->place, p);
		p += rr_group_place_tail_bytes(&g->place);
	}

	p[0] = m->applied_members.count;
	rr_group_members_encode(&m->applied_members, p + 1);
	p += 1u + (size_t) m->applied_members.count * RR_GROUP_MEMBER_BYTES;

	rr_put_le64(p, m->cert_version);
	rr_put_le32(p + 8, (uint32_t) m->cert_count);
	p += RR_META_CERTS_HEAD_BYTES;

	for (size_t i = 0; i < m->cert_count; i++) {
		rr_cert_row_encode(&m->certs[i], p);
		p += rr_cert_row_size(&m->certs[i]);
	}

	rr_put_le32(p, rr_crc32c(buf, size - RR_META_CRC_BYTES));
}

rr_status_t rr_meta_save(const char *dir, const rr_meta_t *m)
{
	char tmp[RR_META_DIR_MAX + 32];
	char dst[RR_META_DIR_MAX + 32];
	size_t size = 0;
	uint8_t *buf = NULL;
	rr_file_t f = {.fd = -1};

	if (m->topic_count > UINT32_MAX) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = rr_meta_path(tmp, sizeof(tmp), dir, RR_META_TMP_NAME);

	if (st == RR_OK) {
		st = rr_meta_path(dst, sizeof(dst), dir, RR_META_NAME);
	}

	if (st == RR_OK) {
		st = encoded_size(m, &size);
	}

	if (st != RR_OK) {
		return st;
	}

	buf = rr_alloc(RR_MEM_TXLOG, size);

	if (buf == NULL) {
		return RR_ERR_NOMEM;
	}

	encode(m, buf, size);

	st = rr_file_unlink(tmp);

	if (st != RR_OK && st != RR_ERR_NOT_FOUND) {
		goto cleanup;
	}

	st = rr_file_open(tmp, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f);

	if (st != RR_OK) {
		goto cleanup;
	}

	st = rr_file_pwrite(&f, buf, size, 0);

	if (st == RR_OK) {
		st = rr_file_sync(&f);
	}

	rr_file_close(&f);

	if (st == RR_OK) {
		st = rr_file_rename(tmp, dst);
	}

	if (st == RR_OK) {
		st = rr_dir_sync(dir);
	}

cleanup:
	if (st != RR_OK) {
		rr_file_unlink(tmp);
	}

	rr_free(buf);
	return st;
}
