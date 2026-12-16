/* SPDX-License-Identifier: AGPL-3.0-only */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ratchet/core/endian.h"
#include "ratchet/core/mem.h"
#include "ratchet/crypto/crypto.h"
#include "ratchet/format/crc32c.h"
#include "ratchet/format/file_header.h"
#include "ratchet/platform/file.h"
#include "ratchet/storage/idindex.h"
#include "ratchet/storage/segment_files.h"

#define ENTRY_BYTES 24u
#define PAGE_DATA (RR_IDINDEX_PAGE_ENTRIES * ENTRY_BYTES)
#define UNIT_OVER (RR_AEAD_NONCE_BYTES + RR_AEAD_TAG_BYTES)
#define PAGE_STORED (PAGE_DATA + UNIT_OVER)
#define META_BYTES 64u
#define PAYLOAD_OFF (RR_FILE_HEADER_BYTES + META_BYTES)
#define BLOOM_BITS_PER_ID 10u
#define BLOOM_K 7u
#define BLOOM_MAX_BYTES (1u << 30)
#define KIND_PAGE 'P'
#define KIND_FENCE 'F'
#define KIND_BLOOM 'B'

/* Meta, little endian: count, min seq, max seq, pages, bloom bytes, bloom k, fence bytes, CRC. */
#define M_COUNT 0
#define M_MIN 8
#define M_MAX 16
#define M_PAGES 24
#define M_BLOOM 28
#define M_K 32
#define M_FENCE 36
#define M_CRC 40

struct rr_idindex {
	char *path; /* the file is opened for each page read, so a handle holds no descriptor */
	rr_aead_t *aead;
	uint64_t count;
	uint64_t min_seq;
	uint64_t max_seq;
	uint32_t pages;
	uint32_t partition;
	uint64_t base_offset;
	uint32_t bloom_bytes;
	uint32_t bloom_k;
	uint8_t *fences; /* the first id of each page */
	uint8_t *bloom;
	uint8_t *page;  /* PAGE_STORED bytes to read into */
	uint8_t *plain; /* PAGE_DATA bytes opened */
};

static uint64_t hash_a(const uint8_t *id)
{
	uint64_t h = 1469598103934665603ull;

	for (size_t i = 0; i < RR_IDEM_KEY_BYTES; i++) {
		h = (h ^ id[i]) * 1099511628211ull;
	}

	return h;
}

static uint64_t hash_b(const uint8_t *id)
{
	uint64_t h = 0x9e3779b97f4a7c15ull;

	for (size_t i = RR_IDEM_KEY_BYTES; i > 0; i--) {
		h = (h ^ id[i - 1]) * 0xff51afd7ed558ccdull;
		h ^= h >> 29;
	}

	return h | 1u;
}

static void bloom_add(uint8_t *bloom, uint64_t bits, uint32_t k, const uint8_t *id)
{
	uint64_t a = hash_a(id);
	uint64_t b = hash_b(id);

	for (uint32_t i = 0; i < k; i++) {
		uint64_t bit = (a + i * b) % bits;

		bloom[bit / 8u] = (uint8_t) (bloom[bit / 8u] | (1u << (bit % 8u)));
	}
}

static bool bloom_test(const uint8_t *bloom, uint64_t bits, uint32_t k, const uint8_t *id)
{
	uint64_t a = hash_a(id);
	uint64_t b = hash_b(id);

	for (uint32_t i = 0; i < k; i++) {
		uint64_t bit = (a + i * b) % bits;

		if ((bloom[bit / 8u] & (1u << (bit % 8u))) == 0) {
			return false;
		}
	}

	return true;
}

static void make_aad(uint8_t aad[5], char kind, uint32_t pos)
{
	aad[0] = (uint8_t) kind;
	rr_put_le32(aad + 1, pos);
}

