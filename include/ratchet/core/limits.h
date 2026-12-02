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
 * Longest node host in bytes. DNS allows 253 bytes for a name; we allow 63, the DNS limit of one
 * label, so the host fits the one-byte host length of a CONFIG entry. Every layer that carries a
 * node host uses this one value: config, certificate address, member frame and log entry.
 */
#define RR_NODE_HOST_MAX 63u

#endif
