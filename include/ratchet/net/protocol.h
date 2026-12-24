/* SPDX-License-Identifier: Apache-2.0 */

#ifndef RR_NET_PROTOCOL_H
#define RR_NET_PROTOCOL_H

/*
 * Every raw constant of the network protocol lives here: versions, sizes, markers, frame types and
 * later the error codes. This file has no includes and no derived values. A value that combines
 * constants, and the codec, live in net/frame.h.
 */

/* Frame header: version (1), type (1), reserved (2), group id (4), body length (4), CRC32C (4). */
#define RR_NET_FRAME_VERSION 1u
#define RR_NET_FRAME_HEADER_BYTES 16u

/* Room above the largest log entry for the other fields of an AppendEntries message. */
#define RR_NET_FRAME_BODY_SLACK (1024u * 1024u)

/* Markers of a FRAGMENT frame, and the most bytes in front of its chunk: marker (1), total (4). */
#define RR_NET_FRAG_FIRST 1u
#define RR_NET_FRAG_MORE 2u
#define RR_NET_FRAG_LAST 3u
#define RR_NET_FRAG_PREFIX_MAX 5u

/* The largest chunk a sender may use, and the largest chunk a receiver accepts. */
#define RR_NET_FRAME_CHUNK_MAX (8u * 1024u * 1024u)

/*
 * The most snapshot bytes in one SNAPSHOT_REQ message (a CONSENSUS frame). Our own limit, not a
 * standard's: it fits one frame (RR_NET_FRAME_BODY_SLACK) and bounds the buffer of a leader. A
 * decoder rejects a larger chunk.
 */
#define RR_NET_SNAPSHOT_CHUNK_MAX (1024u * 1024u)

/*
 * Auxiliary node frames carry no consensus message. CURSOR_UPDATE: the body is the payload of a
 * CURSOR log entry with the UPDATE operation (format/cursor.h). A follower sends the latest cursors
 * of its consumers to the leader. The leader merges them and writes one CURSOR entry. There is no
 * reply. The writer sends frames in queue order, so one never lands between the fragments of a
 * large message.
 * LEASE_REQUEST and LEASE_RELEASE: the body is the payload of a LEASE log entry (format/lease.h)
 * with the ASSIGN and the RELEASE operation. Every row names the sending node as the owner. A node
 * sends the consumers of its subscriptions to the leader, which keeps them in memory in order of
 * arrival and writes the lease entries. Like CURSOR_UPDATE they have no reply, and the sender sends
 * them again.
 * EXT_LOADED: the body is a count (1) and that many names, each length (1) and bytes. A node sends
 * the full list of its loaded extensions to the leader of the cluster group, with group id 0, and
 * sends it again. It has no reply.
 * NODE_HEALTH: the body is state (1), reserved (3, zero) and reasons (4), as in HEALTH_OK, then
 * groups hosted (2), led count (2), zone length (1), tag count (1), affected count (2), then per
 * led group a group id (4) and its term (8) in ascending group id order, then per affected group
 * its id (4) in ascending order, then the zone, then per tag a length (1, 1 to RR_NET_TAG_MAX)
 * and its bytes. Hosted, led and affected count data groups only, each at most
 * RR_NET_MAX_GROUPS_MAX. An affected group lists the node as a member and is not open on it; a
 * led group is never affected. The list is not empty exactly when the reasons have
 * GROUP_NOT_OPEN, and the state is then not ok. An empty zone means the node's host. It
 * describes the node, not one group, so its group id is 0, the cluster group that every node is
 * in. A node sends it to every peer when it changes and every few seconds. It has no reply.
 * READ_INDEX: the body is a token (8) that the sender made. A node that must answer a client from
 * state no older than the request sends it to the leader of the group, and sends it again until
 * the answer comes. READ_INDEX_OK: the body is the token (8) and a log index (8). The leader sends
 * it after a quorum confirmed that it still led after the READ_INDEX came in. The asking node has
 * current state once it has applied the index. A node that does not lead sends no answer.
 * MEMBERS_ASK: the body is a token (8) that the sender made. A node whose cluster group has had no
 * leader for a while sends it, with group id 0, to a member that it knows, and asks again later.
 * MEMBERS: the answer, from the applied cluster member list of the node that was asked. The body
 * is the token (8), the answering node's applied cluster index (8), a count (1, 1 to
 * RR_NET_MEMBERS_MAX), then per member: node id (4, not negative), port (2, not 0), flags (1,
 * RR_NET_MEMBERS_VOTER and RR_NET_MEMBERS_READ_ONLY, never both), host length (1, 1 to
 * RR_NET_HOST_MAX) and host bytes. Ids are unique. The asking node links to and takes in, without a
 * vote, the members it lacks, so that a leader that joined while it was down reaches it.
 */
#define RR_NET_AUX_BODY_MAX (64u * 1024u)
#define RR_NET_READ_INDEX_BYTES 8u
#define RR_NET_READ_INDEX_OK_BYTES 16u
#define RR_NET_MEMBERS_ASK_BYTES 8u
#define RR_NET_MEMBERS_FIXED 17u
#define RR_NET_MEMBERS_ROW_FIXED 8u
#define RR_NET_MEMBERS_MAX 16u /* the most nodes of a group (RR_CONSENSUS_MEMBERS_MAX) */
#define RR_NET_MEMBERS_VOTER 1u
#define RR_NET_MEMBERS_READ_ONLY 2u
#define RR_NET_MEMBERS_BODY_MAX \
	(RR_NET_MEMBERS_FIXED + RR_NET_MEMBERS_MAX * (RR_NET_MEMBERS_ROW_FIXED + RR_NET_HOST_MAX))

/*
 * Body of a HELLO frame: node id (4), reserved (4, zero). Both sides of a node link send one. Bit 31
 * of the node id word is RR_NET_HELLO_FRESH: the sender is a joiner that has applied nothing yet. A
 * node id has 31 bits, so the bit is free. A link is shared by all groups: the group id is in the
 * header of CONSENSUS, FRAGMENT and auxiliary frames, and is zero in every other frame.
 */
#define RR_NET_HELLO_BYTES 8u
#define RR_NET_HELLO_FRESH 0x80000000u