/* out holds nonce, the data, then the tag: len + UNIT_OVER bytes. */
static rr_status_t seal_unit(rr_aead_t *aead, char kind, uint32_t pos, const uint8_t *data,
                             size_t len, uint8_t *out)
{
	uint8_t *tag = out + RR_AEAD_NONCE_BYTES + len;

	if (aead == NULL) {
		memset(out, 0, RR_AEAD_NONCE_BYTES);
		memcpy(out + RR_AEAD_NONCE_BYTES, data, len);
		memset(tag, 0, RR_AEAD_TAG_BYTES);
		rr_put_le32(tag, rr_crc32c(data, len));
		return RR_OK;
	}

	uint8_t aad[5];
	rr_status_t st = rr_crypto_random(out, RR_AEAD_NONCE_BYTES);

	make_aad(aad, kind, pos);

	if (st != RR_OK) {
		return st;
	}

	return rr_aead_seal(aead, out, aad, sizeof(aad), data, len, out + RR_AEAD_NONCE_BYTES, tag);
}

static rr_status_t open_unit(rr_aead_t *aead, char kind, uint32_t pos, const uint8_t *in,
                             size_t len, uint8_t *out)
{
	const uint8_t *tag = in + RR_AEAD_NONCE_BYTES + len;

	if (aead == NULL) {
		static const uint8_t zero[RR_AEAD_TAG_BYTES] = {0};

		memcpy(out, in + RR_AEAD_NONCE_BYTES, len);

		if (rr_get_le32(tag) != rr_crc32c(out, len) ||
		    memcmp(tag + 4, zero, RR_AEAD_TAG_BYTES - 4u) != 0 ||
		    memcmp(in, zero, RR_AEAD_NONCE_BYTES) != 0) {
			return RR_ERR_CORRUPT;
		}

		return RR_OK;
	}

	uint8_t aad[5];

	make_aad(aad, kind, pos);
	return rr_aead_open(aead, in, aad, sizeof(aad), in + RR_AEAD_NONCE_BYTES, len, tag, out);
}

static int entry_cmp(const void *pa, const void *pb)
{
	return memcmp(((const rr_idindex_entry_t *) pa)->id, ((const rr_idindex_entry_t *) pb)->id,
	              RR_IDEM_KEY_BYTES);
}

static uint32_t page_count(size_t n)
{
	return (uint32_t) ((n + RR_IDINDEX_PAGE_ENTRIES - 1u) / RR_IDINDEX_PAGE_ENTRIES);
}

/* The Bloom filter size in bytes for n ids. */
static uint32_t bloom_size(size_t n)
{
	uint64_t bits = (uint64_t) n * BLOOM_BITS_PER_ID;
	uint64_t bytes = (bits + 7u) / 8u;

	return (uint32_t) (bytes < 8u ? 8u : bytes);
}

static void encode_meta(uint8_t meta[META_BYTES], uint64_t count, uint64_t min_seq,
                        uint64_t max_seq, uint32_t pages, uint32_t bloom_bytes)
{
	memset(meta, 0, META_BYTES);
	rr_put_le64(meta + M_COUNT, count);
	rr_put_le64(meta + M_MIN, min_seq);
	rr_put_le64(meta + M_MAX, max_seq);
	rr_put_le32(meta + M_PAGES, pages);
	rr_put_le32(meta + M_BLOOM, bloom_bytes);
	rr_put_le32(meta + M_K, BLOOM_K);
	rr_put_le32(meta + M_FENCE, pages * RR_IDEM_KEY_BYTES);
	rr_put_le32(meta + M_CRC, rr_crc32c(meta, M_CRC));
}

static rr_status_t write_pages(const rr_file_t *f, rr_aead_t *aead, const rr_idindex_entry_t *e,
                               size_t n, uint32_t pages, uint8_t *fences, uint8_t *bloom,
                               uint64_t bloom_bits)
{
	uint8_t plain[PAGE_DATA];
	uint8_t stored[PAGE_STORED];

	for (uint32_t p = 0; p < pages; p++) {
		size_t first = (size_t) p * RR_IDINDEX_PAGE_ENTRIES;
		size_t cnt = n - first < RR_IDINDEX_PAGE_ENTRIES ? n - first : RR_IDINDEX_PAGE_ENTRIES;

		memset(plain, 0, sizeof(plain));

		for (size_t i = 0; i < cnt; i++) {
			memcpy(plain + i * ENTRY_BYTES, e[first + i].id, RR_IDEM_KEY_BYTES);
			rr_put_le64(plain + i * ENTRY_BYTES + RR_IDEM_KEY_BYTES, e[first + i].seq);
			bloom_add(bloom, bloom_bits, BLOOM_K, e[first + i].id);
		}

		memcpy(fences + (size_t) p * RR_IDEM_KEY_BYTES, e[first].id, RR_IDEM_KEY_BYTES);

		rr_status_t st = seal_unit(aead, KIND_PAGE, p, plain, sizeof(plain), stored);

		if (st == RR_OK) {
			st =
			    rr_file_pwrite(f, stored, sizeof(stored), PAYLOAD_OFF + (uint64_t) p * PAGE_STORED);
		}

		if (st != RR_OK) {
			return st;
		}
	}

	return RR_OK;
}

