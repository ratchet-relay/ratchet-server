/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_TOPIC_NAME_H
#define RR_TOPIC_NAME_H

#include <stdbool.h>

#define RR_TOPIC_NAME_MAX 256

/*
 * For a topic that a client creates. Letters, digits, '.', '_' and '-', 1 to RR_TOPIC_NAME_MAX - 1
 * bytes. The name must not start with '.', which blocks "..", or with "__", which is for broker
 * topics such as __cursors. The name becomes a file name.
 */
bool rr_topic_name_valid(const char *name);

#endif