/*
 * Client protocol (version 1). Node frame types are below 16 and client frame types start at 16,
 * so a type of one kind is never read as the other. Bodies are little endian. Every request has a
 * request id that its reply repeats.
 *   CLIENT_HELLO:    version (2), reserved (2), capabilities (4). The version is the highest
 *                    one the client speaks.
 *   SERVER_HELLO:    version (2), flags (2: DEPRECATED), capabilities (4), session id (8), max
 *                    message (4), max frame body (4), transaction max bytes (4), transaction max
 *                    messages (4), transaction timeout ms (4), max in flight (4), last version (2),
 *                    reserved (2). The version is the agreed one: the highest the node speaks at or
 *                    below the client's. Every later frame of the connection is in that version.
 *                    The session id is also the producer id. Max in flight is the most requests the
 *                    client may send before it reads a reply (see Pipelining). DEPRECATED: the
 *                    agreed version leaves the window at a later release; last version is then the
 *                    first release of the last major whose nodes still accept it (0.2 is 0x0002,
 *                    every 2.x is 0x0200), else 0.
 *   VERSION_REFUSED: lowest version (2), highest version (2): the versions the node speaks. The
 *                    answer to a CLIENT_HELLO below the lowest. The node closes after it.
 *   ERROR:           request id (4), code (2), reserved (2)
 *   REDIRECT:        request id (4), term (8), group id (4), port (2), role (1: 1 the target
 *                    leads the group, 2 the target is another member that serves the request),
 *                    host length (1), host. Group id 0 is the cluster group. A request for a topic
 *                    that does not exist, or without a right on it, goes to the default group.
 *   TOPIC_CREATE:    request id (4), partitions (4), segment bytes (8), max message bytes (8),
 *                    retention ms (8), encryption (1), name length (1), extension count (1, at
 *                    most 8), flags (1: FORCE, NEW_GROUP), group length (1), reserved (3), name,
 *                    group, then each extension name as length (1) and bytes. No group is the
 *                    default group. NEW_GROUP makes the group with the topic: LIMIT when the
 *                    cluster has max_groups data groups.
 *   TOPIC_CREATE_OK: request id (4), topic id (4), log index (8)
 *   ACL_CHANGE:      request id (4), expected ACL version (8), row count (2, 1 to 64), reserved
 *                    (2), then each row: operation (1: 1 add, 2 remove, 3 remove principal),
 *                    actions (1), principal length (2), topic length (2), principal, topic. A
 *                    remove principal row has actions 0 and no topic. A caller without admin on
 *                    "*" may change only rules whose topic pattern is covered by a topic pattern
 *                    it has admin on (table rules only, as for ACL_LIST); a remove principal row
 *                    needs every rule of that principal covered; else the batch is DENIED. An add
 *                    row with monitor from such a caller is BAD_REQUEST. It goes to the leader.
 *   ACL_OK:          request id (4), ACL version (8), log index (8)
 *   ACL_LIST:        request id (4), rule index (4), principal length (2), reserved (2), principal.
 *                    A principal length of 0 lists every rule, else only the rules whose principal
 *                    pattern equals the principal. The index counts inside the filtered list. A
 *                    caller without admin on "*" sees the rules whose principal pattern matches
 *                    its own principal, and the rules whose topic pattern is covered by a topic
 *                    pattern it has admin on: P ending in '*' covers every pattern that starts
 *                    with P without the '*', any other P only itself. Only rules of the table
 *                    give admin here, never admin_principal. Each rule once, in table order.
 *   ACL_RULE:        request id (4), ACL version (8), filtered rule count (4), rule index (4), actions (1),
 *                    reserved (1), principal length (2), topic length (2), reserved (2),
 *                    principal, topic. A rule index past the end has actions 0 and no patterns.
 *   BEGIN:           request id (4), topic length (2), reserved (2), topic. The topic picks the
 *                    group: every message of the transaction goes to a topic of that group, else
 *                    the reply is TXN_GROUPS and the transaction is gone.
 *   BEGIN_OK:        request id (4), transaction timeout ms (4)
 *   PUBLISH:         request id (4), mode (1), ack (1), count (2), then count messages: topic name
 *                    length (1), topic name, one record (format/record.h, zero deltas, schema 0)
 *   PUBLISH_OK:      request id (4), count (2), reserved (2), one status byte per message
 *   COMMIT:          request id (4), transaction id (12, zero for the open transaction)
 *   COMMIT_OK:       request id (4), log index (8)
 *   ROLLBACK:        request id (4), transaction id (12, zero for the open transaction)
 *   ROLLBACK_OK:     request id (4)
 *   PREPARE:         request id (4)
 *   PREPARE_OK:      request id (4), transaction id (12): group id (4), log index (8)
 *   SUBSCRIBE:       request id (4), form (1), start (1), subscription name length (1), topic name
 *                    length (1), batch max messages (4, 0 for the server default), batch max bytes
 *                    (4, 0 for the server default), flags (2), extension length (2), subscription
 *                    name, topic name, extension bytes. Flags and the extension are reserved for
 *                    a join of topics:
 *                    both must be zero until then, and a decoder rejects anything else.
 *   SUBSCRIBE_OK:    request id (4), subscription id (4), generation (4), cursor (8), batch max
 *                    messages (4), batch max bytes (4), flags (2), reserved (2). The flags tell
 *                    the shape the server opened: zero until a join exists. The first message sent
 *                    has the sequence cursor + 1.
 *   MESSAGE:         subscription id (4), generation (4), flags (1), reserved (1), delivery count
 *                    (2), topic sequence (8), commit time (8), record (format/record.h, zero
 *                    deltas)
 *   BATCH:           subscription id (4), generation (4), flags (1), reserved (1), delivery
 *                    count (2), first topic sequence (8), count (4), then count entries: topic
 *                    sequence (8), commit time (8), flags (1), reserved (1), record (zero deltas)
 *   ACK:             request id (4), subscription id (4), generation (4), topic sequence (8).
 *                    Cumulative, no reply. An ack with an old generation is dropped.
 *   SEEK:            request id (4), subscription id (4), kind (1), reserved (3), value (8): a
 *                    sequence for SEQUENCE, a commit time in microseconds for TIME, else ignored
 *   SEEK_OK:         request id (4), generation (4), cursor (8)
 *   PING:            token (8). Either side sends it at any time, also between the frames of a
 *                    subscription. The receiver answers PONG at once with the same token.
 *   TOPIC_LIST:      request id (4), topic index (4), pattern length (2), reserved (2), pattern.
 *                    A pattern length of 0 lists every topic the principal may see, else the topics
 *                    whose name matches the pattern (an exact name, or a prefix that ends in '*').
 *                    A topic is seen with any one of publish, consume or admin on it. The index
 *                    counts inside the filtered list, in topic id order.
 *   TOPIC_INFO:      request id (4), filtered topic count (4), topic index (4), topic id (4),
 *                    partitions (4), max message bytes (4), segment bytes (8), retention ms (8, 0
 *                    keeps for ever), messages (8), encrypted (1), extension count (1), name length (2),
 *                    settings version (4), extension version (4), group name length (2), name,
 *                    the name of the topic's data group, then the enabled extension names as
 *                    length (1) and bytes. Messages is a snapshot of the messages held now.
 *                    The settings version starts at 1 and goes up with each change of the settings.
 *                    The extension version does the same for the enabled extensions.
 *                    A topic index past the end has topic id 0, versions 0, no name, no group name
 *                    and no extensions.
 *   TOPIC_DROP:      request id (4), flags (2), name length (2), name. Flags: bit 0 is DRY_RUN, bit 2
 *                    is ABORT_TXNS, the others must be zero. A dry run changes nothing and reports
 *                    what a drop would remove. A drop needs admin on the name and goes to the
 *                    leader. While the serving node knows of an open or prepared transaction of the
 *                    topic, a drop is refused with CONFIRM_REQUIRED unless ABORT_TXNS is set.
 *   TOPIC_DROP_OK:   request id (4), flags (2, bit 0 set for a dry run), reserved (2), log index (8, 0
 *                    for a dry run), topic id (4), partitions (4), messages (8), bytes (8), ACL rules
 *                    (4), active consumers (4), cursors (4), staged transactions (4), prepared
 *                    transactions (4), group bytes (8), group name length (2), group name. The group
 *                    is the one that the drop deletes, because the topic is its last one: no name
 *                    and 0 bytes when the group stays. Its bytes are all its files on the serving
 *                    node. The counts are measured just before the drop is proposed. The reply of a
 *                    drop comes after the serving node has applied the entry. Flag bit 1 is
 *                    NOT_HOSTED: the serving node does not run the topic's group, so messages, bytes,
 *                    consumers, cursors, transactions and group bytes are 0, not measured.
 *   TOPIC_ALTER:     request id (4), flags (2), name length (2), field mask (4), expected settings
 *                    version (4), max message bytes (4), segment bytes (8), retention ms (8, 0 keeps
 *                    for ever), name. Flags: bit 0 is DRY_RUN, bit 1 is CONFIRM_REDUCTION, the others
 *                    must be zero. Mask bits: 1 retention, 2 max message bytes, 4 segment bytes, at
 *                    least one. A value without its mask bit must be zero. A dry run changes nothing
 *                    and reports the change. A change that reduces something (a finite retention
 *                    after for ever or a shorter one, a lower max message, a smaller segment) is
 *                    refused with CONFIRM_REQUIRED unless CONFIRM_REDUCTION is set. A version that
 *                    is not the current one is refused with TOPIC_VERSION. It needs admin on the
 *                    name and goes to the leader.
 *   TOPIC_ALTER_OK:  request id (4), flags (2, bit 0 set for a dry run), reserved (2), log index (8,
 *                    0 for a dry run or a change that alters nothing), topic id (4), settings
 *                    version (4, after the change), changed mask (4), reduction mask (4), old
 *                    retention (8), new retention (8), old max message (4), new max message (4), old
 *                    segment bytes (8), new segment bytes (8), files a retention pass would remove
 *                    (4), reserved (4), their bytes (8), their messages (8). The last three are 0
 *                    unless the retention is cut. The reply of a change comes after the serving node
 *                    has applied the entry. Flag bit 2 is NOT_HOSTED: the serving node does not run
 *                    the topic's group, so the last three are 0, not measured.
 *   TOPIC_EXT:       request id (4), flags (2, bit 0 is DRY_RUN, the others must be zero), name length
 *                    (2), expected extension version (4), enable count (1), disable count (1),
 *                    reserved (2), topic name, then the names to enable and the names to disable,
 *                    each as length (1) and bytes. At most 8 in each list, at least one in all, and
 *                    no name in both. It needs admin on the topic and goes to the leader.
 *   TOPIC_EXT_OK:    request id (4), flags (2, bit 0 set for a dry run), reserved (2), log index (8, 0
 *                    for a dry run or a change that alters nothing), topic id (4), extension version
 *                    (4, after the change), added (4), removed (4), enabled count (4, after the
 *                    change), reserved (4)
 *   EXT_COMMAND:     request id (4), extension name length (1), op length (1), topic length (2),
 *                    body length (4), then the extension name, the op, the topic and the body.
 *                    The topic is empty for a GLOBAL op. The body is at most 1 MB. It goes to the
 *                    leader. The right is checked on the topic name, or on "*" for an empty topic.
 *   EXT_COMMAND_OK:  request id (4), code (4, 0 for success, else the code of the handler), text
 *                    length (2), reserved (2), reply length (4), then the text and the reply. The
 *                    text is for an error only (at most 255 bytes, no payload values), the reply
 *                    for success only (at most 1 MB).
 *   EXT_REJECTED:    request id (4), code (4, at least 1, the code of the extension), extension name
 *                    length (1), reserved (1), text length (2), then the name and the text (at most
 *                    255 bytes, no payload values). It answers a PUBLISH in place of PUBLISH_OK or
 *                    ERROR. In a transaction it aborts the transaction, as an ERROR does.
 *   HEALTH:          request id (4). It needs monitor or admin on "*". It is answered by the node
 *                    that holds the connection, leader or not.
 *   HEALTH_OK:       request id (4), state (1: 0 ok, 1 degraded, 2 unhealthy), reserved (3, zero),
 *                    reasons (4, a mask of the HEALTH_* bits, zero for ok). A node whose Raft thread
 *                    has not ticked for a while answers ERROR with BUSY: no answer means unhealthy.
 *   NODE_LIST:       request id (4). It needs monitor or admin on "*". Any node answers from its
 *                    own view, so it is never redirected.
 *   NODE_LIST_OK:    request id (4), node count (4), the cluster settings block in use, then one row
 *                    per member: node id (4), flags (1:
 *                    bit 0 voting, bit 1 leader of the cluster group, bit 2 the node that answered, bit 3 read-only), state (1: the HEALTH_OK
 *                    states, or 255 when this node has no recent report), port (2), reasons (4),
 *                    report age in ms (4, 0xFFFFFFFF when there is no report), host length (1), host
 *                    (at most RR_NET_HOST_MAX bytes). The row of the answering node is its live state with age 0.
 *   SAMPLE:          request id (4), flags (2, zero), name length (2), byte budget (4, 0 for the
 *                    server default), topic name. It needs consume on the topic. A follower serves
 *                    it. It changes no state.
 *   SAMPLE_OK:       request id (4), count (1: 0 for a topic with no message, else 1), flags (1: bit 0
 *                    VALUE_OMITTED), reserved (2). With a count of 1 it goes on: topic sequence (8),
 *                    commit time (8), value size (4), then one record (zero deltas). With
 *                    VALUE_OMITTED the record has an empty value and value size is the real size.
 *   MEMBER_ADD:      request id (4), port (2), flags (1: bit 0 read-only), host length (1), host (1
 *                    to RR_NET_HOST_MAX bytes of letters, digits and . - : _, an IPv6 address without brackets).
 *                    The leader derives the node id from the address (rr_crypto_node_id). It needs
 *                    admin on "*" and goes to the leader: another node answers REDIRECT. The node is
 *                    added without a vote. The leader promotes it by itself once it has caught up,
 *                    unless it is read-only. A member with the same id and another address gives
 *                    MEMBER_ID_CONFLICT.
 *   MEMBER_PROMOTE:  request id (4), port (2), host length (1), host. Admin on "*", leader only. Makes
 *                    a member that has caught up a voter and clears its read-only flag. A voter gets
 *                    MEMBER_OK.
 *   MEMBER_REMOVE:   request id (4), port (2), host length (1), host. Admin on "*", leader only. The
 *                    leader cannot be removed, nor the leader of any data group: MEMBER_IS_LEADER.
 *   MEMBER_OK:       request id (4), node id (4). The reply to all three, sent when the leader has
 *                    accepted the change, not when it is committed: NODE_LIST shows the result. The
 *                    node id is the one that the leader derived from the address.
 *   SETTING_SET:     request id (4), setting key (2, a key id of the settings block), value (8).
 *                    Admin on "*", leader only. One setting per frame. A key that is unknown or a
 *                    value out of its range gives BAD_REQUEST.
 *   SETTING_OK:      request id (4), flags (1: bit 0 the value takes effect after the next restart
 *                    of each node). Sent when the leader has accepted the change, not when it is
 *                    committed: NODE_LIST shows the saved value.
 *   GROUP_LIST:      request id (4), group index (4). It needs monitor or admin on "*". Any node
 *                    answers from its own view, so it is never redirected. Index 0 is the cluster
 *                    group, index 1 the default group, then the other groups in id order.
 *   GROUP_INFO:      request id (4), group count (4), group index (4), cluster applied index (8),
 *                    leader node id (4, 0 when unknown), topic count (4), txlog bytes (8: files
 *                    times txlog_file_bytes on the answering node, an upper bound; 0 when it does
 *                    not host the group), flags (1: bit 0 the cluster group, bit 1 the default
 *                    group, bit 2 degraded, also set by a listed voter that does not host the
 *                    group, bit 3 the answering node hosts the group), member count
 *                    (1), tag count (1), zone length (1), name length (2), reserved (2, zero),
 *                    name, zone, then per tag a length (1, 1 to RR_NET_TAG_MAX) and its bytes, then
 *                    member count rows in the NODE_LIST_OK row layout, where bit 1 marks the leader
 *                    of this group and bit 5 a member that reported this group as not open on it
 *                    (never set in NODE_LIST_OK). An index past the end has no name, tags or rows.
 *                    Degraded: a voter is unhealthy or has no recent report, or no leader is known.
 *                    Bit 4: the answering node leads the group and a leader transfer runs.
 *   LEADER_TRANSFER: request id (4), port (2), host length (1), group name length (1, 1 to 255),
 *                    host, group name. Port 0 with no host lets the leader pick the target: the
 *                    voter with an ok report and the highest log index, ties by the lowest id.
 *                    Admin on "*". It goes to the leader of the named group ("cluster" included):
 *                    another node answers REDIRECT. The target must be a voter of the group with an
 *                    ok report that holds every committed entry. The leader refuses proposals to
 *                    the group while the transfer runs, at most one election timeout.
 *   LEADER_TRANSFER_OK: request id (4), target node id (4), term (8, of the leader that started
 *                    the transfer). Sent when the transfer has started: GROUP_LIST shows the result.
 *                    A target that already leads gets its own id at once.
 *   FOUND_PREPARE:   request id (4), voter count (1: 2 to node count), node count (1: 3 to 16), the cluster
 *                    settings block, then per node
 *                    port (2), host length (1), host (as in MEMBER_ADD). The first voter count nodes
 *                    are voters, the rest learners. Admin on "*", only to a node that is forming:
 *                    another node answers NOT_FORMING. The node must be in the list
 *                    (SELF_NOT_IN_LIST) and hold it until FOUND_COMMIT or FOUND_ABORT, or until
 *                    prepare_hold_timeout passes. A node that saved a list as a learner and never
 *                    heard a leader takes the same list and settings again: its FOUND_COMMIT then
 *                    changes nothing and the node does not restart.
 *   FOUND_COMMIT:    request id (4), digest (4: CRC32C of FOUND_PREPARE after its request id). The
 *                    node saves the held list and starts as a member. No held list, or another
 *                    digest, gives FOUND_MISMATCH. Until it restarts as a member it answers FOUNDED
 *                    to requests other than FOUND_*; before the commit a forming node answers
 *                    FORMING.
 *   FOUND_ABORT:     request id (4). The node drops a held list and stays forming. Always accepted
 *                    by a forming node.
 *   FOUND_OK:        request id (4). The reply to the three FOUND requests.
 *   PONG:            token (8). A node that sends no PING counts any frame as a sign of life. With
 *                    [server] client_keepalive_ms above 0 the node sends a PING to a connection
 *                    that was silent for that long, and closes it after three times that long.
 * One open transaction per connection. A PUBLISH in mode ALONE is its own transaction and has one
 * message. A PUBLISH in mode IN_TXN needs a BEGIN and always gets a reply. Ack mode NONE has no
 * reply. PREPARE makes the open transaction durable and ends it: the reply names the prepared
 * transaction. COMMIT and ROLLBACK with that id decide it, from any connection of the principal
 * that prepared it or of an admin. A repeat of the same decision gets the same reply. A client that
 * got no PREPARE_OK sends the same message ids in a new transaction and PREPARE again: while the
 * first one is not decided, the reply names it. The values of the first one stay.
 * Pipelining: a client may send up to max in flight requests (SERVER_HELLO) before it reads a
 * reply. ACK and a PUBLISH with ack mode NONE count although they have no reply; PING and PONG do
 * not count. Past the limit, or while the node's client_large_publish_memory is taken, the node
 * stops reading the connection (TCP backpressure): it never refuses a request for that. Replies
 * come in request order. Feed frames (BATCH, and an ERROR of a subscription) may come between
 * replies. The node takes the requests of one connection in send order, and the publishes (PUBLISH,
 * COMMIT) that it takes for one group commit in that order. A publish that it refuses (BUSY,
 * LOG_FULL, a veto, ...) was not taken: its retry lands after the later ones that were. A client
 * that needs strict order across retries sends the next publish to that group only after the reply.
 * Only BEGIN, PUBLISH, COMMIT, ROLLBACK, PREPARE, ACK, HEALTH, TOPIC_LIST, ACL_LIST, NODE_LIST,
 * GROUP_LIST and SAMPLE pipeline. Any other request is taken alone: the node reads it only when
 * the connection has nothing in flight, reads nothing after it until its reply is sent, and sends
 * no feed frame while it is in flight.
 */