/* Write the fence and Bloom blobs after the pages, then the header and the meta. */
static rr_status_t write_tail(const rr_file_t *f, rr_aead_t *aead, uint32_t pages,
                              const uint8_t *fences, const uint8_t *bloom, uint32_t bloom_bytes)
{
	size_t fence_len = (size_t) pages * RR_IDEM_KEY_BYTES;
	uint64_t off = PAYLOAD_OFF + (uint64_t) pages * PAGE_STORED;
	uint8_t *buf =
	    rr_alloc(RR_MEM_INDEX, (fence_len > bloom_bytes ? fence_len : bloom_bytes) + UNIT_OVER);
	rr_status_t st = buf == NULL ? RR_ERR_NOMEM : RR_OK;

	if (st == RR_OK && fence_len > 0) {
		st = seal_unit(aead, KIND_FENCE, 0, fences, fence_len, buf);

		if (st == RR_OK) {
			st = rr_file_pwrite(f, buf, fence_len + UNIT_OVER, off);
		}
	}

	if (st == RR_OK) {
		st = seal_unit(aead, KIND_BLOOM, 0, bloom, bloom_bytes, buf);

		if (st == RR_OK) {
			st = rr_file_pwrite(f, buf, bloom_bytes + UNIT_OVER,
			                    off + (fence_len > 0 ? fence_len + UNIT_OVER : 0));
		}
	}

	rr_free(buf);
	return st;
}

rr_status_t rr_idindex_write(const rr_idindex_config_t *cfg, rr_idindex_entry_t *entries, size_t n)
{
	char tmp[1024];
	uint8_t hdr[RR_FILE_HEADER_BYTES];
	uint8_t meta[META_BYTES];
	uint8_t dek[RR_KEY_BYTES];
	rr_file_header_t h = {0};
	rr_aead_t *aead = NULL;
	rr_file_t f = {.fd = -1};
	uint8_t *fences = NULL;
	uint8_t *bloom = NULL;
	uint32_t pages = page_count(n);
	uint32_t bloom_bytes = bloom_size(n);
	uint64_t min_seq = UINT64_MAX;
	uint64_t max_seq = 0;
	rr_status_t st = RR_OK;
	int n_tmp = snprintf(tmp, sizeof(tmp), "%s.tmp", cfg->path);

	if (n_tmp < 0 || (size_t) n_tmp >= sizeof(tmp) || (n > 0 && entries == NULL)) {
		return RR_ERR_INVALID;
	}

	if (n > 1) {
		qsort(entries, n, sizeof(entries[0]), entry_cmp);
	}

	for (size_t i = 0; i < n; i++) {
		if (i > 0 && memcmp(entries[i - 1].id, entries[i].id, RR_IDEM_KEY_BYTES) == 0) {
			return RR_ERR_INVALID;
		}

		min_seq = entries[i].seq < min_seq ? entries[i].seq : min_seq;
		max_seq = entries[i].seq > max_seq ? entries[i].seq : max_seq;
	}

	if (n == 0) {
		min_seq = 0;
	}

	h.type = RR_FILE_TYPE_IDINDEX;
	h.group_id = cfg->group_id;
	h.file_id = cfg->partition;
	h.base_offset = cfg->base_offset;
	h.partition_map_version = 1;
	h.topic_id = cfg->topic_id;

	if (cfg->kek != NULL) {
		st = rr_crypto_random(dek, sizeof(dek));

		if (st == RR_OK) {
			st = rr_crypto_wrap_key(cfg->kek, dek, h.wrapped_dek);
		}

		if (st == RR_OK) {
			st = rr_aead_create(dek, &aead);
		}

		h.flags = RR_FILE_FLAG_ENCRYPTED;
		rr_crypto_cleanse(dek, sizeof(dek));
	}

	fences = rr_alloc(RR_MEM_INDEX, (size_t) pages * RR_IDEM_KEY_BYTES + 1u);
	bloom = rr_zalloc(RR_MEM_INDEX, bloom_bytes, 1);

	if (st == RR_OK && (fences == NULL || bloom == NULL)) {
		st = RR_ERR_NOMEM;
	}

	if (st == RR_OK) {
		(void) rr_file_unlink(tmp);
		st = rr_file_open(tmp, RR_FILE_WRITE | RR_FILE_CREATE | RR_FILE_EXCL, &f);
	}

	if (st == RR_OK) {
		st = write_pages(&f, aead, entries, n, pages, fences, bloom, (uint64_t) bloom_bytes * 8u);
	}

	if (st == RR_OK) {
		st = write_tail(&f, aead, pages, fences, bloom, bloom_bytes);
	}

	if (st == RR_OK) {
		rr_file_header_encode(&h, hdr);
		encode_meta(meta, n, min_seq, max_seq, pages, bloom_bytes);
		st = rr_file_pwrite(&f, hdr, sizeof(hdr), 0);
	}

	if (st == RR_OK) {
		st = rr_file_pwrite(&f, meta, sizeof(meta), RR_FILE_HEADER_BYTES);
	}

	if (st == RR_OK) {
		st = rr_file_sync(&f);
	}

	if (f.fd >= 0) {
		rr_file_close(&f);
	}

	if (st == RR_OK) {
		st = rr_file_rename(tmp, cfg->path);
	}

	if (st != RR_OK) {
		(void) rr_file_unlink(tmp);
	}

	rr_aead_destroy(aead);
	rr_free(fences);
	rr_free(bloom);
	return st;
}

