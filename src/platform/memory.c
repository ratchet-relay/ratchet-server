/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/platform/memory.h"

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

#define KB 1024u

static rr_status_t parse_number(const char *s, const char **end, uint64_t *out)
{
	if (!isdigit((unsigned char) *s)) {
		return RR_ERR_INVALID;
	}

	errno = 0;
	char *e = NULL;
	unsigned long long v = strtoull(s, &e, 10);

	if (errno != 0) {
		return RR_ERR_INVALID;
	}

	*out = v;
	*end = e;
	return RR_OK;
}

static bool only_space(const char *s)
{
	while (*s != '\0') {
		if (!isspace((unsigned char) *s)) {
			return false;
		}

		s++;
	}

	return true;
}

/* Find "name:" at the start of a line and read its value in KB as bytes. */
static rr_status_t meminfo_field(const char *text, const char *name, uint64_t *bytes)
{
	size_t n = strlen(name);

	for (const char *line = text; line != NULL && *line != '\0';) {
		if (strncmp(line, name, n) == 0 && line[n] == ':') {
			const char *p = line + n + 1;
			const char *end = NULL;
			uint64_t kb = 0;

			while (*p == ' ' || *p == '\t') {
				p++;
			}

			if (parse_number(p, &end, &kb) != RR_OK || kb > UINT64_MAX / KB) {
				return RR_ERR_INVALID;
			}

			*bytes = kb * KB;
			return RR_OK;
		}

		line = strchr(line, '\n');

		if (line != NULL) {
			line++;
		}
	}

	return RR_ERR_NOT_FOUND;
}

rr_status_t rr_memory_parse_meminfo(const char *text, uint64_t *total, uint64_t *available)
{
	uint64_t t = 0;
	uint64_t a = 0;

	if (text == NULL || meminfo_field(text, "MemTotal", &t) != RR_OK || t == 0) {
		return RR_ERR_INVALID;
	}

	rr_status_t st = meminfo_field(text, "MemAvailable", &a);

	if (st == RR_ERR_NOT_FOUND) {
		st = meminfo_field(text, "MemFree", &a);
	}

	if (st != RR_OK) {
		return RR_ERR_INVALID;
	}

	*total = t;
	*available = a;
	return RR_OK;
}

rr_status_t rr_memory_parse_cgroup_value(const char *text, uint64_t *value)
{
	if (text == NULL) {
		return RR_ERR_INVALID;
	}

	while (isspace((unsigned char) *text)) {
		text++;
	}

	if (strncmp(text, "max", 3) == 0 && only_space(text + 3)) {
		*value = UINT64_MAX;
		return RR_OK;
	}

	const char *end = NULL;
	uint64_t v = 0;

	if (parse_number(text, &end, &v) != RR_OK || !only_space(end)) {
		return RR_ERR_INVALID;
	}

	*value = v;
	return RR_OK;
}

#ifdef __linux__

static rr_status_t read_text(const char *path, char *buf, size_t cap)
{
	FILE *f = fopen(path, "r");

	if (f == NULL) {
		return errno == ENOENT ? RR_ERR_NOT_FOUND : RR_ERR_IO;
	}

	size_t n = fread(buf, 1, cap - 1, f);
	bool bad = ferror(f) != 0;
	fclose(f);

	if (bad) {
		return RR_ERR_IO;
	}

	buf[n] = '\0';
	return RR_OK;
}

static bool read_cgroup(const char *path, uint64_t *value)
{
	char buf[64];

	return read_text(path, buf, sizeof(buf)) == RR_OK &&
	       rr_memory_parse_cgroup_value(buf, value) == RR_OK;
}

/* The cgroup limit and usage: v2 first, then v1. False when there is no cgroup limit. */
static bool cgroup_memory(uint64_t *limit, uint64_t *usage)
{
	if (read_cgroup("/sys/fs/cgroup/memory.max", limit)) {
		if (!read_cgroup("/sys/fs/cgroup/memory.current", usage)) {
			*usage = 0;
		}

		return true;
	}

	if (read_cgroup("/sys/fs/cgroup/memory/memory.limit_in_bytes", limit)) {
		if (!read_cgroup("/sys/fs/cgroup/memory/memory.usage_in_bytes", usage)) {
			*usage = 0;
		}

		return true;
	}

	return false;
}

rr_status_t rr_memory_detect(uint64_t *total, uint64_t *available)
{
	char buf[16384];

	if (read_text("/proc/meminfo", buf, sizeof(buf)) != RR_OK) {
		return RR_ERR_IO;
	}

	uint64_t t = 0;
	uint64_t a = 0;

	if (rr_memory_parse_meminfo(buf, &t, &a) != RR_OK) {
		return RR_ERR_IO;
	}

	uint64_t limit = 0;
	uint64_t usage = 0;

	if (cgroup_memory(&limit, &usage) && limit < t) {
		uint64_t room = usage < limit ? limit - usage : 0;
		t = limit;
		a = room < a ? room : a;
	}

	*total = t;
	*available = a;
	return RR_OK;
}

#elif defined(__APPLE__)

rr_status_t rr_memory_detect(uint64_t *total, uint64_t *available)
{
	uint64_t mem = 0;
	size_t len = sizeof(mem);

	if (sysctlbyname("hw.memsize", &mem, &len, NULL, 0) != 0 || mem == 0) {
		return RR_ERR_IO;
	}

	uint64_t avail = 0;
	vm_size_t page = 0;
	vm_statistics64_data_t vm;
	mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;

	if (host_page_size(mach_host_self(), &page) == KERN_SUCCESS &&
	    host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t) &vm, &count) ==
	        KERN_SUCCESS) {
		avail = ((uint64_t) vm.free_count + vm.inactive_count) * page;
	}

	*total = mem;
	*available = avail < mem ? avail : mem;
	return RR_OK;
}

#else

rr_status_t rr_memory_detect(uint64_t *total, uint64_t *available)
{
	*total = 0;
	*available = 0;
	return RR_ERR_IO;
}

#endif
