/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ratchet/abi/ext.h"
#include "ratchet/abi/hooks.h"
#include "rr_protobuf_blob.h"
#include "rr_protobuf_topics.h"

#define CHECK(c)                                                                                   \
	do {                                                                                           \
		if (!(c)) {                                                                                \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                            \
			return 1;                                                                              \
		}                                                                                          \
	} while (0)

#define HEAD "syntax = \"proto3\";\n"

static const char *const V_A = HEAD "message R { int32 a = 1; }\n";
static const char *const V_AB = HEAD "message R { int32 a = 1; string b = 2; }\n";
static const char *const V_STR = HEAD "message R { string a = 1; }\n";
static const char *const V_BAD = HEAD "message R { int32 a = ; }\n";
static const char *const V_NEST = HEAD "message R { M m = 3; }\nmessage M { int32 x = 1; }\n";

typedef struct {
	rr_pb_source_t file[4];
	rr_pb_ver_t ver[4];
	rr_pb_blob_t blob;
	uint8_t bytes[4096];
	size_t len;
} blob_buf_t;

static void put(blob_buf_t *b, size_t i, uint8_t state, const char *text)
{
	b->file[i].path.text = "r.proto";
	b->file[i].path.len = 7;
	b->file[i].text.text = text;
	b->file[i].text.len = strlen(text);
	b->ver[i].number = (uint32_t) i + 1u;
	b->ver[i].state = state;
	b->ver[i].root.text = "R";
	b->ver[i].root.len = 1;
	b->ver[i].files = &b->file[i];
	b->ver[i].file_count = 1;
}

static void seal_blob(blob_buf_t *b, size_t count)
{
	b->blob.versions = b->ver;
	b->blob.count = (uint32_t) count;
	b->blob.next_version = (uint32_t) count + 1u;
	b->len = rr_pb_blob_encode(&b->blob, b->bytes, sizeof(b->bytes));
}

static int tell(const char *topic, uint32_t id, int enabled, const blob_buf_t *b, size_t cut)
{
	rr_ext_topic_change_event_t ev = {0};

	ev.size = sizeof(ev);
	ev.topic_id = id;
	ev.topic = topic;
	ev.ext = "rr_protobuf";
	ev.now_enabled = enabled ? 1u : 0u;
	ev.was_enabled = 1;

	if (b != NULL) {
		ev.blob_changed = 1;
		ev.blob_bytes = (uint32_t) (b->len - cut);
		ev.blob = b->bytes;
	}

	return rr_hooks_on_topic_ext_changed(&ev);
}

static int test_topics(void)
{
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec = {EXT_PROTOBUF};
	static blob_buf_t good;
	static blob_buf_t clash;
	static blob_buf_t broken;
	rr_ext_drop_event_t drop = {0};

	CHECK(rr_ext_load(&spec, 1, NULL, &m) == RR_OK && m != NULL);

	/* A topic with no blob gets a state with no version. */
	CHECK(tell("orders", 1, 1, NULL, 0) == 0);

	/* A good blob, twice. A stored retired version is not compiled. */
	put(&good, 0, RR_PB_VS_RETIRED, V_BAD);
	put(&good, 1, RR_PB_VS_ACTIVE, V_A);
	put(&good, 2, RR_PB_VS_DEPRECATED, V_AB);
	seal_blob(&good, 3);
	CHECK(good.len > 0);
	CHECK(tell("orders", 1, 1, &good, 0) == 0 && tell("orders", 1, 1, &good, 0) == 0);

	/* A blob that is cut short does not decode. */
	CHECK(tell("orders", 1, 1, &good, 1) == RR_PB_EXT_CORRUPT);

	/* Two accepted versions that disagree on the type of a field. */
	put(&clash, 0, RR_PB_VS_ACTIVE, V_A);
	put(&clash, 1, RR_PB_VS_ACTIVE, V_STR);
	seal_blob(&clash, 2);
	CHECK(tell("orders", 1, 1, &clash, 0) == RR_PB_EXT_COMPAT);

	/* A stored version that does not compile. */
	put(&broken, 0, RR_PB_VS_ACTIVE, V_BAD);
	seal_blob(&broken, 1);
	CHECK(tell("orders", 1, 1, &broken, 0) == RR_PB_EXT_COMPILE);

	/* Another topic is its own. Disable, drop, and enable again. */
	CHECK(tell("billing", 2, 1, &good, 0) == 0);
	CHECK(tell("orders", 1, 0, NULL, 0) == 0);
	drop.size = sizeof(drop);
	drop.topic_id = 2;
	rr_hooks_after_drop(&drop, 0, rr_hooks_ext_bit("rr_protobuf"));
	CHECK(tell("billing", 2, 1, &good, 0) == 0);
	CHECK(tell("orders", 1, 1, &good, 0) == 0);

	rr_ext_unload(m);
	return 0;
}