static void free_index(rr_idindex_t *ix)
{
	rr_free(ix->path);
	rr_aead_destroy(ix->aead);
	rr_free(ix->fences);
	rr_free(ix->bloom);
	rr_free(ix->page);
	rr_free(ix->plain);
	rr_free(ix);
}

/* Read and open one blob that starts at off. */
static rr_status_t read_blob(rr_idindex_t *ix, const rr_file_t *f, char kind, uint64_t off,
                             size_t len, uint8_t *out)
{
	uint8_t *buf = rr_alloc(RR_MEM_INDEX, len + UNIT_OVER);
	size_t got = 0;
	rr_status_t st = buf == NULL ? RR_ERR_NOMEM : rr_file_pread(f, buf, len + UNIT_OVER, off, &got);

	if (st == RR_OK && got != len + UNIT_OVER) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = open_unit(ix->aead, kind, 0, buf, len, out);
	}

	rr_free(buf);
	return st;
}

static rr_status_t load_meta(rr_idindex_t *ix, const uint8_t *meta, uint64_t file_size)
{
	if (rr_get_le32(meta + M_CRC) != rr_crc32c(meta, M_CRC)) {
		return RR_ERR_CORRUPT;
	}

	ix->count = rr_get_le64(meta + M_COUNT);
	ix->min_seq = rr_get_le64(meta + M_MIN);
	ix->max_seq = rr_get_le64(meta + M_MAX);
	ix->pages = rr_get_le32(meta + M_PAGES);
	ix->bloom_bytes = rr_get_le32(meta + M_BLOOM);
	ix->bloom_k = rr_get_le32(meta + M_K);

	uint64_t fence_len = (uint64_t) ix->pages * RR_IDEM_KEY_BYTES;
	uint64_t cap = (uint64_t) ix->pages * RR_IDINDEX_PAGE_ENTRIES;

	if (ix->bloom_bytes < 8u || ix->bloom_bytes > BLOOM_MAX_BYTES || ix->bloom_k == 0 ||
	    ix->bloom_k > 16u || rr_get_le32(meta + M_FENCE) != fence_len || ix->count > cap ||
	    (ix->pages > 0 && ix->count + RR_IDINDEX_PAGE_ENTRIES <= cap) ||
	    (ix->pages == 0 && ix->count != 0)) {
		return RR_ERR_CORRUPT;
	}

	uint64_t want = PAYLOAD_OFF + (uint64_t) ix->pages * PAGE_STORED +
	                (ix->pages > 0 ? fence_len + UNIT_OVER : 0) + ix->bloom_bytes + UNIT_OVER;

	return want == file_size ? RR_OK : RR_ERR_CORRUPT;
}