#define RR_NET_CLIENT_VERSION 1u

/*
 * A protocol version is major << 8 | minor; each 0.y counts as a major, so release 0.1 is 0x0001.
 * The node speaks RR_NET_CLIENT_VERSION_MIN to RR_NET_CLIENT_VERSION (the highest).
 * Same in every version, never changed, so any client reaches any node and gets an answer: the
 * hello exchange uses frame header version 1, CLIENT_HELLO is 8 bytes as above, the version is the
 * first word of SERVER_HELLO, and VERSION_REFUSED and ERROR keep their layouts.
 */
#define RR_NET_CLIENT_VERSION_MIN 1u

/* The largest body of a client frame before the handshake is done. */
#define RR_NET_CLIENT_PREAUTH_MAX 4096u

/* Room above the largest message in a client frame for its other fields. */
#define RR_NET_CLIENT_BODY_SLACK (64u * 1024u)

#define RR_NET_CLIENT_HELLO_BYTES 8u
#define RR_NET_SERVER_HELLO_BYTES 44u
#define RR_NET_SERVER_HELLO_DEPRECATED 0x0001u /* a flag of SERVER_HELLO */
#define RR_NET_VERSION_REFUSED_BYTES 4u
#define RR_NET_CLIENT_IN_FLIGHT_MAX 256u /* the most max in flight that a SERVER_HELLO announces */
#define RR_NET_ERROR_BYTES 8u
#define RR_NET_REDIRECT_FIXED 20u
#define RR_NET_REDIRECT_LEADER 1u /* a role of REDIRECT */
#define RR_NET_REDIRECT_MEMBER 2u
#define RR_NET_HOST_MAX 253u /* a node host in any frame: the DNS limit, as RR_NODE_HOST_MAX */
#define RR_NET_TOPIC_CREATE_FIXED 40u
#define RR_NET_TOPIC_CREATE_OK_BYTES 16u

