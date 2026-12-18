/* SPDX-License-Identifier: Apache-2.0 */

#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "ratchet/platform/file.h"
#include "ratchet/platform/io_stats.h"

static rr_status_t check_range(uint64_t off, size_t len)
{
	if (off > (uint64_t) INT64_MAX || (uint64_t) len > (uint64_t) INT64_MAX - off) {
		return RR_ERR_INVALID;
	}

	return RR_OK;
}

rr_status_t rr_file_pwrite(const rr_file_t *f, const void *buf, size_t len, uint64_t off)
{
	rr_status_t st = check_range(off, len);

	if (st != RR_OK) {
		return st;
	}

	const uint8_t *p = buf;

	while (len > 0) {
		ssize_t n = pwrite(f->fd, p, len, (off_t) off);

		if (n < 0 && errno == EINTR) {
			continue;
		}

		if (n < 0 && (errno == ENOSPC || errno == EDQUOT)) {
			return RR_ERR_NOSPACE;
		}

		if (n <= 0) {
			return RR_ERR_IO;
		}

		RR_IO_COUNT_WRITE((size_t) n);
		p += n;
		len -= (size_t) n;
		off += (uint64_t) n;
	}

	return RR_OK;
}

rr_status_t rr_file_pread(const rr_file_t *f, void *buf, size_t len, uint64_t off, size_t *nread)
{
	rr_status_t st = check_range(off, len);

	if (st != RR_OK) {
		return st;
	}

	uint8_t *p = buf;
	size_t total = 0;

	while (total < len) {
		ssize_t n = pread(f->fd, p + total, len - total, (off_t) (off + total));

		if (n < 0 && errno == EINTR) {
			continue;
		}

		if (n < 0) {
			return RR_ERR_IO;
		}

		RR_IO_COUNT_READ((size_t) n);

		if (n == 0) {
			break;
		}

		total += (size_t) n;
	}

	*nread = total;
	return RR_OK;
}

rr_status_t rr_file_size(const rr_file_t *f, uint64_t *out)
{
	struct stat sb;

	if (fstat(f->fd, &sb) != 0 || sb.st_size < 0) {
		return RR_ERR_IO;
	}

	*out = (uint64_t) sb.st_size;
	return RR_OK;
}

rr_status_t rr_file_info(const rr_file_t *f, rr_file_info_t *out)
{
	struct stat sb;

	if (fstat(f->fd, &sb) != 0 || sb.st_size < 0) {
		return RR_ERR_IO;
	}

	out->size = (uint64_t) sb.st_size;
	out->mode = (uint32_t) (sb.st_mode & 07777);
	out->regular = S_ISREG(sb.st_mode);
	out->uid = (uint32_t) sb.st_uid;
	return RR_OK;
}

uint32_t rr_process_euid(void)
{
	return (uint32_t) geteuid();
}

rr_status_t rr_file_truncate(const rr_file_t *f, uint64_t len)
{
	if (len > (uint64_t) INT64_MAX) {
		return RR_ERR_INVALID;
	}

	int rc;

	do {
		rc = ftruncate(f->fd, (off_t) len);
	} while (rc != 0 && errno == EINTR);

	return rc == 0 ? RR_OK : RR_ERR_IO;
}
