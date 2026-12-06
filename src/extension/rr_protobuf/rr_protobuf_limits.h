/* SPDX-License-Identifier: AGPL-3.0-only */

#ifndef RR_PROTOBUF_LIMITS_H
#define RR_PROTOBUF_LIMITS_H

/* The limits of the schema language. See the limits table in extension-schema.md. */

#define RR_PB_MAX_FIELD_NUMBER 2047u
#define RR_PB_MAX_FIELDS 128u
#define RR_PB_MAX_ONEOFS 16u
#define RR_PB_MAX_ENUM_VALUES 256u
#define RR_PB_MAX_ENUM_NUMBER 65535u
#define RR_PB_MAX_NEST 16u
#define RR_PB_MAX_MESSAGES 256u
#define RR_PB_MAX_ENUMS 128u
#define RR_PB_MAX_VERSIONS 16u
#define RR_PB_MAX_BUNDLE_FILES 32u
#define RR_PB_MAX_BUNDLE_BYTES (256u * 1024u)
#define RR_PB_MAX_RETIRED 256u
#define RR_PB_MAX_BLOB_BYTES (4u * 1024u * 1024u)
#define RR_PB_MAX_NAME_BYTES 255u
#define RR_PB_MAX_NAME_PARTS 16u

#endif