rr_status_t rr_idindex_open(const char *path, const uint8_t *kek, rr_idindex_t **out)
{
	uint8_t head[PAYLOAD_OFF];
	rr_file_header_t h;
	uint64_t size = 0;
	size_t got = 0;
	rr_file_t file = {.fd = -1};
	rr_idindex_t *ix = RR_NEW(RR_MEM_INDEX, rr_idindex_t);

	if (ix == NULL) {
		return RR_ERR_NOMEM;
	}

	rr_status_t st = rr_file_open(path, RR_FILE_READ, &file);

	if (st == RR_OK) {
		ix->path = rr_alloc(RR_MEM_INDEX, strlen(path) + 1u);
		st = ix->path == NULL ? RR_ERR_NOMEM : RR_OK;
	}

	if (st == RR_OK) {
		memcpy(ix->path, path, strlen(path) + 1u);
		st = rr_file_size(&file, &size);
	}

	if (st == RR_OK) {
		st = rr_file_pread(&file, head, sizeof(head), 0, &got);
	}

	if (st == RR_OK && got != sizeof(head)) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = rr_file_header_decode(head, &h);
	}

	if (st == RR_OK && h.type != RR_FILE_TYPE_IDINDEX) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		ix->partition = h.file_id;
		ix->base_offset = h.base_offset;
		st = load_meta(ix, head + RR_FILE_HEADER_BYTES, size);
	}

	if (st == RR_OK && (h.flags & RR_FILE_FLAG_ENCRYPTED) != 0) {
		uint8_t dek[RR_KEY_BYTES];

		st = kek == NULL ? RR_ERR_CRYPTO : rr_crypto_unwrap_key(kek, h.wrapped_dek, dek);

		if (st == RR_OK) {
			st = rr_aead_create(dek, &ix->aead);
		}

		rr_crypto_cleanse(dek, sizeof(dek));
	}

	if (st == RR_OK) {
		ix->fences = rr_alloc(RR_MEM_INDEX, (size_t) ix->pages * RR_IDEM_KEY_BYTES + 1u);
		ix->bloom = rr_alloc(RR_MEM_INDEX, ix->bloom_bytes);
		ix->page = rr_alloc(RR_MEM_INDEX, PAGE_STORED);
		ix->plain = rr_alloc(RR_MEM_INDEX, PAGE_DATA);
		st = ix->fences == NULL || ix->bloom == NULL || ix->page == NULL || ix->plain == NULL
		         ? RR_ERR_NOMEM
		         : RR_OK;
	}

	uint64_t fence_off = PAYLOAD_OFF + (uint64_t) ix->pages * PAGE_STORED;
	uint64_t fence_len = (uint64_t) ix->pages * RR_IDEM_KEY_BYTES;

	if (st == RR_OK && ix->pages > 0) {
		st = read_blob(ix, &file, KIND_FENCE, fence_off, (size_t) fence_len, ix->fences);
	}

	if (st == RR_OK) {
		st = read_blob(ix, &file, KIND_BLOOM,
		               fence_off + (ix->pages > 0 ? fence_len + UNIT_OVER : 0), ix->bloom_bytes,
		               ix->bloom);
	}

	if (file.fd >= 0) {
		rr_file_close(&file);
	}

	if (st != RR_OK) {
		free_index(ix);
		return st;
	}

	*out = ix;
	return RR_OK;
}