static int judge(const char *topic, const uint8_t *value, size_t len, rr_ext_verdict_t *verdict)
{
	rr_ext_validate_event_t ev = {0};

	ev.size = sizeof(ev);
	ev.topic = topic;
	ev.value = len != 0 ? value : NULL;
	ev.value_bytes = (uint32_t) len;
	return rr_hooks_validate_publish(&ev, rr_hooks_ext_bit("rr_protobuf"), verdict);
}

/* The hook stamps the version number of the newest accepted version that fits, or rejects. */
static int test_validate(void)
{
	static const uint8_t only_a[] = {0x08, 0x01};
	static const uint8_t uses_b[] = {0x08, 0x01, 0x12, 0x01, 'x'};
	static const uint8_t unknown[] = {0x48, 0x01};
	static const uint8_t inner_unknown[] = {0x1a, 0x02, 0x10, 0x01};
	rr_ext_manager_t *m = NULL;
	rr_ext_spec_t spec = {EXT_PROTOBUF};
	static blob_buf_t two;
	static blob_buf_t nest;
	rr_ext_verdict_t vd;

	CHECK(rr_ext_load(&spec, 1, NULL, &m) == RR_OK && m != NULL);

	/* No state, then a state with no version: both reject with NO_VERSION (10). */
	CHECK(judge("orders", only_a, sizeof(only_a), &vd) == RR_EXT_REJECT && vd.code == 10);
	CHECK(tell("orders", 1, 1, NULL, 0) == 0);
	CHECK(judge("orders", only_a, sizeof(only_a), &vd) == RR_EXT_REJECT && vd.code == 10);
	CHECK(strstr(vd.text, "no schema version") != NULL);

	/* The first version is retired: the stamp is the number of the second, not its slot. */
	put(&two, 0, RR_PB_VS_RETIRED, V_A);
	put(&two, 1, RR_PB_VS_ACTIVE, V_AB);
	seal_blob(&two, 2);
	CHECK(tell("orders", 1, 1, &two, 0) == 0);
	CHECK(judge("orders", only_a, sizeof(only_a), &vd) == RR_EXT_CONTINUE && vd.payload_tag == 2);
	CHECK(judge("orders", uses_b, sizeof(uses_b), &vd) == RR_EXT_CONTINUE && vd.payload_tag == 2);
	CHECK(judge("orders", NULL, 0, &vd) == RR_EXT_CONTINUE && vd.payload_tag == 2);

	/* A violation: the code, and a text with numbers and no payload. */
	CHECK(judge("orders", unknown, sizeof(unknown), &vd) == RR_EXT_REJECT && vd.code == 2);
	CHECK(strcmp(vd.text, "unknown field 9, offset 1") == 0);
	CHECK(strcmp(vd.ext, "rr_protobuf") == 0);

	/* Both versions accepted: a message that only the older one knows is stamped with it. */
	put(&two, 0, RR_PB_VS_DEPRECATED, V_A);
	seal_blob(&two, 2);
	CHECK(tell("orders", 1, 1, &two, 0) == 0);
	CHECK(judge("orders", only_a, sizeof(only_a), &vd) == RR_EXT_CONTINUE && vd.payload_tag == 2);

	/* The path of a violation inside a nested message. */
	put(&nest, 0, RR_PB_VS_ACTIVE, V_NEST);
	seal_blob(&nest, 1);
	CHECK(tell("nested", 3, 1, &nest, 0) == 0);
	CHECK(judge("nested", inner_unknown, sizeof(inner_unknown), &vd) == RR_EXT_REJECT);
	CHECK(vd.code == 2 && strcmp(vd.text, "unknown field 2 at path 3, offset 3") == 0);

	/* A failed change keeps the old state, and a disabled topic has none. */
	CHECK(tell("orders", 1, 1, &two, 1) == RR_PB_EXT_CORRUPT);
	CHECK(judge("orders", only_a, sizeof(only_a), &vd) == RR_EXT_CONTINUE && vd.payload_tag == 2);
	CHECK(tell("orders", 1, 0, NULL, 0) == 0);
	CHECK(judge("orders", only_a, sizeof(only_a), &vd) == RR_EXT_REJECT && vd.code == 10);

	rr_ext_unload(m);
	return 0;
}

int main(void)
{
	return test_topics() != 0 || test_validate() != 0;
}