/*
 * Pattern limits of the ACL frames. A principal pattern has the length of a SPIFFE ID (2048 bytes,
 * the limit of the SPIFFE specification); a topic pattern has the length of a topic name.
 */
#define RR_NET_ACL_PRINCIPAL_MAX 2048u
#define RR_NET_ACL_TOPIC_MAX 256u
#define RR_NET_ACL_BATCH_MAX 64u
#define RR_NET_ACL_CHANGE_FIXED 16u
#define RR_NET_ACL_ROW_FIXED 6u
#define RR_NET_ACL_OK_BYTES 20u
#define RR_NET_ACL_LIST_FIXED 12u
#define RR_NET_ACL_RULE_FIXED 28u
#define RR_NET_TOPIC_LIST_FIXED 12u
#define RR_NET_TOPIC_INFO_FIXED 62u
#define RR_NET_TOPIC_DROP_FIXED 8u
#define RR_NET_TOPIC_DROP_OK_FIXED 70u
#define RR_NET_TOPIC_ALTER_FIXED 36u
#define RR_NET_TOPIC_ALTER_OK_BYTES 96u
#define RR_NET_EXT_NAME_BYTES 63u
#define RR_NET_EXTS_MAX 8u
#define RR_NET_TOPIC_EXT_FIXED 16u
#define RR_NET_TOPIC_EXT_OK_BYTES 40u
#define RR_NET_EXT_OP_BYTES 31u
#define RR_NET_EXT_COMMAND_FIXED 12u
#define RR_NET_EXT_COMMAND_OK_FIXED 16u
#define RR_NET_EXT_COMMAND_BODY_MAX (1024u * 1024u)
#define RR_NET_EXT_TEXT_BYTES 256u /* a verdict text with its end mark */
#define RR_NET_EXT_REJECTED_FIXED 12u
#define RR_NET_HEALTH_BYTES 4u
#define RR_NET_HEALTH_OK_BYTES 12u
#define RR_NET_NODE_HEALTH_FIXED 16u
#define RR_NET_NODE_HEALTH_LED_BYTES 12u
#define RR_NET_NODE_HEALTH_AFFECTED_BYTES 4u
#define RR_NET_NODE_LIST_BYTES 4u
#define RR_NET_NODE_LIST_OK_FIXED 8u
#define RR_NET_NODE_ROW_FIXED 17u
#define RR_NET_NODES_MAX 16u
#define RR_NET_SAMPLE_FIXED 12u
#define RR_NET_SAMPLE_OK_FIXED 8u
#define RR_NET_SAMPLE_ENTRY_FIXED 20u
#define RR_NET_MEMBER_ADD_FIXED 8u
#define RR_NET_MEMBER_CHANGE_FIXED 7u
#define RR_NET_MEMBER_OK_BYTES 8u
#define RR_NET_SETTING_SET_BYTES 14u
#define RR_NET_SETTING_OK_BYTES 5u
#define RR_NET_SETTING_OK_RESTART 1u
#define RR_NET_GROUP_LIST_BYTES 8u
#define RR_NET_GROUP_INFO_FIXED 44u

