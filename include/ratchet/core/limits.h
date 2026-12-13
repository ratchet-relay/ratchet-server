/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_LIMITS_H
#define RR_LIMITS_H

/* Hard maximum of key plus value bytes in one message. No setting can raise it. */
#define RR_MESSAGE_HARD_MAX_BYTES (8u * 1024u * 1024u)

/* Hard maximum of one transaction log entry: the largest transaction. A guess until a benchmark. */
#define RR_TXN_ENTRY_MAX_BYTES (64u * 1024u * 1024u)

/* Hard maximum of messages in one transaction. A guess until a benchmark. */
#define RR_TXN_MESSAGES_HARD_MAX 10000u

/* Hard maximum of partitions in one topic. A guess until a benchmark. */
#define RR_TOPIC_PARTITIONS_MAX 64u

/* Smallest segment size of a topic. A segment holds many blocks, so a read that starts inside it
 * needs the sequence index, and a smaller segment only makes more files. */
#define RR_SEGMENT_BYTES_MIN (16ull * 1024ull * 1024ull)

/*
 * Longest SPIFFE ID in bytes. The SPIFFE specification allows a URI of 2048 bytes, and Ratchet
 * Relay supports all of them. Every layer that carries a principal uses this one value: config,
 * session, ACL rule, wire frame, log entry and checkpoint. A SPIFFE ID of this length is rare: the
 * memory cost is in the fixed ACL rule table (see RR_ACL_RULES_MAX in format/acl.h).
 */
#define RR_SPIFFE_ID_MAX 2048u

/*
 * Longest zone label, most tags of a node or a group, and the longest tag. Guesses: no standard
 * sets them. Every layer that carries a zone or a tag uses these: config, log entry, checkpoint.
 */
#define RR_ZONE_MAX 64u
#define RR_TAGS_MAX 8u
#define RR_TAG_MAX 32u

/*
 * Longest node host in bytes: 253, the DNS limit of a name (RFC 1035 2.3.4, RFC 1123 2.1), all of
 * it. Every layer that carries a node host uses this one value: config, certificate address, wire
 * frame, log entry, checkpoint and client library. A one-byte host length holds it.
 */
#define RR_NODE_HOST_MAX 253u

/*
 * Most links from one node to the other nodes, and so the most node connection threads that can
 * be busy at once. A guess: it matches the group size of 16, which has no recorded reason.
 */
#define RR_NET_LINKS_MAX 16u

#endif
