/* SPDX-License-Identifier: AGPL-3.0-only */

#include <string.h>

#include "rr_protobuf_utf8.h"

#define ASCII_MASK UINT64_C(0x8080808080808080)

bool rr_pb_utf8_valid(const uint8_t *p, size_t n)
{
	size_t i = 0;

	while (i < n) {
		if (n - i >= 8) {
			uint64_t w;

			memcpy(&w, p + i, sizeof(w));

			if ((w & ASCII_MASK) == 0) {
				i += 8;
				continue;
			}
		}

		uint8_t b = p[i];

		if (b < 0x80) {
			i++;
			continue;
		}

		size_t need;
		uint32_t cp;
		uint32_t min;

		if (b >= 0xC2 && b <= 0xDF) {
			need = 1;
			cp = b & 0x1Fu;
			min = 0x80;
		} else if ((b & 0xF0) == 0xE0) {
			need = 2;
			cp = b & 0x0Fu;
			min = 0x800;
		} else if (b >= 0xF0 && b <= 0xF4) {
			need = 3;
			cp = b & 0x07u;
			min = 0x10000;
		} else {
			return false;
		}

		if (n - i - 1 < need) {
			return false;
		}

		for (size_t k = 1; k <= need; k++) {
			uint8_t c = p[i + k];

			if ((c & 0xC0) != 0x80) {
				return false;
			}

			cp = (cp << 6) | (c & 0x3Fu);
		}

		if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
			return false;
		}

		i += need + 1;
	}

	return true;
}