/*
 * Placement filters of a group in GROUP_INFO. Our own limits (guesses), equal to RR_ZONE_MAX,
 * RR_TAGS_MAX and RR_TAG_MAX of the [server] zone and tags settings.
 */
#define RR_NET_ZONE_MAX 64u
#define RR_NET_TAGS_MAX 8u
#define RR_NET_TAG_MAX 32u

/* Flag bits of GROUP_INFO. */
#define RR_NET_GROUP_CLUSTER 1u
#define RR_NET_GROUP_DEFAULT 2u
#define RR_NET_GROUP_DEGRADED 4u
#define RR_NET_GROUP_HOSTED 8u
#define RR_NET_GROUP_TRANSFER 16u

#define RR_NET_LEADER_TRANSFER_FIXED 8u
#define RR_NET_LEADER_TRANSFER_OK_BYTES 16u

/*
 * FOUND frames. The tool sends them to every named node. The node limit equals the largest group
 * (16 members); the tool founds with 3 or 5 voters; a joiner list carries the voters of the cluster.
 */
#define RR_NET_FOUND_NODES_MAX 16u
#define RR_NET_FOUND_NODES_MIN 3u
#define RR_NET_FOUND_VOTERS_MIN 2u
#define RR_NET_FOUND_PREPARE_FIXED 6u
#define RR_NET_FOUND_NODE_FIXED 3u
#define RR_NET_FOUND_COMMIT_BYTES 8u
#define RR_NET_FOUND_ID_BYTES 4u

/*
 * Cluster-wide settings: a block of count (1), then per setting a key id (2) and a value (8). Every
 * key appears once. Each range is a limit of this server, not of a standard.
 */
#define RR_NET_SETTING_ENTRY_BYTES 10u
#define RR_NET_SETTINGS_COUNT 4u
#define RR_NET_SETTING_MAX_FRAME_BYTES 1u
#define RR_NET_SETTING_MAX_INFLIGHT_APPENDS 2u
#define RR_NET_SETTING_MIN_VOTERS 3u
#define RR_NET_SETTING_MAX_GROUPS 4u

