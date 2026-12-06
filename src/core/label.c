/* SPDX-License-Identifier: Apache-2.0 */

#include "ratchet/core/label.h"

bool rr_label_valid(const char *s, size_t len, size_t max)
{
	if (len == 0 || len > max) {
		return false;
	}

	for (size_t i = 0; i < len; i++) {
		char ch = s[i];
		bool digit = ch >= '0' && ch <= '9';
		bool alpha = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');

		if (!(digit || alpha || ch == '.' || ch == '_' || ch == '-')) {
			return false;
		}
	}

	return true;
}
