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

#endif