#define RR_NET_MAX_FRAME_BYTES_MIN 65536u
#define RR_NET_MAX_FRAME_BYTES_MAX 8388608u
#define RR_NET_MAX_FRAME_BYTES_DEFAULT 262144u
#define RR_NET_MAX_INFLIGHT_APPENDS_MIN 1u
#define RR_NET_MAX_INFLIGHT_APPENDS_MAX 1024u
#define RR_NET_MAX_INFLIGHT_APPENDS_DEFAULT 4u
#define RR_NET_MIN_VOTERS_MIN 2u
#define RR_NET_MIN_VOTERS_MAX 5u
#define RR_NET_MIN_VOTERS_DEFAULT 3u
#define RR_NET_MAX_GROUPS_MIN 1u
#define RR_NET_MAX_GROUPS_MAX 256u
#define RR_NET_MAX_GROUPS_DEFAULT 16u /* a guess: the idle cost of a group is not measured */

/* Flag bits of MEMBER_ADD. */
#define RR_NET_MEMBER_READ_ONLY 1u

/* Flag bits of SAMPLE_OK. */
#define RR_NET_SAMPLE_VALUE_OMITTED 1u
#define RR_NET_NODE_LIST_OK_MAX \
	(RR_NET_NODE_LIST_OK_FIXED + 1u + RR_NET_SETTINGS_COUNT * RR_NET_SETTING_ENTRY_BYTES +          \
	 RR_NET_NODES_MAX * (RR_NET_NODE_ROW_FIXED + RR_NET_HOST_MAX))

/* Flag bits of a NODE_LIST_OK row, its state for no report, and its age for no report. */
#define RR_NET_NODE_VOTING 1u
#define RR_NET_NODE_LEADER 2u
#define RR_NET_NODE_SELF 4u
#define RR_NET_NODE_READ_ONLY 8u
#define RR_NET_NODE_FOUNDED 16u /* NODE_LIST_OK SELF row only: the founding list is applied */
#define RR_NET_NODE_GROUP_NOT_OPEN 32u /* GROUP_INFO rows only: the member reported the group */
#define RR_NET_NODE_STATE_UNKNOWN 255u
#define RR_NET_NODE_AGE_NONE 0xFFFFFFFFu

/* States of HEALTH_OK. */
#define RR_NET_HEALTH_STATE_OK 0u
#define RR_NET_HEALTH_STATE_DEGRADED 1u
#define RR_NET_HEALTH_STATE_UNHEALTHY 2u

/* Reason bits of HEALTH_OK. */
#define RR_NET_HEALTH_EXT_MISSING 1u  /* an enabled extension is not loaded */
#define RR_NET_HEALTH_APPLY_STOPPED 2u /* the apply is stopped for that extension */
#define RR_NET_HEALTH_GROUP_NOT_OPEN 4u /* a data group that lists the node is not open on it */
#define RR_NET_HEALTH_CLUSTER_HELD_OUT 8u /* the node lost its cluster group copy */
#define RR_NET_HEALTH_LOG_FULL 16u /* the log of a group on the node waits for disk space */
#define RR_NET_HEALTH_INDEX_STALLED 32u /* an index of a sealed file is not written for 60 s */
#define RR_NET_HEALTH_SEGMENT_STALLED 64u /* a group's segments wait for disk space or memory */

/* Flag bits of TOPIC_EXT. FORCE is also byte 35 of TOPIC_CREATE. TOPIC_EXT_OK has only DRY_RUN. */
#define RR_NET_EXT_DRY_RUN 1u
#define RR_NET_EXT_FORCE 2u

/* Flag bit of TOPIC_CREATE, next to FORCE. */
#define RR_NET_TOPIC_NEW_GROUP 4u

/* Flag bits: NOT_HOSTED only in TOPIC_DROP_OK, ABORT_TXNS only in TOPIC_DROP. */
#define RR_NET_DROP_DRY_RUN 1u
#define RR_NET_DROP_NOT_HOSTED 2u /* the answering node does not run the group: counts not read */
#define RR_NET_DROP_ABORT_TXNS 4u /* the drop may abort the transactions of the topic */

/* Flag bits of TOPIC_ALTER, and of TOPIC_ALTER_OK for the first; NOT_HOSTED only in the OK. */
#define RR_NET_ALTER_DRY_RUN 1u
#define RR_NET_ALTER_CONFIRM_REDUCTION 2u
#define RR_NET_ALTER_NOT_HOSTED 4u /* the answering node does not run the group: no detach_* */

/* Mask bits of TOPIC_ALTER and TOPIC_ALTER_OK. */
#define RR_NET_ALTER_RETENTION 1u
#define RR_NET_ALTER_MAX_MESSAGE 2u
#define RR_NET_ALTER_SEGMENT 4u

/* Most messages in one PUBLISH frame, so that its reply fits in a reply body. */
#define RR_NET_PUBLISH_COUNT_MAX 512u

#define RR_NET_BEGIN_FIXED 8u
#define RR_NET_BEGIN_OK_BYTES 8u
#define RR_NET_PUBLISH_FIXED 8u
#define RR_NET_PUBLISH_OK_FIXED 8u
#define RR_NET_TXN_ID_BYTES 12u
#define RR_NET_COMMIT_BYTES (4u + RR_NET_TXN_ID_BYTES)
#define RR_NET_COMMIT_OK_BYTES 12u
#define RR_NET_ROLLBACK_BYTES (4u + RR_NET_TXN_ID_BYTES)
#define RR_NET_ROLLBACK_OK_BYTES 4u
#define RR_NET_PREPARE_BYTES 4u
#define RR_NET_PREPARE_OK_BYTES (4u + RR_NET_TXN_ID_BYTES)

#define RR_NET_SUB_NAME_BYTES 127u
#define RR_NET_SUBSCRIBE_FIXED 20u
#define RR_NET_SUBSCRIBE_OK_BYTES 32u
#define RR_NET_MESSAGE_FIXED 28u
#define RR_NET_BATCH_FIXED 24u
#define RR_NET_BATCH_ENTRY_FIXED 18u
#define RR_NET_ACK_BYTES 20u
#define RR_NET_SEEK_BYTES 20u
#define RR_NET_SEEK_OK_BYTES 16u
#define RR_NET_PING_BYTES 8u

/* Most entries in one BATCH frame. */
#define RR_NET_BATCH_COUNT_MAX 4096u

/* Values of the form byte of SUBSCRIBE: what the server sends. Fixed for the subscription. */
#define RR_NET_SUB_MESSAGE 0u
#define RR_NET_SUB_BATCH 1u

/*
 * Values of the start byte of SUBSCRIBE. A name with a usable cursor opens on it with any start.
 * EARLIEST and LATEST move a cursor behind retention unless a consumer holds the stream, and LATEST
 * the cursor of an unused name.
 */
#define RR_NET_START_RESUME 0u
#define RR_NET_START_EARLIEST 1u
#define RR_NET_START_LATEST 2u

/* Values of the kind byte of SEEK. */
#define RR_NET_SEEK_SEQUENCE 0u
#define RR_NET_SEEK_EARLIEST 1u
#define RR_NET_SEEK_LATEST 2u
#define RR_NET_SEEK_TIME 3u

