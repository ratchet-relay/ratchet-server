/* SPDX-License-Identifier: Apache-2.0 */

#include <stdio.h>
#include <string.h>

#include "client_conn_internal.h"
#include "ratchet/core/mem.h"
#include "ratchet/core/topic_name.h"

static int ext_name_ok(const char *name)
{
	if (name == NULL) {
		return 0;
	}

	size_t n = strnlen(name, RRC_EXT_NAME_MAX + 1u);

	return n != 0 && n <= RRC_EXT_NAME_MAX;
}

static int has_name(const rr_net_ext_names_t *list, const char *name)
{
	for (size_t i = 0; i < list->count; i++) {
		if (strcmp(list->name[i], name) == 0) {
			return 1;
		}
	}

	return 0;
}

static void add_name(rr_net_ext_names_t *list, const char *name)
{
	snprintf(list->name[list->count], sizeof(list->name[0]), "%s", name);
	list->count++;
}

rrc_status_t rrc_topic_options_new(rrc_topic_options_t **out)
{
	if (out == NULL) {
		return RRC_ERR_ARG;
	}

	*out = RR_NEW(RR_MEM_CLIENT, rrc_topic_options_t);
	return *out != NULL ? RRC_OK : RRC_ERR_NOMEM;
}

void rrc_topic_options_free(rrc_topic_options_t *opts)
{
	rr_free(opts);
}

rrc_status_t rrc_topic_options_set_partitions(rrc_topic_options_t *opts, uint32_t partitions)
{
	if (opts == NULL) {
		return RRC_ERR_ARG;
	}

	opts->partitions = partitions;
	return RRC_OK;
}

rrc_status_t rrc_topic_options_set_max_message_bytes(rrc_topic_options_t *opts, uint64_t bytes)
{
	if (opts == NULL) {
		return RRC_ERR_ARG;
	}

	opts->max_message_bytes = bytes;
	return RRC_OK;
}

rrc_status_t rrc_topic_options_set_segment_bytes(rrc_topic_options_t *opts, uint64_t bytes)
{
	if (opts == NULL) {
		return RRC_ERR_ARG;
	}

	opts->segment_bytes = bytes;
	return RRC_OK;
}

rrc_status_t rrc_topic_options_set_retention_ms(rrc_topic_options_t *opts, uint64_t retention_ms)
{
	if (opts == NULL) {
		return RRC_ERR_ARG;
	}

	opts->retention_ms = retention_ms;
	return RRC_OK;
}

rrc_status_t rrc_topic_options_set_encryption(rrc_topic_options_t *opts, uint8_t encryption)
{
	if (opts == NULL || encryption > RRC_ENC_OFF) {
		return RRC_ERR_ARG;
	}

	opts->encryption = encryption;
	return RRC_OK;
}

rrc_status_t rrc_topic_options_add_extension(rrc_topic_options_t *opts, const char *name)
{
	if (opts == NULL || !ext_name_ok(name) || opts->exts.count >= RRC_EXTS_MAX) {
		return RRC_ERR_ARG;
	}

	add_name(&opts->exts, name);
	return RRC_OK;
}

rrc_status_t rrc_topic_options_set_force(rrc_topic_options_t *opts, int force)
{
	if (opts == NULL) {
		return RRC_ERR_ARG;
	}

	opts->force = force != 0;
	return RRC_OK;
}

rrc_status_t rrc_topic_options_set_group(rrc_topic_options_t *opts, const char *group, int create)
{
	if (opts == NULL || (group == NULL && create != 0) ||
	    (group != NULL && !rr_topic_name_valid(group))) {
		return RRC_ERR_ARG;
	}

	snprintf(opts->group, sizeof(opts->group), "%s", group != NULL ? group : "");
	opts->create_group = create != 0;
	return RRC_OK;
}

rrc_status_t rrc_topic_change_new(rrc_topic_change_t **out)
{
	if (out == NULL) {
		return RRC_ERR_ARG;
	}

	*out = RR_NEW(RR_MEM_CLIENT, rrc_topic_change_t);
	return *out != NULL ? RRC_OK : RRC_ERR_NOMEM;
}

void rrc_topic_change_free(rrc_topic_change_t *change)
{
	rr_free(change);
}

rrc_status_t rrc_topic_change_set_expected_version(rrc_topic_change_t *change, uint32_t version)
{
	if (change == NULL || version == 0) {
		return RRC_ERR_ARG;
	}

	change->expected_version = version;
	return RRC_OK;
}

rrc_status_t rrc_topic_change_set_retention_ms(rrc_topic_change_t *change, uint64_t retention_ms)
{
	if (change == NULL) {
		return RRC_ERR_ARG;
	}

	change->retention_ms = retention_ms;
	change->mask |= RRC_ALTER_RETENTION;
	return RRC_OK;
}

rrc_status_t rrc_topic_change_set_max_message_bytes(rrc_topic_change_t *change, uint32_t bytes)
{
	if (change == NULL) {
		return RRC_ERR_ARG;
	}

	change->max_message_bytes = bytes;
	change->mask |= RRC_ALTER_MAX_MESSAGE;
	return RRC_OK;
}

rrc_status_t rrc_topic_change_set_segment_bytes(rrc_topic_change_t *change, uint64_t bytes)
{
	if (change == NULL) {
		return RRC_ERR_ARG;
	}

	change->segment_bytes = bytes;
	change->mask |= RRC_ALTER_SEGMENT;
	return RRC_OK;
}

rrc_status_t rrc_topic_ext_change_new(rrc_topic_ext_change_t **out)
{
	if (out == NULL) {
		return RRC_ERR_ARG;
	}

	*out = RR_NEW(RR_MEM_CLIENT, rrc_topic_ext_change_t);
	return *out != NULL ? RRC_OK : RRC_ERR_NOMEM;
}

void rrc_topic_ext_change_free(rrc_topic_ext_change_t *change)
{
	rr_free(change);
}

rrc_status_t rrc_topic_ext_change_set_expected_version(rrc_topic_ext_change_t *change,
                                                       uint32_t version)
{
	if (change == NULL || version == 0) {
		return RRC_ERR_ARG;
	}

	change->expected_version = version;
	return RRC_OK;
}

static rrc_status_t add_listed(rrc_topic_ext_change_t *change, rr_net_ext_names_t *list,
                               const char *name)
{
	if (!ext_name_ok(name) || list->count >= RRC_EXTS_MAX || has_name(&change->enable, name) ||
	    has_name(&change->disable, name)) {
		return RRC_ERR_ARG;
	}

	add_name(list, name);
	return RRC_OK;
}

rrc_status_t rrc_topic_ext_change_enable(rrc_topic_ext_change_t *change, const char *name)
{
	return change == NULL ? RRC_ERR_ARG : add_listed(change, &change->enable, name);
}

rrc_status_t rrc_topic_ext_change_disable(rrc_topic_ext_change_t *change, const char *name)
{
	return change == NULL ? RRC_ERR_ARG : add_listed(change, &change->disable, name);
}

rrc_status_t rrc_topic_ext_change_set_force(rrc_topic_ext_change_t *change, int force)
{
	if (change == NULL) {
		return RRC_ERR_ARG;
	}

	change->force = force != 0;
	return RRC_OK;
}
