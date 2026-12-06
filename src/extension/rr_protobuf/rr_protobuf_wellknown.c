/* SPDX-License-Identifier: AGPL-3.0-only */

#include "rr_protobuf_compile_internal.h"

static const rr_pbc_wellknown_t files[RR_PBC_WELLKNOWN_MAX] = {
    {"google/protobuf/timestamp.proto",
     "syntax = \"proto3\";\n"
     "package google.protobuf;\n"
     "message Timestamp { int64 seconds = 1; int32 nanos = 2; }\n"},
    {"google/protobuf/duration.proto",
     "syntax = \"proto3\";\n"
     "package google.protobuf;\n"
     "message Duration { int64 seconds = 1; int32 nanos = 2; }\n"},
    {"google/protobuf/empty.proto", "syntax = \"proto3\";\n"
                                    "package google.protobuf;\n"
                                    "message Empty {}\n"},
    {"google/protobuf/any.proto", "syntax = \"proto3\";\n"
                                  "package google.protobuf;\n"
                                  "message Any { string type_url = 1; bytes value = 2; }\n"},
};

size_t rr_pbc_wellknown_count(void)
{
	return RR_PBC_WELLKNOWN_MAX;
}

const rr_pbc_wellknown_t *rr_pbc_wellknown_get(size_t i)
{
	return i < RR_PBC_WELLKNOWN_MAX ? &files[i] : NULL;
}