/* Bits of a flags byte of MESSAGE, BATCH and a BATCH entry. */
#define RR_NET_DELIVER_REDELIVERED 1u
#define RR_NET_DELIVER_TXN_FIRST 2u
#define RR_NET_DELIVER_TXN_LAST 4u

/* Values of the mode byte of PUBLISH. */
#define RR_NET_PUBLISH_ALONE 0u
#define RR_NET_PUBLISH_IN_TXN 1u

/* Values of the ack byte of PUBLISH. Inside a transaction the reply always comes. */
#define RR_NET_ACK_COMMIT 1u
#define RR_NET_ACK_NONE 2u

/* Values of a status byte of PUBLISH_OK. */
#define RR_NET_MSG_OK 0u
#define RR_NET_MSG_CONFLICT 1u

/* Operations of an ACL_CHANGE row. */
#define RR_NET_ACL_OP_ADD 1u
#define RR_NET_ACL_OP_REMOVE 2u
#define RR_NET_ACL_OP_REMOVE_PRINCIPAL 3u

/* Bits of the actions byte of an ACL frame. */
#define RR_NET_ACL_PUBLISH 1u
#define RR_NET_ACL_CONSUME 2u
#define RR_NET_ACL_ADMIN 4u
#define RR_NET_ACL_MONITOR 8u

/* Values of the encryption byte of TOPIC_CREATE. */
#define RR_NET_ENC_DEFAULT 0u
#define RR_NET_ENC_ON 1u
#define RR_NET_ENC_OFF 2u

typedef enum rr_net_frame_type {
	RR_NET_FRAME_HELLO = 1,         /* the first frame of a node link: who is calling */
	RR_NET_FRAME_CONSENSUS = 2,     /* one rr_consensus_msg_t (net/msg.h) */
	RR_NET_FRAME_FRAGMENT = 3,      /* a piece of a large CONSENSUS body */
	RR_NET_FRAME_CURSOR_UPDATE = 4, /* a follower's latest cursors for the leader */
	RR_NET_FRAME_LEASE_REQUEST = 5, /* a node's consumers that want the active role */
	RR_NET_FRAME_LEASE_RELEASE = 6, /* a consumer of a node that gives the active role up */
	RR_NET_FRAME_EXT_LOADED = 7,    /* a node's loaded extension names for the leader */
	RR_NET_FRAME_NODE_HEALTH = 8,   /* a node's health state for its peers */
	RR_NET_FRAME_READ_INDEX = 9,    /* a node asks the leader for an index to wait for */
	RR_NET_FRAME_READ_INDEX_OK = 10, /* the leader's index, after a quorum confirmed it */
	RR_NET_FRAME_MEMBERS_ASK = 11,  /* a node with no cluster leader asks for the member list */
	RR_NET_FRAME_MEMBERS = 12,      /* a node's applied cluster member list, the answer */

	RR_NET_FRAME_CLIENT_HELLO = 16,    /* the first frame of a client connection */
	RR_NET_FRAME_SERVER_HELLO = 17,    /* the reply to CLIENT_HELLO */
	RR_NET_FRAME_ERROR = 18,           /* a failed request: an error code and no text */
	RR_NET_FRAME_REDIRECT = 19,        /* this node does not serve it: where to go instead */
	RR_NET_FRAME_TOPIC_CREATE = 20,    /* admin request */
	RR_NET_FRAME_TOPIC_CREATE_OK = 21, /* the topic exists */
	RR_NET_FRAME_ACL_CHANGE = 22,      /* admin request: a batch of rule changes, all or nothing */
	/* 23 is retired: never reuse it */
	RR_NET_FRAME_ACL_LIST = 24,        /* any client: read one rule */
	RR_NET_FRAME_ACL_OK = 25,          /* the change is applied */
	RR_NET_FRAME_ACL_RULE = 26,        /* the reply to ACL_LIST */
	RR_NET_FRAME_BEGIN = 27,           /* open the transaction of this connection */
	RR_NET_FRAME_BEGIN_OK = 28,        /* the transaction is open */
	RR_NET_FRAME_PUBLISH = 29,         /* messages, alone or in the open transaction */
	RR_NET_FRAME_PUBLISH_OK = 30,      /* one status per message */
	RR_NET_FRAME_COMMIT = 31,          /* commit the transaction */
	RR_NET_FRAME_COMMIT_OK = 32,       /* the transaction is committed */
	RR_NET_FRAME_ROLLBACK = 33,        /* discard the transaction */
	RR_NET_FRAME_ROLLBACK_OK = 34,     /* the transaction is gone */
	RR_NET_FRAME_PREPARE = 35,         /* make the open transaction durable, not yet decided */
	RR_NET_FRAME_PREPARE_OK = 36,      /* the transaction is prepared: its id */
	RR_NET_FRAME_SUBSCRIBE = 37,       /* start or resume a named subscription */
	RR_NET_FRAME_SUBSCRIBE_OK = 38,    /* the subscription id and its cursor */
	RR_NET_FRAME_MESSAGE = 39,         /* pushed: one message */
	RR_NET_FRAME_BATCH = 40,           /* pushed: a run of messages */
	RR_NET_FRAME_ACK = 41,             /* cumulative ack, no reply */
	RR_NET_FRAME_SEEK = 42,            /* move the cursor */
	RR_NET_FRAME_SEEK_OK = 43,         /* the cursor moved */
	RR_NET_FRAME_PING = 44,            /* either side: are you there? The token comes back */
	RR_NET_FRAME_PONG = 45,            /* the answer to a PING */
	RR_NET_FRAME_TOPIC_LIST = 46,      /* request: read one topic the principal may see */
	RR_NET_FRAME_TOPIC_INFO = 47,      /* the reply to TOPIC_LIST */
	RR_NET_FRAME_TOPIC_DROP = 48,      /* request: drop a topic, or ask what a drop would remove */
	RR_NET_FRAME_TOPIC_DROP_OK = 49,   /* the reply to TOPIC_DROP */
	RR_NET_FRAME_TOPIC_ALTER = 50,     /* request: change topic settings, or ask what it would do */
	RR_NET_FRAME_TOPIC_ALTER_OK = 51,  /* the reply to TOPIC_ALTER */
	RR_NET_FRAME_TOPIC_EXT = 52,       /* request: enable or disable extensions on a topic */
	RR_NET_FRAME_TOPIC_EXT_OK = 53,    /* the reply to TOPIC_EXT */
	RR_NET_FRAME_EXT_COMMAND = 54,     /* request: call an op of an extension */
	RR_NET_FRAME_EXT_COMMAND_OK = 55,  /* the reply to EXT_COMMAND */
	RR_NET_FRAME_EXT_REJECTED = 56,    /* the reply to a PUBLISH that a validate hook rejected */
	RR_NET_FRAME_HEALTH = 57,          /* request: the health of this node */
	RR_NET_FRAME_HEALTH_OK = 58,       /* the reply to HEALTH */
	RR_NET_FRAME_NODE_LIST = 59,       /* request: the members and their health */
	RR_NET_FRAME_NODE_LIST_OK = 60,    /* the reply to NODE_LIST */
	RR_NET_FRAME_SAMPLE = 61,          /* request: one committed message of a topic */
	RR_NET_FRAME_SAMPLE_OK = 62,       /* the reply to SAMPLE */
	RR_NET_FRAME_MEMBER_ADD = 63,      /* request: add a node to the group */
	RR_NET_FRAME_MEMBER_PROMOTE = 64,  /* request: make a caught-up member a voter */
	RR_NET_FRAME_MEMBER_REMOVE = 65,   /* request: remove a node from the group */
	RR_NET_FRAME_MEMBER_OK = 66,       /* the reply to the three MEMBER requests */
	RR_NET_FRAME_FOUND_PREPARE = 67,   /* request: hold a member list on a forming node */
	RR_NET_FRAME_FOUND_COMMIT = 68,    /* request: save the held list and start as a member */
	RR_NET_FRAME_FOUND_ABORT = 69,     /* request: drop the held list */
	RR_NET_FRAME_FOUND_OK = 70,        /* the reply to the three FOUND requests */
	RR_NET_FRAME_SETTING_SET = 71,     /* request: change one cluster-wide setting */
	RR_NET_FRAME_SETTING_OK = 72,      /* the reply to SETTING_SET */
	RR_NET_FRAME_GROUP_LIST = 73,      /* request: read one group by index */
	RR_NET_FRAME_GROUP_INFO = 74,      /* the reply to GROUP_LIST */
	RR_NET_FRAME_LEADER_TRANSFER = 75, /* request: move the leader of a group to a voter */
	RR_NET_FRAME_LEADER_TRANSFER_OK = 76, /* the transfer started */
	RR_NET_FRAME_VERSION_REFUSED = 77  /* the reply to a CLIENT_HELLO below the node's versions */
} rr_net_frame_type_t;