rr_status_t rr_idindex_find(rr_idindex_t *ix, const uint8_t *id, uint64_t *seq, bool *found)
{
	*found = false;

	if (ix->count == 0 ||
	    !bloom_test(ix->bloom, (uint64_t) ix->bloom_bytes * 8u, ix->bloom_k, id)) {
		return RR_OK;
	}

	/* The last page whose first id is at or below the id. */
	uint32_t lo = 0;
	uint32_t hi = ix->pages;

	while (hi - lo > 1u) {
		uint32_t mid = lo + (hi - lo) / 2u;

		if (memcmp(ix->fences + (size_t) mid * RR_IDEM_KEY_BYTES, id, RR_IDEM_KEY_BYTES) <= 0) {
			lo = mid;
		} else {
			hi = mid;
		}
	}

	if (memcmp(ix->fences + (size_t) lo * RR_IDEM_KEY_BYTES, id, RR_IDEM_KEY_BYTES) > 0) {
		return RR_OK;
	}

	size_t got = 0;
	rr_file_t file = {.fd = -1};
	rr_status_t st = rr_file_open(ix->path, RR_FILE_READ, &file);

	if (st == RR_OK) {
		st = rr_file_pread(&file, ix->page, PAGE_STORED, PAYLOAD_OFF + (uint64_t) lo * PAGE_STORED,
		                   &got);
		rr_file_close(&file);
	}

	if (st == RR_OK && got != PAGE_STORED) {
		st = RR_ERR_CORRUPT;
	}

	if (st == RR_OK) {
		st = open_unit(ix->aead, KIND_PAGE, lo, ix->page, PAGE_DATA, ix->plain);
	}

	if (st != RR_OK) {
		return st;
	}

	uint64_t first = (uint64_t) lo * RR_IDINDEX_PAGE_ENTRIES;
	uint64_t cnt =
	    ix->count - first < RR_IDINDEX_PAGE_ENTRIES ? ix->count - first : RR_IDINDEX_PAGE_ENTRIES;
	uint64_t a = 0;
	uint64_t b = cnt;

	while (a < b) {
		uint64_t mid = a + (b - a) / 2u;
		int c = memcmp(ix->plain + mid * ENTRY_BYTES, id, RR_IDEM_KEY_BYTES);

		if (c == 0) {
			*seq = rr_get_le64(ix->plain + mid * ENTRY_BYTES + RR_IDEM_KEY_BYTES);
			*found = true;
			return RR_OK;
		}

		if (c < 0) {
			a = mid + 1u;
		} else {
			b = mid;
		}
	}

	return RR_OK;
}

rr_status_t rr_idindex_verify(rr_idindex_t *ix)
{
	rr_file_t file = {.fd = -1};
	rr_status_t st = rr_file_open(ix->path, RR_FILE_READ, &file);

	for (uint32_t p = 0; st == RR_OK && p < ix->pages; p++) {
		size_t got = 0;

		st = rr_file_pread(&file, ix->page, PAGE_STORED, PAYLOAD_OFF + (uint64_t) p * PAGE_STORED,
		                   &got);

		if (st == RR_OK && got != PAGE_STORED) {
			st = RR_ERR_CORRUPT;
		}

		if (st == RR_OK) {
			st = open_unit(ix->aead, KIND_PAGE, p, ix->page, PAGE_DATA, ix->plain);
		}
	}

	if (file.fd >= 0) {
		rr_file_close(&file);
	}

	return st;
}

uint64_t rr_idindex_count(const rr_idindex_t *ix)
{
	return ix->count;
}

uint64_t rr_idindex_min_seq(const rr_idindex_t *ix)
{
	return ix->min_seq;
}

uint64_t rr_idindex_max_seq(const rr_idindex_t *ix)
{
	return ix->max_seq;
}

uint32_t rr_idindex_partition(const rr_idindex_t *ix)
{
	return ix->partition;
}

uint64_t rr_idindex_base_offset(const rr_idindex_t *ix)
{
	return ix->base_offset;
}

rr_status_t rr_idindex_set_path(rr_idindex_t *ix, const char *path)
{
	size_t len = strlen(path) + 1u;
	char *copy = rr_alloc(RR_MEM_INDEX, len);

	if (copy == NULL) {
		return RR_ERR_NOMEM;
	}

	memcpy(copy, path, len);
	rr_free(ix->path);
	ix->path = copy;
	return RR_OK;
}

void rr_idindex_close(rr_idindex_t *ix)
{
	if (ix != NULL) {
		free_index(ix);
	}
}

rr_status_t rr_idindex_path(const char *dir, uint32_t part, uint64_t base_offset, char *out,
                            size_t cap)
{
	rr_status_t st = rr_segment_file_path(dir, part, base_offset, out, cap);
	size_t n = st == RR_OK ? strlen(out) : 0;

	if (st != RR_OK || n < 4u || strcmp(out + n - 4u, ".prt") != 0) {
		return st != RR_OK ? st : RR_ERR_INVALID;
	}

	memcpy(out + n - 3u, "idx", 3u);
	return RR_OK;
}
