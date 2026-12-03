#ifndef RR_CONFIG_PARSE_INTERNAL_H
#define RR_CONFIG_PARSE_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ratchet/config/config.h"
#include "ratchet/config/config_diff.h"
#include "ratchet/config/config_value.h"

/*
 * "host:port, host:port". An empty value gives no peers. A bad item, a host longer than
 * RR_NODE_HOST_MAX, a repeated address, a port outside 1 to 65535 or more than RR_PEERS_MAX items
 * is an error, and why gets the reason (why_cap bytes). out has room for RR_PEERS_MAX items and is
 * unspecified on an error.
 */
rr_status_t rr_config_parse_peers(const char *value, rr_peer_config_t *out, uint32_t *count,
                                  char *why, size_t why_cap);

/*
 * A label of letters, digits and . _ - , from 1 to max bytes. Used for a zone and for each tag.
 */
bool rr_config_label_valid(const char *label, size_t max);

/*
 * "a, b, c". An empty value gives no tags. A bad label, a repeat or more than RR_TAGS_MAX items is
 * an error and why gets the reason. out has room for RR_TAGS_MAX labels and is unspecified on an
 * error. It replaces the earlier value.
 */
rr_status_t rr_config_parse_tags(const char *value, char (*out)[RR_TAG_MAX + 1u], uint32_t *count,
                                 char *why, size_t why_cap);

/*
 * Add one extension: an absolute path, or a file name of letters, digits, ".", "_" and "-" that
 * does not start with "." and has no "..". A bad value, a repeat or more than RR_EXTENSIONS_MAX is
 * an error. out has room for RR_EXTENSIONS_MAX items.
 */
rr_status_t rr_config_add_extension(const char *value, rr_extension_config_t *out, uint32_t *count);

typedef enum rr_config_kind {
	RR_CFG_STR,
	RR_CFG_U16,
	RR_CFG_U32,
	RR_CFG_U64,
	RR_CFG_BOOL,
	RR_CFG_SIZE,
	RR_CFG_SIZE_U32,
	RR_CFG_SIZE_AUTO, /* a size above 0, or "auto" stored as 0 */
	RR_CFG_DURATION_MS,
	RR_CFG_FSYNC,
	RR_CFG_LOGLEVEL,
	RR_CFG_LOGFORMAT,
	RR_CFG_ROLE,     /* standalone, clustered or read_replica */
	RR_CFG_TAGS,     /* fills tags and tag_count of the global settings */
	RR_CFG_PEERS,    /* fills peers and peer_count of the global settings */
	RR_CFG_EXTENSION /* adds one item to extensions and extension_count */
} rr_config_kind_t;

typedef enum rr_config_target {
	RR_CFG_TARGET_GLOBAL,
	RR_CFG_TARGET_TOPIC_DEFAULTS
} rr_config_target_t;

/* One setting of the file: where its value goes and how to read it. */
typedef struct rr_config_key {
	const char *section;
	const char *name;
	rr_config_target_t target;
	rr_config_kind_t kind;
	size_t offset;
	size_t cap; /* buffer size of a string */
} rr_config_key_t;

bool rr_config_is_section(const char *name);
const rr_config_key_t *rr_config_find_key(const char *section, const char *name);
/*
 * Write the value into the global settings or the topic defaults of cfg. On an error why may get
 * a reason (why_cap bytes); it is "" when there is none.
 */
rr_status_t rr_config_set_value(const rr_config_key_t *key, rr_config_t *cfg, const char *value,
                                char *why, size_t why_cap);

/* Parse the text in place. On an error err gets a line number and a short reason. */
rr_status_t rr_config_parse_text(rr_config_t *cfg, char *text, char *err, size_t err_len);

/* Make every relative path absolute against base. */
rr_status_t rr_config_resolve_paths(rr_config_t *cfg, const char *base, char *err, size_t err_len);

#endif