/* Codes of an ERROR frame. Codes marked retry may succeed when the client tries again. */
typedef enum rr_net_error_code {
	RR_NET_ERR_BAD_REQUEST = 1,           /* malformed or unsupported request */
	RR_NET_ERR_DENIED = 2,                /* the principal may not do this */
	RR_NET_ERR_TOPIC_EXISTS = 3,          /* the name or id is taken */
	RR_NET_ERR_NO_LEADER = 4,             /* retry: no leader is known */
	RR_NET_ERR_TOO_MANY_CONNECTIONS = 5,  /* the node is at max_connections */
	RR_NET_ERR_BUSY = 6,                  /* retry: not taken (never logged, or entry cut) */
	RR_NET_ERR_INTERNAL = 7,              /* the node failed: the outcome may be unknown */
	RR_NET_ERR_ACL_VERSION = 8,           /* the ACL table changed: read it and try again */
	RR_NET_ERR_NOT_FOUND = 9,             /* the rule does not exist */
	RR_NET_ERR_LIMIT = 10,                /* a fixed capacity is full */
	RR_NET_ERR_UNKNOWN_TOPIC = 11,        /* the topic does not exist, in current cluster state */
	RR_NET_ERR_MESSAGE_TOO_LARGE = 12,    /* key plus value is above the topic limit */
	RR_NET_ERR_TXN_TOO_LARGE = 13,        /* the transaction passes a size or count limit */
	RR_NET_ERR_TXN_ABORTED = 14,          /* the transaction is gone: timeout or leader change */
	RR_NET_ERR_TXN_UNKNOWN = 15,          /* no open transaction, or an id the node does not know */
	RR_NET_ERR_TXN_COMMITTED = 16,        /* ROLLBACK of a transaction that is already committed */
	RR_NET_ERR_UNKNOWN_SUBSCRIPTION = 17, /* the subscription id is not open on this connection */
	RR_NET_ERR_CURSOR_BEHIND_RETENTION = 18, /* the next message was deleted by retention */
	RR_NET_ERR_TOPIC_DELETED = 19,           /* the topic of the subscription was dropped */
	RR_NET_ERR_TOPIC_VERSION = 20,           /* the topic settings changed: read them and try again */
	RR_NET_ERR_CONFIRM_REQUIRED = 21,        /* the change loses something and was not confirmed */
	RR_NET_ERR_CONFLICT = 22,                /* a PREPARE holds a message id that is already taken */
	RR_NET_ERR_EXT_MISSING = 23,             /* an extension is not loaded on a node */
	RR_NET_ERR_EXT_UNKNOWN_OP = 24,          /* no such extension or op, or it is not enabled on the topic */
	RR_NET_ERR_EXT_FAILED = 25,    /* an extension of the topic failed on this node: publishes refused */
	RR_NET_ERR_NOT_ACCEPTING = 26, /* retry elsewhere: this node takes no clients without admin or monitor */
	RR_NET_ERR_MEMBER_EXISTS = 27, /* the node is already a member */
	RR_NET_ERR_NOT_MEMBER = 28,    /* the node is not a member */
	RR_NET_ERR_NOT_CAUGHT_UP = 29, /* retry later: the node has not caught up with the log */
	RR_NET_ERR_MEMBER_IS_LEADER = 30, /* the leader cannot be removed: retry after another leads */
	RR_NET_ERR_MEMBER_ID_CONFLICT = 31, /* another member has the id of this address */
	RR_NET_ERR_FORMING = 32,            /* retry later: this node waits to be founded */
	RR_NET_ERR_NOT_FORMING = 33,        /* a FOUND request to a node that is already a member */
	RR_NET_ERR_SELF_NOT_IN_LIST = 34,   /* the address of this node is not in the member list */
	RR_NET_ERR_FOUND_MISMATCH = 35,     /* FOUND_COMMIT without a held list, or another list */
	RR_NET_ERR_MIN_VOTERS_FLOOR = 36,   /* the removal would leave fewer voters than min_voters */
	RR_NET_ERR_MIN_VOTERS_ABOVE = 37,   /* min_voters above the voters: add-node first */
	RR_NET_ERR_TXN_GROUPS = 38,         /* the topics of a transaction are in two groups */
	RR_NET_ERR_GROUP_EXISTS = 39,       /* TOPIC_CREATE with NEW_GROUP: the group name is taken */
	RR_NET_ERR_NOT_VOTER = 40,          /* the node is a member of the group without a vote */
	RR_NET_ERR_NO_CANDIDATE = 41,       /* no other voter is healthy and caught up */
	RR_NET_ERR_FOUNDED = 42,            /* retry later: this node saved its list and restarts */
	RR_NET_ERR_STOPPING = 43,           /* retry elsewhere: this node stops, request not taken */
	RR_NET_ERR_STANDBY = 44             /* seek later: another consumer is active, or no lease yet */
} rr_net_error_code_t;

#endif
