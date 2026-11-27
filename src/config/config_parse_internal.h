#ifndef RR_CONFIG_PARSE_INTERNAL_H
#define RR_CONFIG_PARSE_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "config/config.h"

rr_status_t rr_config_parse_u64(const char *s, uint64_t *out);
/* Plain bytes, or a number with the suffix KB, MB, GB or TB. */
rr_status_t rr_config_parse_size(const char *s, uint64_t *out);
/* A number with the unit ms, s, m, h or d. A bare number is rejected. */
rr_status_t rr_config_parse_duration_ms(const char *s, uint64_t *out);
rr_status_t rr_config_parse_bool(const char *s, bool *out);
/*
 * "id=host:port, id=host:port". An empty value gives no peers. A bad item, a repeated id, an id
 * outside 1 to INT32_MAX, a port outside 1 to 65535 or more than RR_PEERS_MAX items is an error.
 * out has room for RR_PEERS_MAX items and is unspecified on an error.
 */
rr_status_t rr_config_parse_peers(const char *value, rr_peer_config_t *out, uint32_t *count);

/*
 * "<64 hex digits> <absolute path>, ...". The digits are lower case. An empty value gives no
 * extensions. A bad item, a repeated path or more than RR_EXTENSIONS_MAX items is an error.
 */
rr_status_t rr_config_parse_extensions(const char *value, rr_extension_config_t *out,
                                       uint32_t *count);

typedef enum rr_config_kind {
	RR_CFG_STR,
	RR_CFG_U16,
	RR_CFG_U32,
	RR_CFG_U64,
	RR_CFG_BOOL,
	RR_CFG_SIZE,
	RR_CFG_SIZE_U32,
	RR_CFG_DURATION_MS,
	RR_CFG_FSYNC,
	RR_CFG_LOGLEVEL,
	RR_CFG_LOGFORMAT,
	RR_CFG_PEERS,     /* fills peers and peer_count of the global settings */
	RR_CFG_EXTENSIONS /* fills extensions and extension_count */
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
/* Write the value into the global settings or the topic defaults of cfg. */
rr_status_t rr_config_set_value(const rr_config_key_t *key, rr_config_t *cfg, const char *value);

/* Parse the text in place. On an error err gets a line number and a short reason. */
rr_status_t rr_config_parse_text(rr_config_t *cfg, char *text, char *err, size_t err_len);

/* Make every relative path absolute against base. */
rr_status_t rr_config_resolve_paths(rr_config_t *cfg, const char *base, char *err, size_t err_len);

#endif
