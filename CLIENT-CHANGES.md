# Changes for client and SDK authors

This file lists every change that a client can see: the client protocol, the C client API in
`include/ratchet/client/rr_client.h`, and server behavior on client requests. Read it to learn
what changed since the last commit your SDK was checked against.

Until 0.1 every format and the client protocol stay at version 1, so no version number tells you
that something changed. This file does.

## What is listed

- Protocol: client frames, their fields and limits, error codes, and `SERVER_HELLO` values.
- C API: functions, structs, constants, and the rules for freeing what a call returns.
- Server behavior: anything a client can observe on a request that already exists, such as a name
  that is now refused, a new redirect, or a changed limit or default.

Frames between nodes are not listed: no client sends or receives them.

## How to read an entry

Each entry has the date, where the change came in, and the kind of change. An entry names its
pull request, as `PR 295`: the merge commit does not exist yet when the entry is written.
Older entries name the merge commit. "Impact" is one of:

- Required: an SDK that does nothing may misbehave.
- Optional: something new an SDK may support.
- None: listed for completeness.

The exact byte layouts stay in `include/ratchet/net/protocol.h`, section "Client protocol". An
entry names the frames and points there; it does not copy the layout.

## Baseline

Before the first entry below, the reference is `protocol.h` and `rr_client.h` at commit `b4001d7`
(2026-12-05). Changes before that commit are not listed.

## Changes

Newest first.

### 2026-12-23 · PR 600 · Protocol, C API and server behavior: a topic drop needs consent to abort transactions

- Protocol: new request flag bit `RR_NET_DROP_ABORT_TXNS = 4` in `TOPIC_DROP`: the drop may abort
  the open and prepared transactions of the topic. A dry run takes the bit and ignores it.
- Server behavior: a `TOPIC_DROP` without the bit is refused with `CONFIRM_REQUIRED`, and nothing is
  dropped, when the node that serves it knows of an open or prepared transaction of the topic. That
  is the leader of the topic's data group, before its `REDIRECT` to the cluster leader, or the
  cluster leader. Before, the drop aborted the transactions with no word. A transaction that starts
  while the drop runs can still be aborted, see `KNOWN-LIMITATIONS.md`.
- C API: `rrc_topic_drop` gains the argument `int abort_transactions`, after `dry_run`. The text of
  `RRC_SRV_CONFIRM_REQUIRED` is "the change loses something and needs confirmation".
- Impact: required. A caller of `rrc_topic_drop` passes the new argument to compile. An SDK offers
  the consent to its users: without it a drop fails while a transaction uses the topic.

### 2026-12-23 · PR 571 · Server behavior: a SEEK answered BUSY that applies later restarts the stream; EARLIEST and LATEST do not move a cursor under a live consumer

- Server behavior: a `SEEK` answered `BUSY` at its deadline may still take effect later. The
  stream then starts again from the seek target in the new generation: the messages sent before
  come again with the redelivered flag, and acks are recorded from there. Before, delivery went on
  in the old generation and every ack was dropped. The same holds for any move of the cursor that
  applies under an active consumer.
- Server behavior: a `SUBSCRIBE` with start `EARLIEST` or `LATEST` on a name whose cursor is
  behind retention no longer moves the cursor while another consumer holds the stream. It is
  answered `SUBSCRIBE_OK` with the cursor and generation unchanged, and waits as a standby. Before,
  it moved the cursor to a new generation and the acks of the live consumer were dropped. `RESUME`
  on such a cursor is still refused with `CURSOR_BEHIND_RETENTION`.
- Server behavior: such a standby takes over on the unchanged cursor. When the other consumer left
  without an ack past the deleted messages, the standby is ended at once with
  `CURSOR_BEHIND_RETENTION`. Before, it took over and got messages. In the C library
  `rrc_consumer_next` returns `RRC_ERR_ENDED` and does not reconnect.
- Impact: an SDK or application that subscribes with `EARLIEST` or `LATEST` must expect
  `CURSOR_BEHIND_RETENTION` on an open subscription. Close that connection first, then subscribe
  again on a new one with the same start: the cursor then moves. While the old connection is open
  its ended subscription still holds the stream, and the new one only stands by. In the C library,
  call `rrc_consumer_close` before `rrc_consumer_open`. An SDK must also follow the generation of
  each `MESSAGE` and `BATCH` and ack in it. No frame, error code or limit changes.

### 2026-12-23 · PR 587 · Server behavior: a drop that deletes a group is answered while the disk is full

- Server behavior: the drop of the last topic of a group no longer waits for free disk space when
  the group has many writes that wait for it. Before, the node answered no request, of any group,
  until space was free, so requests timed out.
- Impact: none. No frame, error code or limit changes.

### 2026-12-23 · PR 575 · C API behavior: rrc_consumer_next reports a dead connection only when nothing was read

- C API: `rrc_consumer_next` no longer returns `RRC_ERR_TIMEOUT`, or reconnects, when a frame was
  waiting unread after 3 x `keepalive_ms` or more: the PONG to its own PING, or a PING of the
  server. It hit a caller that polls with a zero or short timeout and pauses that long between
  calls. Such a call now waits for the time it has left and returns `RRC_OK`, keeps the connection
  and the delivered range, and `rrc_consumer_ack` of a sequence from before the pause is sent. A
  connection that is really silent is reported dead as before. The text in `rr_client.h` already
  said so and does not change.
- Impact: none. No frame, error code or limit changes.

### 2026-12-23 · PR 574 · C API behavior: a failed redirect and a connection ended by the node no longer leave a dead connection

- C API behavior: a request whose redirect target cannot be opened still returns the status of
  that open (`RRC_ERR_IO`, `RRC_ERR_TIMEOUT`, `RRC_ERR_TLS` and so on). The link is closed, and the
  next call, `rrc_publish_send` included, opens it again to the node the connection was on. Before,
  every later call returned `RRC_ERR_IO` without dialing. `rrc_redirect_target` names the target;
  `rrc_peer_host` and `rrc_peer_port` name the node the connection was on.
- C API behavior: an `ERROR` with request id 0 on a serving connection (the node stopped accepting
  clients, `NOT_ACCEPTING`) gives `RRC_ERR_SERVER` with its code on a request, was
  `RRC_ERR_PROTOCOL`. The link is closed and the next call opens it again; while the node still
  refuses, that call gets the refusal of the hello. `rrc_publish_poll` answers every unanswered
  publish `RRC_ERR_SERVER` with `server_error` set to that code, was `RRC_ERR_PROTOCOL`.
  `rrc_not_taken` is still 0 for `RRC_SRV_NOT_ACCEPTING`.
- Impact: optional. No frame, error code or limit changes. An SDK should treat an `ERROR` with
  request id 0 as the end of the connection and report its code.

### 2026-12-23 · PR 572 · Server behavior: a connection reuses the place of an ended subscription

- Server behavior: a connection holds at most 8 open subscriptions. One that the node ended with
  `TOPIC_DELETED` or `DENIED` no longer counts: a later `SUBSCRIBE` on the same connection is
  served. One that ended with `CURSOR_BEHIND_RETENTION` or `INTERNAL` still counts until the
  connection closes, and its name cannot be subscribed again on that connection:
  open a new connection. Before, the ninth `SUBSCRIBE` in the life of a connection got
  `SUBSCRIBE_OK` and no message. A `SUBSCRIBE` that arrives while all 8 places are still taken and
  passes the node's count ends the connection with `ERROR` `LIMIT`, request id 0.
- Server behavior: with three or more subscriptions on one connection, the subscriptions now take
  turns. The order of frames between subscriptions changes; the order inside one subscription does
  not.
- Impact: none for a client that opens one subscription per connection. A client with several
  subscriptions on one connection treats `LIMIT` with request id 0 as the end of the connection.

### 2026-12-23 · PR 570 · Server behavior: a reload does not turn the topic encryption default on without a key

- Server behavior: a reload of a config file that turns file encryption on, on a node that runs
  without a key, no longer switches the topic default to encrypted. A `CREATE_TOPIC` that leaves
  encryption to the default kept failing with `BAD_REQUEST` until the restart; it now uses the
  running default, so the topic is created and is not encrypted. The node logs that
  `[topic_defaults] encryption` needs a restart.
- Impact: none. No frame, error code or limit changes.

### 2026-12-23 · PR 568 · Server behavior: a retention cut no longer hides messages inside the retention window

- Server behavior: after a retention cut on a topic with several partitions, the first sequence
  of the topic is the highest first sequence of the kept files over the partitions that have a
  file past retention. Before, a partition with no file to cut could raise it: when its first
  message ever came late, every lower sequence was hidden, and a consumer below it was closed with
  `CURSOR_BEHIND_RETENTION` although the messages were inside the retention window.
- Server behavior: the dry run of `TOPIC_ALTER` with a shorter retention reports
  `detach_messages` on the same basis, so the count can be lower than before. It no longer fails
  when one segment file of the topic has a damaged first block.
- Server behavior: a segment file with a damaged first block no longer stops the retention of its
  topic. The other partitions are cut, and the damaged file is deleted once a later file of its
  partition is older than the retention.
- Impact: none. No frame, error code or limit changes. A consumer sees fewer
  `CURSOR_BEHIND_RETENTION` closes.

### 2026-12-23 · PR 577 · Protocol and server behavior: a node that was never added takes its saved member list again

- Server behavior: a node that saved a member list as a learner, that no leader ever reached and
  that holds no copy of a data group, answers `FOUND_OK` to a `FOUND_PREPARE` with the same nodes,
  voters and settings, in any order, and to its `FOUND_COMMIT`. It saves nothing and does not
  restart. Before, it answered `NOT_FORMING`. Any other node with a saved list, and any other list, still gets `NOT_FORMING`,
  and so does `FOUND_ABORT`.
- C API behavior: `rrc_found_joiner` returns `RRC_OK` with `prepared` 1 for such a node, so the
  caller goes on to `rrc_node_add`. No signature, struct or constant changes.
- Tools: `rr_cluster add-node` can be run again after a run that ended before the node was added,
  while the members, voters and settings of the cluster are unchanged. A node that was a member
  before must still be wiped.
- Impact: optional. No frame, error code or limit changes.

### 2026-12-19 · PR 403 · Server behavior: COMMIT_OK no longer waits for the segment write

- Server behavior: a publish or a transaction COMMIT is answered once its log entry is durable and
  the node decided it. The messages are written to the topic segments after that, on the store
  thread of the group or on a writer thread. Before, a node with `writer_threads = 0` (the
  default) wrote them first. A consumer gets a message once it is written, so it may get it a
  moment after the publisher has its `COMMIT_OK` or `PUBLISH_OK`.
- Impact: none. No frame, error code or limit changes. A test that reads right after a publish
  waits for the delivery; it does not assume the message is there at the answer.

### 2026-12-19 · PR 390 · Protocol, C API and server behavior: REDIRECT names the group and the role, max_redirects 0 does not follow

- Protocol: `REDIRECT` is request id (4), term (8), group id (4), port (2), role (1), host length
  (1), host. `RR_NET_REDIRECT_FIXED` is 20, was 15. Group id 0 is the cluster group, else the data
  group of the request; a request for a topic that does not exist, or without a right on it, names
  the default group (1), as it is sent there. Role `RR_NET_REDIRECT_LEADER` (1): the target leads
  the group; `RR_NET_REDIRECT_MEMBER` (2): another member that serves the request (a subscription
  or a sample). A decoder refuses any other role.
- Server behavior: a member that a node picks for a reader and that leads the group is now named
  with role 1, so a client never takes a follower for the leader.
- C API: `rrc_options_set_max_redirects` 0 now means do not follow (was: 5). A new options object
  holds 5. With 0, a request that gets a `REDIRECT` returns `RRC_ERR_REDIRECT`, keeps the link
  open, and `rrc_redirect_target` names the node. `rrc_consumer_open` refuses 0 with
  `RRC_ERR_ARG`: the server picks the node that serves a consumer.
- C API: `rrc_redirect_target` now gives the last `REDIRECT` the connection got, followed or not;
  before, only one that `rrc_publish_poll` gave. New `rrc_redirect_group` (`RRC_GROUP_NONE` with
  none), `rrc_redirect_term` (0 with none) and `rrc_redirect_leads` (1 when the target leads the
  group). A `REDIRECT` whose request id is not the request's is `RRC_ERR_PROTOCOL`.
- C API: the text of `RRC_ERR_REDIRECT` is "the node does not serve the request and named another".
- Impact: required. An SDK decodes the new `REDIRECT` layout and keeps a route only from role 1,
  by group, keeping the higher term. An SDK that set max_redirects 0 to mean the default sets 5.
  Optional: keep one connection per node and do not follow, using the group and role.

### 2026-12-18 · PR 359 · Protocol, C API and server behavior: protocol version negotiation, VERSION_REFUSED, deprecation in SERVER_HELLO

- Protocol: the `CLIENT_HELLO` version is the highest version the client speaks. The `SERVER_HELLO`
  version is the agreed one: the highest the node speaks at or below the client's. It may be lower
  than what the client sent, and every later frame of the connection is in that version. A version
  is `major << 8 | minor`, each 0.y a major: release 0.1 is 1, still the only version.
- Protocol: new frame `VERSION_REFUSED` (77), the answer to a `CLIENT_HELLO` below the node's
  lowest version: lowest (2), highest (2). The node closes after it. Constants
  `RR_NET_CLIENT_VERSION_MIN` and `RR_NET_VERSION_REFUSED_BYTES`.
- Server behavior: a `CLIENT_HELLO` above 1 now gets `SERVER_HELLO` 1 and is served in version 1;
  before, `ERROR BAD_REQUEST` and a close. A `CLIENT_HELLO` of 0 gets `VERSION_REFUSED` {1, 1};
  before, `ERROR BAD_REQUEST`.
- Protocol: fixed in every version, so any client always gets an answer from any node: the hello
  exchange uses frame header version 1, `CLIENT_HELLO` is 8 bytes, the version is the first word of
  `SERVER_HELLO`, and `VERSION_REFUSED` and `ERROR` keep their layouts.
- Protocol: `SERVER_HELLO` is 44 bytes, was 40. The reserved word after the version is now flags,
  with `RR_NET_SERVER_HELLO_DEPRECATED` (1): nodes of a later release refuse the agreed version.
  Appended: last version (2), the first release of the last major that still accepts it (0.2 is 2,
  every 2.x is `0x0200`), nonzero exactly when the flag is set; then reserved (2), zero. A decoder
  refuses any other flag bit, a last version that does not match the flag, and a nonzero reserved
  word. No node sets the flag yet: it needs a node that speaks two versions.
- C API: new status `RRC_ERR_VERSION` (-15): the node and the library share no protocol version.
  `rrc_not_taken` is 0 for it.
- C API: `rrc_connect_ex` takes a fourth argument, `rrc_versions_t *node_versions` (NULL ok): on
  `RRC_ERR_VERSION` the node's range, `{0, max}` when the node named only its highest. New struct
  `rrc_versions_t` {min, max}, `rrc_last_node_versions` (the range after a request that opened the
  link again), `rrc_protocol_versions` (the library's own range) and `rrc_conn_deprecated` (1 and
  the last version when the agreed version is deprecated; each open of the link sets it again).
  The library prints nothing.
- Tools: on `RRC_ERR_VERSION` the tools print the node's range and which side to upgrade (exit 1);
  on a deprecated version one line on stderr after the command, exit code unchanged.
- Impact: required. An SDK sends its highest version, accepts a `SERVER_HELLO` version from its
  lowest up to the one it sent, decodes `VERSION_REFUSED` at the hello, decodes the 44-byte
  `SERVER_HELLO` with its flags, and logs a warning when `DEPRECATED` is set.

### 2026-12-18 · PR 356 · Protocol, C API and server behavior: SEGMENT_STALLED, a failed group writer no longer stops the node

- A writer of the topic segments of a data group that finds the disk full in `data_dir`, or no
  memory, now keeps its write and tries it again every second. Until it succeeds the node does not
  lead that group (a leader hands it to another voter), cannot be elected in it and applies none of
  its entries; it resumes without a restart. Before, the group was held out until rrd restarted
  (a full disk) or rrd stopped (no memory).
- Any other writer failure holds the group out on that node until rrd restarts, and the node keeps
  serving its other groups. Before, a failure other than an I/O error or damage stopped rrd.
- Protocol: new reason bit `RR_NET_HEALTH_SEGMENT_STALLED` (64) in `HEALTH_OK` and the rows of
  `NODE_LIST_OK`, with state `DEGRADED`.
- C API: new reason bit `RRC_HEALTH_SEGMENT_STALLED` (64) of `rrc_health`.
- `rr_health` prints `segment writes stalled` (exit 6, degraded); `rr_cluster list-nodes` shows
  the reason.
- Impact: optional. Show the new reason bit. Requests to a group whose leader stalled see the
  same redirects and `NO_LEADER` answers as during any leader change.

### 2026-12-18 · PR 355 · C API and build: library file per minor, rejection by pointer, functions in the patch rule

- The library file carries the minor while the major is 0: `librr_client.so.0.1` (soname) and
  `librr_client.0.1.dylib` (install name `@rpath/librr_client.0.1.dylib`) instead of
  `librr_client.so.0` and `librr_client.0.dylib`. A program linked against 0.1 loads any 0.1.x
  release and no other minor. The unversioned `librr_client.so` / `librr_client.dylib` link and
  pkg-config (`Version: 0.1.0`, `-lrr_client`) are unchanged. Impact: required: relink programs
  built against the old library; a loader that names `librr_client.so.0` or `librr_client.0.dylib`
  (the Python SDK does) no longer finds it under that name.
- `rrc_rejection_t`: `ext` and `text` are `const char *` into the connection instead of
  `char[RRC_EXT_NAME_MAX + 1]` and `char[RRC_EXT_TEXT_MAX]`, and `code` moved after them (324 to 24
  bytes on 64-bit). Both are `""` when `code` is 0, also before the first request. They stay valid
  until `rrc_close`; the next request or rejected publish answer changes them. Impact: required:
  code that takes `sizeof` of the arrays or copies the struct breaks; code that reads the strings
  still compiles.
- The patch rule now covers functions: a patch release never changes or removes a function of
  `rr_client.h` (it may add one), as it never changes a public struct. `rr_client.h` states this,
  and how its objects and results are made and read, at the top. Impact: None.
- `rrc_sample_t.message_id` is declared `[RRC_ID_BYTES]` (16, as before), as in `rrc_message_t`.
  Impact: None.

### 2026-12-18 · PR 352 · C API: consumer options object, library-owned batch, ack by sequence

- `rrc_consumer_options_t` is no longer a struct the caller fills: it is an opaque object. Make one
  with `rrc_consumer_options_new`, set it with `rrc_consumer_options_set_batch_max_messages` (0 to
  `RRC_BATCH_MESSAGES_MAX`), `_set_batch_max_bytes`, `_set_start` (`RRC_START_*`),
  `_set_keepalive_ms` (0, or `RRC_CONSUMER_KEEPALIVE_MIN_MS` to `_MAX_MS`) and `_set_nodes` (copies
  an `rrc_node_addrs_t`, so the caller may free it at once; NULL clears it), and release it with
  `rrc_consumer_options_free` (safe with NULL). A setter returns `RRC_ERR_ARG` for a NULL object or
  a bad value and keeps the old value then; `_set_nodes` returns `RRC_ERR_NOMEM` when the copy
  fails. A new object holds the defaults. `rrc_consumer_open` keeps its signature; an open never
  changes the object, so one object may serve many opens on several threads. Impact: required:
  code that declares or fills the struct no longer compiles.
- `rrc_consumer_next(consumer, timeout_ms, const rrc_batch_t **out)`: the batch belongs to the
  consumer. On `RRC_OK` `*out` points at it, with `count` 0 when nothing came (never NULL); on any
  failure `*out` is NULL; a NULL out is `RRC_ERR_ARG`. The batch and its messages stay valid until
  the next `rrc_consumer_next`, `rrc_consumer_seek` or `rrc_consumer_close`, as the messages did
  before; `rrc_consumer_ack` and `rrc_consumer_ping` leave them alone. Impact: required.
- `rrc_batch_t` keeps `count`, `first_sequence` and `last_sequence` and is read by const pointer;
  `messages`, `generation_` and `epoch_` are gone. Read message i with the new
  `const rrc_message_t *rrc_batch_message(const rrc_batch_t *batch, size_t i)` (NULL for a NULL
  batch or i at or past count). Impact: required.
- `rrc_message_t` loses its private `headers_` and `headers_len_`; `payload_tag` moves after
  `header_count`, so the struct is 88 bytes on 64-bit systems instead of 104. A message must come
  from `rrc_batch_message` for `rrc_message_header`. Impact: required: code that copies a message
  or builds one by hand no longer works.
- `rrc_consumer_ack(consumer, uint64_t sequence)` acknowledges up to a sequence; acknowledge a
  batch with its `last_sequence`. `rrc_consumer_ack_to` is removed. `RRC_ERR_ARG` for a NULL
  consumer, sequence 0, or a sequence above every one the consumer got. Impact: required.
- Behavior: an ack is sent for a sequence that the consumer got since its last connection, seek
  or move by the server; any other one is `RRC_OK` and sends nothing, as a stale batch was before.
  New: a sequence from before a reconnect or a seek is sent once the new connection or generation
  delivered it again (before, a batch of the old connection or generation was never sent). The
  ack still says what is true: that message, at that place, was processed. A caller that seeks
  back to process messages again must not acknowledge sequences from before the seek. Impact:
  none for a caller that acknowledges batches as it reads them.
- `rrc_sample(conn, topic, budget, rrc_sample_t **out)`: on `RRC_OK` `*out` is a sample that the
  caller owns and releases with `rrc_sample_free`, or NULL when the topic holds no message; on any
  failure `*out` is NULL. The sample stays valid after the next request and after `rrc_close`.
  `rrc_sample_t` is read by pointer: `found` is gone (NULL means no message), as are the private
  `headers_`, `headers_len_` and `data_`; fields are reordered against padding.
  `rrc_sample_header` and `rrc_sample_free` keep their signatures. Impact: required.
- Behavior: `rrc_consumer_open` no longer checks option values (the setters do), and returns
  `RRC_ERR_ARG` for a NULL out as before. Impact: none.

### 2026-12-18 · PR 351 · C API: rrc_publish_poll gives one answer by pointer

- `rrc_publish_poll(conn, wait_ms, &done)` gives the next answer, in send order, as a
  `const rrc_publish_done_t *` that the library owns, or NULL when no answer came within `wait_ms`
  (at once when none is unanswered). The `out`, `cap` and `count` arguments are gone: call it again
  for the next answer, with `wait_ms` 0 to take only what has come. A NULL `conn` or `out` is
  `RRC_ERR_ARG`. Impact: required: calls with the old arguments no longer compile.
- The answer stays valid until the next `rrc_publish_poll` or `rrc_close`; `rrc_publish_send` and
  other calls on the connection leave it. `rrc_last_rejection` and `rrc_redirect_target` now
  always describe the answer just given. Impact: required: an SDK that kept answers in its own
  array copies each one before the next poll.
- `rrc_publish_done_t` keeps its members; it is read by pointer and only grows at the end.
  Impact: none.
- `rrc_header_t` never changes, like `struct iovec`: callers keep building arrays of it. The
  library checks its layout at build time. Impact: none.

### 2026-12-18 · PR 348 · C API: topic, node, group and ACL lists are list objects

- `rrc_topic_list`, `rrc_node_list`, `rrc_group_list` and `rrc_acl_list` give an opaque list
  instead of an array and a count: `rrc_topic_list(conn, pattern, &list)`,
  `rrc_node_list(conn, &list)`, `rrc_group_list(conn, &list)` and
  `rrc_acl_list(conn, principal, &list, &version)`. The caller owns the list: it stays valid after
  the next request and after `rrc_close`, until the caller frees it. On success the list may be
  empty, never NULL; on failure `*out` is NULL. A NULL `out` is `RRC_ERR_ARG`. Impact: required:
  calls with the old arguments no longer compile.
- New types `rrc_topic_list_t`, `rrc_node_list_t`, `rrc_group_list_t` and `rrc_acl_list_t`, each
  read with `rrc_<x>_list_count(list)` (0 for NULL) and `rrc_<x>_list_at(list, i)` (a const
  element pointer, NULL for a NULL list or `i` at or past the count), and freed with
  `rrc_<x>_list_free` (safe with NULL). `rrc_topic_free`, `rrc_node_free`, `rrc_group_free` and
  `rrc_acl_free` are gone. Impact: required.
- `rrc_topic_list_sort_by_name(list)` sorts a topic list by name in place; a pointer taken with
  `_at` before the sort points at another topic after. Impact: optional.
- `rrc_group_member(group, i)` reads member `i` of a group that `rrc_group_list_at` gave; NULL for
  a NULL group or `i` at or past `member_count`. The `members` field of `rrc_group_t` is gone.
  Impact: required.
- The element structs stay public and are read by const pointer only. Their strings belong to the
  list: `rrc_topic_info_t` `name` and `group`, `rrc_node_t` `host` (`""` when `port` is 0),
  `rrc_group_t` `name`, `leader_host` and `zone` (`""` when unknown or not set) and
  `rrc_acl_rule_t` `principal` and `topic` are `const char *`, never NULL. The fixed arrays
  `extensions` of a topic and `tags` of a group are `const char *const *`, NULL when their count
  is 0. Fields are reordered against padding. Impact: required: code that copies an element keeps
  pointers into the list, and `sizeof` of each struct changed.
- `rrc_acl_list`: `version` may be NULL. Impact: optional.
- Fixed: `rrc_acl_list` failed with `RRC_ERR_PROTOCOL` when any rule it read had a principal
  pattern longer than about 990 bytes (the limit is 2048), and `rrc_topic_list` when a topic
  answer passed 1024 bytes (a long name and group with long extension names). Both now read
  answers up to the protocol limits. Impact: none: no change is needed in an SDK.

### 2026-12-17 · PR 341 · C API: admin inputs are objects, admin results are read by pointer

- Inputs that were structs the caller filled are now opaque objects, each with `_new`, `_free`
  (safe with NULL) and one setter per value. A setter returns `RRC_ERR_ARG` for a NULL object or a
  bad value and keeps the old value then; strings are copied, so the caller's buffers may go at
  once. One object may serve many calls. Impact: required: code that declares or fills these
  structs no longer compiles.
  - `rrc_topic_options_t` (for `rrc_topic_create`): `rrc_topic_options_set_partitions`,
    `_set_max_message_bytes`, `_set_segment_bytes`, `_set_retention_ms`, `_set_encryption`
    (`RRC_ENC_DEFAULT`, `RRC_ENC_ON` or `RRC_ENC_OFF`), `_add_extension` (1 to `RRC_EXT_NAME_MAX`
    bytes, at most `RRC_EXTS_MAX`), `_set_force` and `_set_group(opts, group, create)` (a valid
    topic name, or NULL with create 0 for the default group).
  - `rrc_topic_change_t` (for `rrc_topic_alter`): `rrc_topic_change_set_expected_version` (not 0),
    `_set_retention_ms`, `_set_max_message_bytes` and `_set_segment_bytes`. Each value setter also
    marks the value as changed: the `mask` field is gone.
  - `rrc_topic_ext_change_t` (for `rrc_topic_ext`): `rrc_topic_ext_change_set_expected_version`
    (not 0), `_enable`, `_disable` (a name already in either list is refused) and `_set_force`.
  - `rrc_acl_batch_t` replaces the `rrc_acl_row_t` array of `rrc_acl_change`, whose rows and count
    arguments become one batch: `rrc_acl_batch_new`, `rrc_acl_batch_add(batch, op, principal,
    topic, actions)` and `rrc_acl_batch_free`. A row is checked when it is added, by the rule the
    server applies; the row above `RRC_ACL_BATCH_MAX` is refused. `rrc_acl_row_t` is removed.
  - `rrc_node_addrs_t` replaces the `rrc_found_node_t` array and count of `rrc_found_prepare`,
    `rrc_found_wait` and `rrc_consumer_options_t.nodes`: `rrc_node_addrs_new`,
    `rrc_node_addrs_add(addrs, host, port)` and `rrc_node_addrs_free`, at most
    `RRC_NODE_ADDRS_MAX` (16). `rrc_found_node_t` and `rrc_consumer_options_t.node_count` are
    removed.
  - `rrc_found_settings_t` replaces the `rrc_cluster_settings_t` input of `rrc_found_prepare`:
    `rrc_found_settings_new` fills the defaults, `rrc_found_settings_set_max_frame_bytes`,
    `_set_max_inflight_appends`, `_set_min_voters` and `_set_max_groups` take the ranges of the
    `RRC_*_MIN` and `RRC_*_MAX` constants.
- `rrc_cluster_settings_default(rrc_cluster_settings_t *)` is replaced by
  `const rrc_cluster_settings_t *rrc_cluster_settings_defaults(void)`: the values a new
  `rrc_found_settings_t` holds, owned by the library, never NULL. Impact: required.
- Admin results are read by pointer: the out argument is `const T **` and points at a result that
  the connection owns. It stays valid until the next request on that connection or `rrc_close`;
  copy what you keep. `*out` is NULL when the call fails, and out may be NULL. This covers
  `rrc_topic_create` (`rrc_topic_created_t`), `rrc_topic_drop` (`rrc_topic_drop_info_t`),
  `rrc_topic_alter` (`rrc_topic_alter_info_t`), `rrc_topic_ext` (`rrc_topic_ext_info_t`),
  `rrc_ext_call` (`rrc_ext_result_t`), `rrc_leader_transfer` (`rrc_leader_transfer_t`),
  `rrc_acl_change` (`rrc_acl_changed_t`), `rrc_cluster_settings` (`rrc_cluster_settings_t`) and
  `rrc_found_joiner` (`rrc_found_joiner_t`, set whatever the status once the member list was
  read). `rrc_topic_drop_info_t.group` and `rrc_ext_result_t.text` are now `const char *` into
  the same result. Impact: required.
- `rrc_found_wait` gives `rrc_found_wait_t **out`, a result the library allocates on `RRC_OK` and
  `RRC_ERR_TIMEOUT` and `rrc_found_wait_free` releases (safe with NULL). Its per-node fields
  `answered`, `listed` and `reported` are `uint32_t` masks, bit i for the node added i-th, in
  place of the `node[]` array of flags. Impact: required.
- Behavior: `rrc_found_prepare` now returns `RRC_ERR_ARG` for `min_voters` above voters, as it was
  documented to; before, the request was sent. `rrc_found_joiner` takes a NULL out; before, it
  returned `RRC_ERR_ARG`. `rrc_topic_alter` and `rrc_topic_ext` return `RRC_ERR_ARG` for a change
  with no expected version; before, version 0 was sent. A consumer node is checked as a founding
  node is: a host with a character that no host name or address has, or an address already in the
  list, is refused by `rrc_node_addrs_add`; before, `rrc_consumer_open` checked only for an empty
  host and port 0. Impact: none for valid input.

### 2026-12-17 · PR 333 · C API: the connection options are an opaque object

- `rrc_options_t` is no longer a struct the caller fills: it is an opaque object. Make one with
  `rrc_options_new`, set it with `rrc_options_set_node(opts, host, port)`,
  `rrc_options_set_tls(opts, cert_file, key_file, ca_file)`, `rrc_options_set_server_id`,
  `rrc_options_set_timeout_ms` and `rrc_options_set_max_redirects`, and release it with
  `rrc_options_free` (safe with NULL). `rrc_connect`, `rrc_connect_ex`, `rrc_consumer_open`,
  `rrc_found_joiner` and `rrc_found_wait` keep their signatures and take the object. Impact:
  required: code that declares or fills the struct no longer compiles.
- Each setter copies its strings, so the caller's buffers may go at once. A setter returns
  `RRC_ERR_ARG` for a NULL object or a bad value (a host that is empty or longer than
  `RRC_NODE_HOST_MAX`, port 0, a TLS path that is NULL or empty, a server_id that is empty or
  longer than `RRC_ACL_PRINCIPAL_MAX`) and `RRC_ERR_NOMEM` when a copy fails, and keeps the old
  value then. `NULL` server_id checks only the chain, as before; timeout 0 and max_redirects 0 still
  mean 10,000 ms and 5.
- A connect never changes the object: one object may serve many connects, on several threads,
  while no thread sets it.
- Behavior: `rrc_connect` and `rrc_consumer_open` return `RRC_ERR_ARG` for an object with no node
  or no TLS files set. A host longer than `RRC_NODE_HOST_MAX` (the DNS limit) is now refused by
  `rrc_options_set_node` for every call; before, only `rrc_consumer_open` refused it, and
  `rrc_connect` failed later with `RRC_ERR_IO`. Impact: none for valid input.

### 2026-12-17 · PR 328 · C API behavior: a consumer reconnect round starts past the last failure

- `rrc_consumer_next` on a closed connection still dials one round with no sleep, but a round
  after a failed one now starts at the address after the last one tried and goes around the list,
  instead of always at the node that served last. Calls with `timeout_ms` 0, or behind a node that
  hangs until `rrc_options_t.timeout_ms`, now reach `opts->host` and `copts->nodes` in turn. A
  round after a connection that worked starts at that node, as before. Result codes, the time
  bounds and `rrc_consumer_reconnects` do not change; `rrc_consumer_peer_host` and
  `rrc_consumer_peer_port` after a failed round name the address that round tried last. Impact:
  optional. A wrapper that waits before `rrc_consumer_next` only to give the round time to reach
  another node can call it with 0.

### 2026-12-17 · PR 322 · C API behavior: the OpenSSL error queue is emptied around TLS calls

- The library empties the calling thread's OpenSSL error queue before each TLS read, write and
  handshake, and when it closes a link. An OpenSSL error that the caller left queued no longer
  turns a timeout into `RRC_ERR_IO` on OpenSSL 3.x, and `rrc_close` of a link that the node reset
  no longer leaves an error queued for the caller. Impact: none, unless a program keeps its own
  OpenSSL errors queued across a librr_client call: read them before the call. (A failed call
  emptied the queue before this change too.)

### 2026-12-17 · PR 318 · Build: the version text in pkg-config and every tool

- `librr_client.pc` and `librr_protobuf.pc` have a new variable `version_string`, the text of
  `rrc_version_string()` for that build: `pkg-config --variable=version_string librr_client`.
  `Version:` keeps the numbers (`0.1.0`), so `>= 0.1.0` checks keep working on main. Impact:
  optional.
- `--version` of `rrd`, `rr_bench` and every tool, and the footer of every man page, now show the
  same text as `rrc_version_string()` (`0.1-dev+<commit>` on main) instead of `0.1.0`. Impact:
  none, unless a script compares that output with the numbers.

### 2026-12-16 · PR 302 · C API: version with patch and dev flag, rrc_version_string

- `rrc_version()` and `RRC_VERSION` are packed anew: major in bits 16-30, minor in 8-15, patch in
  0-7, and `RRC_VERSION_DEV_FLAG` (bit 31) for a development build (main, or a release branch
  between releases). Impact: required for a binding that compares the packed value: 0.1 was
  `0x00000001`, a release 0.1.0 is now `0x00000100`, and a build of main `0x80000100`.
- New macros `RRC_VERSION_PATCH`, `RRC_VERSION_DEV` and `RRC_VERSION_DEV_FLAG`. The version macros
  now come from `rr_client_version.h`, which the build writes and installs beside `rr_client.h`;
  `rr_client.h` includes it. Impact: none for a program that includes `rr_client.h`.
- New `rrc_version_string()`: the version as text for people, "0.1.1" for a release,
  "0.1.0-dev+<commit>" for a release branch between releases, "0.1-dev+<commit>" for main. Never
  parse it. Impact: optional.
- From the first release on, a patch release never changes the size or the members of a public
  struct (RELEASING.md). A binding written for a release accepts the same major and minor with
  the dev flag clear, and refuses a development build unless it was built from the same commit.

### 2026-12-16 · PR 298 · C API: publish without waiting for each answer

- New: `rrc_publish_send` writes one PUBLISH and returns, with a caller tag;
  `rrc_publish_poll` gives the answers later in send order as `rrc_publish_done_t` (tag,
  status, result, server error, extension code); `rrc_publish_pending` counts the unanswered
  ones. At most `max_in_flight` of `rrc_server_info` are unanswered on a connection. Each
  answer still comes after the commit: durability is as for `rrc_publish`.
- New statuses: `RRC_ERR_FULL` (-12, the window is full, nothing sent), `RRC_ERR_PENDING` (-13,
  any other request on a connection with unanswered publishes, nothing sent) and
  `RRC_ERR_REDIRECT` (-14, in an answer: the node does not lead the topic). The async path never
  follows a redirect: `rrc_redirect_target` names the node, and the link stays open.
- A lost link answers every unanswered publish with `RRC_ERR_IO`, `RRC_ERR_TIMEOUT` or
  `RRC_ERR_PROTOCOL`: publish them again with the same ids. The next send opens the link again.
- `rrc_last_rejection` also holds the last rejection that `rrc_publish_poll` gave.
- `rrcf_send` and `rrcf_recv_wait` (rr_bench only) return `RRC_ERR_PENDING` the same way.
- No protocol change: it uses the server's pipelining (`[server] client_max_in_flight`).
- Impact: optional. An SDK that maps `rrc_status_t` must know the three new values.

### 2026-12-16 · 41ec0d8 · Protocol and C API: INDEX_STALLED

- The id index of a sealed partition file is now written by a background thread of the node.
  When one has waited 60 s or more (disk errors, a hung disk), the node's health is `DEGRADED`
  with the new reason bit until it is written.
- Protocol: new reason bit `RR_NET_HEALTH_INDEX_STALLED` (32) in `HEALTH_OK` and the rows of
  `NODE_LIST_OK`. The node keeps serving: duplicate checks stay right.
- C API: new reason bit `RRC_HEALTH_INDEX_STALLED` (32) of `rrc_health`.
- `rr_health` prints `index writes stalled` (exit 6, degraded); `rr_cluster list-nodes` shows
  the reason.
- Impact: optional. Show the new reason bit.

### 2026-12-16 · 040b7ad · C API and server behavior: RRC_ERR_TLS when a node refuses the client certificate

- Before: a node that refused the client certificate (from a CA it does not trust, revoked,
  expired, or none) made `rrc_connect`, `rrc_consumer_open` and any later call return
  `RRC_ERR_IO`, as for a dropped connection. With TLS 1.3 the client finishes its handshake
  before the node checks the certificate, so the node's alert arrives on the first read.
- Now the library reads the alert: a certificate alert from the node (bad, unsupported,
  revoked, expired or unknown certificate, unknown CA, certificate required) is
  `RRC_ERR_TLS`. Other alerts and failures keep their status. The `RRC_ERR_TLS` comment says
  "TLS files or handshake failed, or the node refused the certificate".
- A consumer: `rrc_consumer_open` and a reconnect inside `rrc_consumer_next` return
  `RRC_ERR_TLS` when the last node they tried refused the certificate. The library still
  dials again on the next call (it never stops a consumer for this); the caller decides
  whether to go on. A `RRC_ERR_TLS` on a live link does not start a second dial within the
  same call, as `RRC_ERR_IO` does.
- Server: after it refuses a client certificate, the node sends the alert, closes its sending
  side, and reads and drops what the client sends until the client closes or
  `handshake_timeout` passes. Before, it closed at once; with the client's first request still
  unread that reset the connection, and Linux then dropped the alert (`RRC_ERR_IO` again). A
  client that closes on the alert, as librr_client does, waits for nothing.
- No protocol change. The tools exit 3 for both statuses, as before.
- Impact: Required for an SDK that maps `RRC_ERR_IO` to a retryable connection error and tests
  a refused certificate (it now gets `RRC_ERR_TLS`). Optional otherwise.

### 2026-12-16 · 13dd4bf · Protocol, server behavior and C API: STANDBY for a seek from a standby

- Before: a `SEEK` from a consumer that is not the active one of its subscription name was
  answered `BAD_REQUEST`, the same code as a bad argument.
- Protocol: new error code `STANDBY` (`RR_NET_ERR_STANDBY` 44). No frame layout changes.
- Server behavior: a `SEEK` of any kind (`TIME` included) from a consumer that is not active
  now gets `STANDBY`. That is a second consumer of the name while another one is active, one
  that lost the role (for example its node lost contact with the group), and also a consumer
  that has just opened: every new subscription stands by until the server applies its lease,
  even when it is the only consumer of the name. The subscription and the connection stay; seek
  again later. The role is checked before the arguments, so a standby gets `STANDBY` also for a
  sequence that would be a bad request. The place does not move: a standby never moves the
  active consumer. Every other `BAD_REQUEST` of `SEEK` stays (a sequence of 0 or past the end,
  an unknown kind, a bad frame).
- C API: `RRC_SRV_STANDBY` (44). `rrc_consumer_seek` returns `RRC_ERR_SERVER` with
  `rrc_consumer_server_error` = `RRC_SRV_STANDBY` in these cases. `rrc_not_taken` stays 0 for
  it: a standby may wait for hours, so it is not a "repeat soon" code. `rrc_server_strerror`
  has its text.
- Impact: Required for an SDK that keeps an exhaustive table of error codes, or that treats
  `BAD_REQUEST` on a seek as "standby" (for example a short retry right after the open: retry
  `STANDBY` instead). Optional otherwise: the ERROR frame passes any code through, so an older
  client sees 44 as an unknown server error.

### 2026-12-15 · 21405ea · Server behavior and C API: a repeated header name is refused

- Before: a PUBLISH could repeat a header name, and `rrc_publish` sent such headers.
- Server behavior: a PUBLISH whose header block repeats a name is refused with `BAD_REQUEST`,
  alone or in a transaction (which aborts, as for the other header rules). Names compare without
  case: `Trace-Id` repeats `trace-id`. No new error code and no frame change.
- C API: `rrc_publish` returns `RRC_ERR_ARG` for a repeated name, compared the same way, and
  sends nothing. This replaces "a name may repeat" in the entry that added headers to
  `rrc_publish`.
- Write header names in lower case: the server keeps and delivers the bytes as published, so a
  consumer sees the case the publisher chose.
- Messages already stored, consume and sample are unchanged: a stored message with a repeated
  name is delivered as it was.
- Impact: Required for an SDK that lets a caller repeat a name; check it before sending, or map
  the refusal. None otherwise.

### 2026-12-15 · 6da5263 · C API: rrc_sample returns message headers

- Before: `rrc_sample` dropped the header block that SAMPLE_OK carries ("Headers are not
  returned").
- Now `rrc_sample_t` gains `header_count` and two private fields (`headers_`, `headers_len_`);
  the struct grows from 104 to 120 bytes on 64-bit platforms. New `rrc_sample_header(s, index,
  &h)` returns header `index` in the order of the publish, as views valid until
  `rrc_sample_free`. `RRC_ERR_ARG` for a NULL argument or an index at or above `header_count`.
  The headers are there also when `value_omitted` is set: the budget counts the key and the
  headers before the value. `header_count` is 0 when nothing was found and after
  `rrc_sample_free`. Each live sample holds up to 5,410 more bytes, a copy of the block.
- No protocol or server change: SAMPLE_OK always carried the block.
- Impact: Optional. Code that allocates `rrc_sample_t` needs a rebuild for the new size.

### 2026-12-15 · 2459857 · Protocol: pipelining, SERVER_HELLO max in flight

- Protocol (Required): `SERVER_HELLO` grows from 36 to 40 bytes: `max in flight (4)` is
  appended (`RR_NET_SERVER_HELLO_BYTES` 40). Decoders stay strict: a 36-byte hello is CORRUPT for
  the decoders from 2459857 on, and a 40-byte hello for older ones. An SDK and every fake server
  that builds a hello by hand must change with the server.
- Protocol (Optional): a client may send up to `max in flight` requests before it reads a reply
  (1 to `RR_NET_CLIENT_IN_FLIGHT_MAX` 256; `[server] client_max_in_flight`, default 16). ACK and a
  PUBLISH with ack mode NONE count; PING and PONG do not. Replies come in request order; feed
  frames (BATCH, an ERROR of a subscription) may come between replies. The node takes the
  requests of one connection in send order, and the publishes it takes for one group commit in
  that order; a refused publish (BUSY, LOG_FULL, a veto) was not taken, and its retry lands after
  later ones that were. A client that needs strict order across retries keeps one publish per
  group in flight.
- Protocol (Optional): only BEGIN, PUBLISH, COMMIT, ROLLBACK, PREPARE, ACK, HEALTH, TOPIC_LIST,
  ACL_LIST, NODE_LIST, GROUP_LIST and SAMPLE pipeline. Any other request is taken alone: read
  only when nothing is in flight, nothing read after it until its reply is sent, and no feed
  frame sent while it is in flight. Two cluster changes sent back to back on one connection no
  longer meet BUSY from the first one.
- Server behavior (None): past the limit, or while a large request (body over
  `client_large_publish_threshold`, default 4 KB) beyond the first of its connection waits for
  `client_large_publish_memory`, the node stops reading the connection (TCP backpressure). It
  never refuses a request for that, and no error code is new.
- C API (Optional): `rrc_server_info_t` gains `uint32_t max_in_flight` at the end. The librr_client
  API still sends one request at a time.

### 2026-12-15 · 72343d1 · C API: message headers on rrc_publish and consumed messages

- Before: `rrc_publish` always sent an empty header block, and `rrc_consumer_next` dropped the
  header block of each delivered message. No C call could send or read headers.
- Now `rrc_publish` takes two more parameters after `value_len`: `const rrc_header_t *headers`
  and `size_t header_count` (NULL and 0 for none). The headers are sent in their order; a name
  may repeat. New `rrc_header_t` (name, name length, value, value length) and the constants
  `RRC_HEADER_NAME_MAX` (32), `RRC_HEADER_VALUE_MAX` (512), `RRC_HEADERS_MAX` (8) and
  `RRC_HEADER_BROKER_PREFIX` (`"rr."`), the same limits as the server's.
- New `RRC_ERR_ARG` cases of `rrc_publish`, checked before anything is sent: `headers` NULL with
  a count, more than 8 headers, a NULL name, a name that is empty, longer than 32 bytes, has a
  byte outside `[A-Za-z0-9._-]` or starts with `rr.` in any case, a value above 512 bytes, a NULL
  value with a length. The server would answer each of them with `BAD_REQUEST`; it still checks.
- `rrc_message_t` gains `header_count` and two private fields (`headers_`, `headers_len_`); the
  struct grows from 88 to 104 bytes on 64-bit platforms. New `rrc_message_header(m, index, &h)`
  returns header `index` as views into the batch, valid as long as the key and value.
  `RRC_ERR_ARG` for a NULL argument or an index at or above `header_count`. Names that start
  with `rr.` are the broker's; the broker adds none today.
- No protocol or server change: the PUBLISH record and the BATCH entry always carried the block.
- Impact: Required for every caller of `rrc_publish`: add `NULL, 0` before `result`. Optional
  otherwise: a consumer may read the headers.

### 2026-12-15 · b7d21a5 · C API: a consumer reconnects; rrc_consumer_ping

- Before: after any failure other than an end for good, the connection of an `rrc_consumer_t`
  stayed closed, and every later `rrc_consumer_next`, `ack`, `ack_to` and `seek` returned
  `RRC_ERR_IO`: the caller closed the consumer and opened a new one. A pushed `STOPPING` came
  back as `RRC_ERR_SERVER` from `next` in the same way. After a refused seek that read past a
  batch, the next `next` returned `RRC_ERR_IO`. The library sent no PING of its own.
- Now `rrc_consumer_next` on a closed connection dials one round: the node that served last (left
  out when it pushed `STOPPING`), `opts->host`, then the new `copts->nodes`, each address once.
  Each try follows redirects and subscribes with RESUME, whatever `copts->start` was, so
  messages that were not acknowledged come again (without the redelivered flag when another node
  sends them). The first try always runs; no later try starts after the call's `timeout_ms`; each
  is bounded by `rrc_options_t.timeout_ms`. The round never sleeps: when every try fails, `next`
  returns the last failure at once (classify it with `rrc_not_taken`). A refusal for good during
  the round ends the consumer with `RRC_ERR_ENDED`. A connection that drops during `next` (a
  failed read, a pushed error that is not an end, a dead keepalive) starts the round in the same
  call when time is left, at most one round per call; `RRC_ERR_PROTOCOL` makes no round in that
  call. The refused-seek case now reconnects and the read-past batches come again. `ack`,
  `ack_to`, `seek` and the new `rrc_consumer_ping` never dial: on a closed connection they return
  `RRC_ERR_IO`, and an ack of a batch from before a reconnect returns `RRC_OK` and sends nothing.
- New fields at the end of `rrc_consumer_options_t`: `keepalive_ms` (0 is 30,000 ms, else
  `RRC_CONSUMER_KEEPALIVE_MIN_MS` 100 to `RRC_CONSUMER_KEEPALIVE_MAX_MS` 3,600,000; the server's
  own minimum is 1,000), `nodes` and `node_count` (at most `RRC_CONSUMER_NODES_MAX`, 16, of
  `rrc_found_node_t`; copied at open). Inside `next` the library sends a PING after
  `keepalive_ms` with no frame, at most one per `keepalive_ms`, and calls the link dead after
  3 x `keepalive_ms` with no frame and a PING unanswered for `keepalive_ms`.
- New functions: `rrc_consumer_ping` writes one PING (for a caller that works on a batch longer
  than the server's keepalive; it does not help against `client_send_stall_ms`), and
  `rrc_consumer_reconnects` counts the reconnects of `next`.
- New `RRC_ERR_ARG` cases at open: `opts->host` longer than `RRC_NODE_HOST_MAX` (253, the DNS
  limit), a keepalive or node list out of range, `nodes` NULL with a count, a node with an empty
  or unterminated host or port 0.
- `rrc_consumer_peer_host` and `rrc_consumer_peer_port` name the node of the last connection,
  which after a failed round is the last one tried.
- Impact: Required for code that fills `rrc_consumer_options_t` by position: three fields were
  added, and `-Wmissing-field-initializers` flags a short positional initializer; use designated
  initializers or `{0}`. Optional otherwise: a caller that closes and reopens on a lost
  connection, `NO_LEADER`, `BUSY`, `STOPPING` or `NOT_ACCEPTING` keeps working, and may drop its
  own loop: pass `nodes`, call `next` again after a failure (with its own backoff for what
  `rrc_not_taken` marks), and read `rrc_consumer_reconnects` instead of counting opens. A caller
  that relied on `next` returning `RRC_ERR_IO` forever after a failure now sees it reconnect.

### 2026-12-15 · 9fe9e03 · Server behavior: each BATCH entry carries the redelivered flag

- Before: in a `BATCH` the server set `RR_NET_DELIVER_REDELIVERED` only in the head, from the
  first entry; the entry flags held only `TXN_FIRST` and `TXN_LAST`. `librr_client` reads the
  flag from each entry, so `rrc_message_t.redelivered` was 0 for every message of a batch.
- Now each entry has the flag when this node sent that message to the subscription before. The
  head flag and delivery count still follow the first entry. `MESSAGE` frames did not change.
- Impact: Required for an SDK that reads the head flag for the whole batch: read it per entry,
  since one batch can hold messages sent before and new ones. `librr_client` needs no change.

### 2026-12-15 · 7f8e24b · C API: rrc_consumer_open gives a refused hello's code

- Before: when the node refused the hello (for example with `STOPPING` during a restart) and
  `server_error` was not NULL, `rrc_consumer_open` read through a NULL connection and crashed
  the process.
- Now it returns `RRC_ERR_SERVER` with the hello's code in `*server_error`, as `rrc_connect_ex`
  does, and no consumer.
- Impact: Optional. An SDK that opened with `server_error` NULL to avoid the crash, and found
  the code another way, can pass `server_error` again.

### 2026-12-15 · 1897c7c · Protocol, C API and server behavior: a full log disk waits; LOG_FULL

- Before: a node whose log of a data group found the disk full held that group out until rrd
  restarted: its clients were redirected to the other nodes. A full disk in the cluster group's
  log stopped the node.
- Now the node keeps the group and waits for space. It does not stand for election in that group,
  and a node that leads it hands it to another healthy voter that has every committed entry.
  While the log waits, a write to the group on that node (`PUBLISH`, a transaction step, and for
  the cluster group a topic or ACL change) is answered `BUSY` at once, as during a leader transfer;
  after the hand-off it is redirected to the new leader as usual. Reads of entries already
  written go on. Once space is freed the node writes what waited and resumes, with no restart.
- Protocol: new reason bit `RR_NET_HEALTH_LOG_FULL` (16) in `HEALTH_OK` and the rows of
  `NODE_LIST_OK`. A node with it is `DEGRADED`, not `UNHEALTHY`: other nodes still send
  it readers.
- C API: new reason bit `RRC_HEALTH_LOG_FULL` (16) of `rrc_health`.
- `rr_health` prints `log disk full` and asks to free space in `txlog_dir` (exit 6, degraded);
  `rr_cluster list-nodes` shows the reason.
- Impact: optional. Show the new reason bit. An SDK that already retries `BUSY` needs nothing;
  a single node with a full disk answers `BUSY` until space is freed.

### 2026-12-15 · 982eb26 · C API: pkg-config modules librr_client and librr_protobuf

- C API: `cmake --install` puts `librr_client.pc` and `librr_protobuf.pc` in
  `<libdir>/pkgconfig`. `pkg-config --cflags --libs librr_client` gives the include root (for
  `<ratchet/client/rr_client.h>`) and `-L<libdir> -lrr_client`; `--variable=libdir` gives the
  library folder, which differs by distribution. `Version` is the project version. Neither
  module needs OpenSSL flags: the shared libraries link it themselves. Impact: Optional.

### 2026-12-15 · 4b594b3 · Server behavior: a client that reads nothing is cut by a stall time

- Before: one thread served each connection and wrote each reply or message with a blocking
  write of up to 10 s; a client that took no byte for 10 s during one write was closed. While
  the thread waited in a write it read nothing from the client.
- Now event loops (`[resources] network_threads`) serve the connections. What waits to go out
  sits in a send queue of up to `[server] client_send_buffer_bytes` (default 1MB, plus one whole
  frame). While the queue is full the server takes no new messages from the feeds of that
  connection and reads no request. A connection that takes no byte for
  `[server] client_send_stall_ms` (default 10000) while bytes wait is closed, and its
  unacknowledged messages are delivered again, as before.
- Order is kept: a reply goes out before any frame that its request caused (a `SEEK_OK` before
  the first `BATCH` of the new generation). An ACK, PING or PONG is read while earlier frames
  still wait to go out; any other request is read only once everything queued before it has
  gone to the socket, as when a write blocked before, so a request is never applied while its
  answer is stuck behind unsent frames.
- After a failed write the server still handles the whole ACKs it already received (at most
  64) and no other request, then closes.
- Impact: None. No frame, field or error code changed. A consumer may see its ACKs take effect
  while it is behind on reading, and a stalled client is cut after the configured time instead
  of a fixed 10 s.

### 2026-12-15 · c426c8a · C API: rrc_version

- C API: new `rrc_version()`: the version the loaded library was built as, packed as
  `RRC_VERSION_MAJOR << 16 | RRC_VERSION_MINOR`. It takes no arguments, allocates nothing and is
  safe from any thread. A binding that loads `librr_client` at runtime (Python `ctypes`) can call
  it first and refuse a library whose structs it was not written for. Impact: Optional.
- C API: new macro `RRC_VERSION`, the header's version packed the same way, so a C program can
  check that the library it loaded matches the header it compiled against:
  `rrc_version() == RRC_VERSION`. Impact: Optional.

### 2026-12-14 · f5f4cce · Server behavior: handshakes run side by side; no reset on a burst

- Before: the server ran one TLS handshake at a time. A client waited behind every connection
  still in its handshake, each for up to `[server] handshake_timeout`, and the listen queue held
  64 connections: a burst of connects past that was reset.
- Now handshakes run side by side, at most the client connection limits (`max_connections` plus
  both reserved values, as at start) plus 16 node links at once, and a new one starts only while
  fewer than 32 started in the last 100 ms. A slow or silent connection no longer delays others.
  Past either bound a new connection waits in the listen queue, where its `handshake_timeout` has
  not started; the queue asks the system for its maximum (Linux `net.core.somaxconn`, 4096 by
  default; macOS 128). It is not refused and gets no new error code.
- Impact: None. A client that connects during a burst or next to a slow peer sees a faster
  handshake and fewer resets.

### 2026-12-14 · 1c336e6 · C API behavior: a call answers once; rrc_not_taken

- C API behavior: the library no longer waits and retries inside a call. Before, a request that
  got `NO_LEADER` was sent again up to `max_redirects` (5) times with waits of 100 to 500 ms
  (1.5 s, on top of `timeout_ms`); `rrc_consumer_open` did the same for `BUSY` (up to 2.1 s) and
  `rrc_consumer_seek` for `NO_LEADER` (1.5 s). Now every refusal returns at once as
  `RRC_ERR_SERVER` with its code: `BUSY`, `STOPPING` and `NO_LEADER` after one exchange. A
  blocking call can no longer sleep for time its caller cannot stop. Redirects are still
  followed. Impact: Required for C callers that relied on the library to ride out an election:
  retry `NO_LEADER` (and `BUSY` on a consumer open) yourself, with your own wait and limit.
- C API: `max_redirects` now bounds only the redirects one request follows (default 5 kept);
  `RRC_ERR_REDIRECTS` is unchanged. Impact: None.
- C API: `rrc_consumer_open` refused with `BUSY` or `NO_LEADER` frees the consumer and closes
  its connection, as for every other failed open: open again to retry. `rrc_consumer_seek`
  refused with `NO_LEADER` keeps the subscription and the connection: seek again. Impact:
  Required, as above.
- C API: new `rrc_not_taken(status, server_error)`: 1 for `RRC_ERR_SERVER` with `RRC_SRV_BUSY`,
  `RRC_SRV_STOPPING` or `RRC_SRV_NO_LEADER` (the request was not taken: safe to send again),
  else 0. It sleeps and sends nothing. Impact: Optional.
- Tool behavior: the tools already retry these codes within `-t`; they now keep to `-t` (the
  library's `NO_LEADER` tries could pass it by about 1.5 s). `rr_health` on `NO_LEADER` now
  answers after one request, still with exit 3. Impact: None.

### 2026-12-14 · 57d03cc · C API and tool behavior: rrc_connect_ex, rrc_set_timeout; the tools retry what was not taken

- C API: new `rrc_connect_ex(opts, &conn, &server_error)`: as `rrc_connect`, and when the node
  refuses the hello (`RRC_ERR_SERVER`) it gives the code, `RRC_SRV_STOPPING` or
  `RRC_SRV_NOT_ACCEPTING`. Before, the code was lost with the connection. Impact: Optional.
- C API: new `rrc_set_timeout(conn, ms)`: changes the connect, read and write limit of an open
  connection (0 means 10,000), at once. Impact: Optional.
- Tool behavior: `rr_topic`, `rr_acl`, `rr_publish`, `rr_protobuf` and `rr_cluster` try a request
  again when the node did not take it: `BUSY`, `NO_LEADER` (after the library's own tries) and
  `STOPPING` (on a new connection to `--host`, also across a restart; a first connect refused with
  `STOPPING` too). Backoff from 100 ms, doubled to 1 s, plus up to a quarter at random. Each
  request may use all of `-t`: no try starts and no wait ends after it, and each try gets only the
  time left. The library's `NO_LEADER` tries can pass `-t` by about 1.5 s until issue 245. A
  timeout, a lost connection or any other refusal is never retried. `start-cluster` and
  `rr_health` (a probe) do not retry. Impact: None for SDKs; scripts that ran their own retry
  loop around a tool can drop it.
- Tool behavior: new exit code 8: the node did not take the request within `-t` (busy or
  stopping): nothing changed, run it again. Before, `BUSY` and `STOPPING` gave 1, and a
  `STOPPING` hello gave 1 as "cannot connect". `NO_LEADER` keeps 3. `rr_health` keeps 1.
  `rr_cluster add-node` while the cluster still lists the node (its drop has not applied) is now
  retried and gives 8, no longer 1. `rr_cluster resolve-txn` no longer says "the outcome is
  unknown" on a refusal. Impact: None for SDKs; scripts that test exit codes.

### 2026-12-14 · 698efba · Protocol, server behavior and C API: BUSY means not taken; STOPPING

- Protocol: `BUSY` (6) now has one meaning: the request was not taken (never logged, or its log
  entry was cut by a new leader). Retrying it is always safe. The one exception is `SEEK` (and the
  start of `SUBSCRIBE`), which keeps its 10 s bound and `BUSY`: a seek sets an absolute place, so
  the same seek is safe to repeat.
- Protocol: new error code `STOPPING` (43): the node is stopping and did not take the request.
  Retry on another node. It answers a new hello, a request sent during the drain (other than
  `HEALTH`, `ACK`, `CLOSE`, `ADMIT`, `EXT_BLOB`), a request queued but not yet run, and it is pushed
  (request id 0) to every subscription at the end of the drain. A consumer is not ended for good
  by it: subscribe again on another node from the cursor. A request that waited for a worker
  when the node stops is now answered `STOPPING`, no longer `BUSY`.
- Server behavior: before, a change (`TOPIC_CREATE`, `TOPIC_DROP`, `TOPIC_ALTER`, ACL changes,
  `EXT_ENABLE`, `COMMIT` and `PREPARE`, extension blob and file writes) whose log entry was not
  applied within 10 s was answered `BUSY`, though it might still commit. Now a logged change waits
  for its entry with no deadline and gets its definite answer (`CREATE_OK`, `TOPIC_EXISTS`, ...),
  however late. A topic change waits at most 10 s more for this node's data group to follow.
- Server behavior: when the outcome of a logged request cannot be known on this node (its group
  closes here, or the drain ends with the entry not applied), the node closes the connection with
  no reply. The client sees a closed connection (`RRC_ERR_IO`): the outcome is unknown.
- Server behavior: a node that is not the cluster leader and holds a change it could not finish
  now routes a new change (`REDIRECT` or `NO_LEADER`) instead of answering `BUSY`.
- Server behavior: on SIGTERM the node drains for up to `[server] shutdown_drain_ms` (default
  5000 ms) before it stops: waiting requests get their answers, deliveries pause, and the drain
  waits for consumers to acknowledge what was sent. Then each subscription gets `STOPPING`.
- C API: `RRC_SRV_STOPPING` (43) and its `rrc_server_strerror` text. The `RRC_SRV_BUSY` text is now
  "the node did not take the request: try again".
- C API: a request that returns `RRC_ERR_TIMEOUT` now closes the link (a late reply could
  otherwise pass for the reply of the next request). The next call on the connection opens it
  again to the same node. `RRC_ERR_TIMEOUT` and `RRC_ERR_IO` on a request mean the outcome is
  unknown.
- Extension ABI (defines only, ABI version unchanged): `RR_EXT_PROPOSE_UNKNOWN` (-7),
  `RR_EXT_PROPOSE_STOPPING` (-8), `RR_EXT_FILE_UNKNOWN` (-12), `RR_EXT_FILE_STOPPING` (-13), and
  `RR_EXT_RESULT_UNKNOWN` (-2) for an after hook whose client got no answer. `PROPOSE_BUSY` and
  `FILE_BUSY` no longer mean a late commit.
- Impact: required. An SDK that treats `BUSY` as "outcome unknown" can now retry it safely; an SDK
  must handle `STOPPING` as retryable on another node, and not as the end of a subscription. An
  SDK with a request timeout must drop the connection on a timeout, as the C library now does.

### 2026-12-14 · 7a08324 · Server behavior: EXT_COMMAND, SAMPLE and SEEK by TIME share workers

- Before: each connection ran its own extension command handler, `SAMPLE` read and `SEEK` by
  `TIME` scan on its own thread, so many clients ran them at the same time.
- Now a node runs them on `[resources] client_worker_threads` worker threads (default 2), in the
  order they arrive. A slow extension command can delay these requests of other clients until a
  worker is free. Frames, order on a connection and error codes do not change. A request that waits
  for a worker when the node stops is answered `BUSY`, as other requests not yet taken are.
- Impact: none. A client with a short timeout on these requests may see it hit while an
  extension command runs long.

### 2026-12-14 · 71611ac · Server behavior: an ACK sent before a connection fails is kept

- Before: when a write to a client failed (the client reset the connection, or did not read for
  10 s), the node closed the connection at once. Requests the client had sent before were never
  read. A consumer that acked and then closed with unread data (a TCP reset) could lose that ACK,
  most often while the node was blocked writing deliveries to it: the messages came again.
- Now the node first handles the whole `ACK` frames already received, at most 64, without
  waiting for more bytes, then closes. It stops at the first frame that is not a whole `ACK`. A
  request with a reply (`PUBLISH`, `COMMIT`, `SUBSCRIBE`, ...) is still not read, so it does not
  take effect.
- Impact: none. Delivery stays at least once; fewer messages come again after an abrupt close.

### 2026-12-14 · ee31242 · Server behavior and C API: SUBSCRIBE starts EARLIEST and LATEST

- Before, the start byte of `SUBSCRIBE` other than `RESUME` was refused with `BAD_REQUEST`, except
  `EARLIEST` on a name that had never acknowledged. A name whose next message retention deleted
  answered `CURSOR_BEHIND_RETENTION` to `RESUME` and `BAD_REQUEST` to the other starts, and could
  never be opened again: `SEEK` needs an open subscription.
- Now a name with a usable place opens there with any start (before: `BAD_REQUEST` for `EARLIEST`
  and `LATEST`), so a client may send the same start each time. On a name with no usable place:
  - `RESUME` is as before: a new name opens at the first message kept, and a place behind
    retention answers `CURSOR_BEHIND_RETENTION`.
  - `EARLIEST` moves a place behind retention to the first message kept: the deleted messages are
    skipped. A new name opens at the first message kept, as before.
  - `LATEST` moves the place to the last message: only messages published later come. On a new
    name this holds only when no consumer of the name is open; a second consumer stands by on the
    place as it is.
- A start that moves the place writes it as `SEEK` does: `SUBSCRIBE_OK` carries the new generation
  and cursor. It can answer `BUSY` when the move is not known to be written in time; the same
  `SUBSCRIBE` can be sent again.
- C API: `rrc_consumer_options_t` has a new last field `start`, with `RRC_START_RESUME` (0),
  `RRC_START_EARLIEST` and `RRC_START_LATEST`. Another value is `RRC_ERR_ARG`. Code that fills the
  struct by position must add the field.
- Impact: optional. An SDK can offer the start as an option of its consumer, and open with
  `EARLIEST` or `LATEST` after `CURSOR_BEHIND_RETENTION` when the application accepts the gap.
  Required only for an SDK that relied on `BAD_REQUEST` for these starts.

### 2026-12-13 · fba38fe · C API and tools: a request that runs out of NO_LEADER retries returns NO_LEADER

- Before, a request that got `NO_LEADER` on each of its `max_redirects` retries returned
  `RRC_ERR_REDIRECTS`, and `rrc_last_server_error` was `RRC_SRV_NONE`: a group with no leader
  looked like a redirect loop.
- Now the last answer decides. A request whose last answer was `NO_LEADER` returns
  `RRC_ERR_SERVER` with `rrc_last_server_error` = `RRC_SRV_NO_LEADER`, as `rrc_consumer_seek`
  already did. A request whose last answer was a `REDIRECT` returns `RRC_ERR_REDIRECTS` as
  before. Both share the one `max_redirects` count. This holds for every call that sends a
  request, the `SUBSCRIBE` of `rrc_consumer_open` included (its `*server_error` is
  `RRC_SRV_NO_LEADER`).
- The call no longer waits after its last retry: with the default 5 retries a leaderless call
  gives up after about 1.5 s instead of 2.1 s.
- `rrc_strerror(RRC_ERR_REDIRECTS)` reads "too many redirects between nodes" (was "too many
  redirects or leader retries").
- Tools: a request with no leader prints "no leader for the group of this request: a majority of
  the group's voters must be up (rr_cluster list-nodes shows which nodes answer)" and exits 3
  (no answer), as before.
- Impact: required for a caller that treats `RRC_ERR_REDIRECTS` as "no leader yet, try again":
  also retry `RRC_ERR_SERVER` with `RRC_SRV_NO_LEADER`. The PHP extension maps it to a
  `ServerException` with error code `NoLeader` (retryable) instead of a `ConnectionException`.
  None for the Java SDK, which does not use `librr_client`.

### 2026-12-13 · ffd1d5c · Server behavior: more topic requests wait on a node that lags

- Before: a node whose copy of the cluster group had not yet applied a topic create answered these
  with `UNKNOWN_TOPIC` at once, for a topic that exists:
  - `TOPIC_DROP` and `TOPIC_ALTER`, dry run or not, on the leader of the topic's data group (or of
    the default group) when that node does not lead the cluster group;
  - `PUBLISH` inside an open transaction (after `BEGIN`);
  - `EXT_COMMAND` with a topic, on a cluster leader elected a moment ago.
- Now `TOPIC_DROP` and `TOPIC_ALTER` that find no topic wait for current cluster state, as
  `SUBSCRIBE`, `SAMPLE`, `BEGIN` and `PUBLISH` (a message alone) do (entry "UNKNOWN_TOPIC only from
  current cluster state" below), then run again: a real drop or alter of a topic that exists is
  then redirected to the cluster leader, as for any node that does not lead it.
- `PUBLISH` in a transaction that names a topic this node does not know still aborts the
  transaction at once, but the answer waits for current cluster state: `UNKNOWN_TOPIC` if the
  topic does not exist, else `BUSY`. Retry the whole transaction after `BUSY`. This replaces the
  "Still `UNKNOWN_TOPIC` at once" note of that entry.
- `EXT_COMMAND` with a topic, on a cluster leader that has not yet applied the entries of its own
  term, answers `BUSY`, as topic changes on such a leader already did.
- Impact: optional. An unknown topic is answered after one read index round trip. An SDK should
  retry `BUSY` on these requests; `librr_client` leaves the retry to the caller.

### 2026-12-13 · d0c1835 · Server behavior: an enable before every node reported is BUSY

- `TOPIC_EXT` with an enable and `TOPIC_CREATE` with extensions answered `ERROR EXT_MISSING` for a
  node the cluster leader had no report from. A new cluster leader has no report until each node
  sends one (about once a second), so right after a leader change a request could fail with a
  code that sounds final. Now, in the first 3 seconds after the leader was elected, such a node
  answers `ERROR BUSY`: retry. After 3 seconds a node with no report answers `EXT_MISSING` as
  before, since it may be down. A node known to lack the extension answers `EXT_MISSING` at once,
  ahead of any node with no report. The force flag still skips the check.
- A dry run of `TOPIC_EXT` answers the same way.
- Impact: Optional. An SDK that retries `BUSY` gets the enable through; one that does not sees
  `BUSY` where it saw `EXT_MISSING`.

### 2026-12-13 · 575833a · Server behavior: UNKNOWN_TOPIC only from current cluster state

- Before: a node whose copy of the cluster group had not yet applied a topic create answered
  `SUBSCRIBE`, `SAMPLE`, `BEGIN` and `PUBLISH` (a message alone) for that topic with
  `UNKNOWN_TOPIC` at once, although `rrc_topic_create` had returned on the cluster leader. A
  client that treats `UNKNOWN_TOPIC` as final (the Java SDK and the C consumer end the
  subscription) stopped on a topic that exists.
- Now such a request asks the cluster leader for a read index and waits until this node has
  applied it (at most two election timers), then runs again. A topic that exists then goes on as
  usual. One that does not is `UNKNOWN_TOPIC`, which now means the topic does not exist in cluster
  state no older than the request. A node that cannot catch up in time answers `BUSY`; with no
  cluster leader, `NO_LEADER`. A known topic does not wait.
- Still `BUSY`, as before: the cluster state has the topic but the data group of this node has
  not applied it yet. Still `UNKNOWN_TOPIC` at once: a message inside an open transaction
  (`PUBLISH` after `BEGIN`) whose topic this node does not know.
- Impact: optional, but recommended. An unknown topic is answered after one read index round
  trip, not at once. Right after a topic create, a node whose data group lags still answers
  `BUSY` for a short while: an SDK should retry `BUSY` (with a backoff) on `SUBSCRIBE`, `SAMPLE`,
  `BEGIN` and `PUBLISH` for a topic it has just created. `librr_client` does not retry `BUSY`
  itself: the caller owns the retry.

### 2026-12-13 · 575833a · Server behavior and C API: a node that lost its cluster group answers NO_LEADER

- Before: a node that holds its cluster group out (it lost `<txlog_dir>/0` and kept the held mark;
  see KNOWN-LIMITATIONS.md) answered from an empty topic and ACL table: `SUBSCRIBE`, `PUBLISH`,
  `BEGIN`, `SAMPLE` and every admin and monitor request got `DENIED`, also for a topic that
  exists. Only the bootstrap `admin_principal` passed the admin checks. `HEALTH` got `DENIED`
  unless the principal was that bootstrap admin, and reported the node `OK`.
- Now such a node answers every client request with `NO_LEADER`, except `HEALTH`, `ACK` (it has
  no reply) and the hello. `HEALTH` is answered to any client the TLS handshake accepts, since
  there is no ACL table to check: state `UNHEALTHY` with the new reason bit
  `RR_NET_HEALTH_CLUSTER_HELD_OUT` (8) in `HEALTH_OK`. Other nodes never send a client to it,
  as before: it sends them no health report.
- C API: new reason bit `RRC_HEALTH_CLUSTER_HELD_OUT` (8) of `rrc_health`.
- `rr_health` prints `unhealthy: cluster group copy lost` and the repair (drop the node, wipe it,
  add it again), and exits 7, where it exited 1 (refused).
- Impact: required for an SDK that ends a subscription or a producer for good on `DENIED`: it now
  gets a retryable `NO_LEADER` from such a node. Optional: show the new reason bit; an SDK that
  does not know it still sees `UNHEALTHY`.

### 2026-12-13 · d0c1835 · Server behavior: a transfer for a group run elsewhere redirects

- `LEADER_TRANSFER` sent to a node that does not run the named group answered `ERROR NOT_FOUND`,
  the same as for a name no group has. It now answers `REDIRECT` to the group's leader that the
  node's health reports name; with no such report, `ERROR NO_LEADER` (retry). A node that is a
  member of the group but has not opened it yet redirects to that leader, else to another member,
  else answers `ERROR BUSY`. `NOT_FOUND` now means only that no group has the name.
- `rrc_leader_transfer` and `rr_cluster transfer-leader` follow the redirect with no change.
- Impact: None for a client that follows `REDIRECT` and retries `NO_LEADER` and `BUSY`.

### 2026-12-13 · ef339bf · Server behavior: a revoke of consume ends open subscriptions

- An open subscription now ends with one `ERROR` frame `DENIED` when an ACL change takes consume
  on its topic from its principal. Before, it kept receiving new messages; only its `ACK` and
  `SEEK` were refused. A standby of the same name and principal ends the same way, and a standby
  of another principal that still has consume takes the stream over.
- Each node ends the subscriptions it serves when it applies the change, so a follower stops a
  little later than the cluster leader. A batch built before that may still arrive.
- A topic drop still ends its subscriptions with `TOPIC_DELETED`, although it removes the rules of
  the topic too.
- Impact: required for an SDK that retries a stream after `DENIED`: treat `DENIED` on a stream as
  final, as for a refused `SUBSCRIBE`. `librr_client` already does (`RRC_ERR_ENDED`).

### 2026-12-13 · 24695a1 · Tools: one exit-code table for every tool

- Every tool gives each exit code one meaning: 0 done or ok, 1 failed (refused, bad input, a
  local error), 2 usage error, 3 no answer (no connection, TLS handshake, timeout; a change that
  was sent may be done), 4 committed but not finished within the wait, 5 dry run (nothing
  changed: run it again with `--force`), 6 degraded, 7 unhealthy, 10 skipped (`ratchetize
  --register` only). The table is `CLI_EXIT_*` in `src/cli/cli_args.h`.
- `rr_topic`, `rr_acl`, `rr_publish`, `rr_protobuf`: no answer was 1, now 3. A `--cert`, `--key`
  or `--ca` that cannot be read is 1, checked before connecting. `drop-topic` and an
  `alter-topic` reduction without `--force` were 1, now 5. `alter-topic --dry-run` stays 0.
- `rr_cluster`: a refusal was 3, now 1; no answer stays 3. `list-nodes`: degraded or unknown was
  1, now 6; unhealthy was 3, now 7. `list-groups`: degraded was 1, now 6. `resolve-txn` without
  `--force` was 3, now 5. `start-cluster`: a node that refused was 3, now 1; a wait for health
  that ends after the commit was 3, now 4; some nodes committed and others not was 3, now 1.
  `transfer-leader`: refused, timed out or won by another voter was 3, now 1; `-t` passed
  before the new leader showed was 3, now 4.
- `rr_health`: degraded was 1, now 6; unhealthy was 2, now 7; no answer was 2, now 3; a refusal
  was 2, now 1. A usage error stays 2.
- `rr_ctl stop` and `restart` past `--stop-timeout` without `--force` were 1, now 4. `rr_bench`
  over a budget or a `compare` threshold was 4, now 6. `tools/bench_certs.sh` failed steps were
  3, now 1. `rrd`, `rr_certgen` and `ratchetize` keep their codes.
- Known gap: a `--cert` or `--key` that can be read but is not a usable certificate or key fails
  in `rrc_connect` as `RRC_ERR_TLS`, the same status as a failed handshake, so it exits 3.
- Impact: required for a script or monitor that reads a tool's exit code by number. A probe that
  only tests for non-zero (a Kubernetes exec probe, a Docker `HEALTHCHECK`) sees no change.

### 2026-12-13 · 203f805 · Server behavior: a forming node that restarts is still forming

- Before: a node that was never founded or added saved a member list of itself when it stopped.
  After a restart on the same address it answered `FOUND_PREPARE` and `FOUND_COMMIT` (sent by
  `rr_cluster start-cluster` and `add-node`) with `NOT_FORMING`, so it could not join without
  emptying its data folder. After a restart on a new address it did not start.
- Now such a node saves nothing of the cluster group. After any restart it is still forming and
  takes a founding or an add-node as before.
- Impact: none for an SDK. A tool or script that treated `NOT_FORMING` from a restarted, never
  founded node as "already a member" now gets the founding answers instead.

### 2026-12-12 · 96cf3e6 · Server behavior: one limit for the handshake and the hello

- Before: the server gave each read of the TLS handshake and of the first frame 1 s. A client
  that sent a byte at least once a second was never cut off, however long it took in all.
- Now the TLS handshake and the `CLIENT_HELLO` must arrive within `[server] handshake_timeout`
  in all, counted from the moment the server accepts the TCP connection. The default is 1 s,
  as before for a silent client; an operator may set 100 ms to 60 s and change it with a
  reload. A connection that takes longer is closed before any reply: the client sees a failed
  TLS handshake or a closed connection, as for any other refusal before `SERVER_HELLO`.
- A client far from the server, or one whose round trip with the TLS signing nears the limit,
  may now be refused where each single read came in time before. On a fast network the
  operator may lower the limit (for example to `500ms`).
- The server accepts one connection at a time, so a client may also wait behind other
  connections that are still in their handshake, each for at most this limit.
- librr_client sends `CLIENT_HELLO` right after the TLS handshake, so it needs about one round
  trip of this time.
- Impact: required for an SDK that waits between the TLS handshake and `CLIENT_HELLO`: send the
  hello at once. None for an SDK that sends it right after the handshake.

### 2026-12-12 · 4e40585 · C API: `rrc_consumer_seek`

- New function: `rrc_consumer_seek` moves a consumer to another place in its topic with one `SEEK`
  frame. New constants for the kind: `RRC_SEEK_SEQUENCE`, `RRC_SEEK_EARLIEST`, `RRC_SEEK_LATEST`,
  `RRC_SEEK_TIME` (a commit time in microseconds).
- On `RRC_OK` the server stored the new place for the subscription name, and the call gives the
  sequence the consumer stands after. Batches that arrived before the reply are not delivered,
  and a batch from before the seek is no longer acknowledged.
- The messages of the last batch stay valid until the next `rrc_consumer_next`,
  `rrc_consumer_seek` or `rrc_consumer_close`: a seek ends them too.
- A refusal (`RRC_ERR_SERVER` with `BAD_REQUEST`, `CURSOR_BEHIND_RETENTION`, `BUSY`, `NO_LEADER`
  or `DENIED`) keeps the subscription and the connection, so the seek can be made again.
  `NO_LEADER` is retried inside the call first, as other requests do.
- After a refusal the place did not move, but batches that arrived before it were read and are
  lost to this connection, while the server counts them as sent. So the next `rrc_consumer_next`
  after such a refusal closes the connection and returns `RRC_ERR_IO`, unless a seek succeeded
  first. A refusal with no batch before it leaves the consumer as it was.
- A seek on a consumer that stands by (another consumer of the name is the active one) is refused
  with `BAD_REQUEST`, the same code as a sequence of 0 or past the end.
- No reply within `timeout_ms` is `RRC_ERR_TIMEOUT` and closes the connection: it is not known
  whether the place moved. `BUSY` has the same unknown outcome.
- With this a consumer can start somewhere else than its stored place: open, then seek.
- Impact: optional.

### 2026-12-11 · 61ccad9 · Server behavior: PUBLISH refuses headers above the client limits

- The record of a `PUBLISH` message may carry a header block (`include/ratchet/format/hdrblock.h`).
  The server stores it and sends it back in `BATCH`, `MESSAGE` and `SAMPLE_OK`, as before.
- Before: the server checked only the structure of the block, so a client could send more than
  the 8 headers it is allowed, and names that start with `rr.`, which are kept for the broker.
- Now a message is refused with `BAD_REQUEST` when its block has more than 8 headers, or a header
  name that starts with `rr.` in any case of the letters (`rr.`, `Rr.`, `rR.`, `RR.`). Inside a
  transaction the refusal aborts the transaction, as any refused message does.
- Unchanged: a name has 1 to 32 bytes of `A-Z a-z 0-9 . _ -` and a value has at most 512 bytes,
  so 8 headers take at most 4,384 bytes. Header bytes do not count toward `max_message_bytes`,
  which limits the key and the value.
- Impact: required for an SDK that sends headers: stay within the two rules. None for an SDK that
  sends an empty block, as the Java SDK and `librr_client` do today.

### 2026-12-11 · f6c72b1 · C API behavior: a close no longer loses the last frame

- `rrc_close` and `rrc_consumer_close` used to close the socket at once. With data from the server
  still unread, the connection was reset, and the server could end it before it read the last
  frame of the client: an acknowledgment sent just before `rrc_consumer_close` could be lost.
- Now a close on a connection that works ends the TLS session, stops sending, and reads until the
  server ends the connection, for at most one second (less when `timeout_ms` is shorter).
- A close after a failure is immediate, as before.
- Impact: none for callers. A close can take up to one second when the server does not answer.

### 2026-12-11 · d8c0d0d · Server behavior: a lost default group is a group not open

- The case: a node lost its copy of the default group: it starts without the group's saved state
  and keeps the held mark. The other data groups already behaved this way.
- Before: the node ran an empty copy of the default group with no leader. A request for the
  default group asked of it got `NO_LEADER`. `GROUP_INFO` for `default` asked of it had
  `HOSTED` set and one member row, the node itself, without a vote.
- Now the node does not open the group, as for any other data group that it lost. A request for
  it gets a `REDIRECT` to the reported leader or another member, else `BUSY`: see the entry
  "a redirect skips a node with the group not open". `GROUP_INFO` for `default` asked of it has
  no `HOSTED`, has `DEGRADED` when the node is a voter of the group, and has no member rows. The
  other members show the node's row with `GROUP_NOT_OPEN`.
- Before the cluster's founding list is applied, a request for the default group gets
  `NO_LEADER` on every node, as before.
- At the first start of a new standalone node, the default group opens a moment after `rrd` logs
  that it is ready, once the node has founded itself. A request for the default group in that
  moment gets `NO_LEADER`. Before, the node already led the group when it was ready. A restart
  is as before: the group is open when the node is ready.
- Impact: none. A client that follows `REDIRECT` and retries on `BUSY` and `NO_LEADER` needs no
  change.

### 2026-12-11 · e1babc8 · C API: `rrc_consumer_ack`, `rrc_consumer_ack_to`

- New functions: `rrc_consumer_ack` acknowledges every message up to the last one of a batch,
  `rrc_consumer_ack_to` up to a sequence inside the batch. Both send one `ACK` frame.
- The caller keeps the `rrc_batch_t` struct for the call. The messages of the batch need not be
  valid any more.
- `RRC_OK` means the frame was sent. The server stores the place a moment later, so messages can
  come again after a failure.
- A batch of a generation that the server replaced is not acknowledged: the call returns `RRC_OK`
  and sends nothing.
- With these a consumer is no longer limited to the delivery window, and a later open of the name
  starts after the last acknowledged message.
- Impact: optional.

### 2026-12-11 · 7da804b · C API: a consumer (`rrc_consumer_open`, `rrc_consumer_next`)

- New: a consumer, one named subscription to a topic on a connection of its own. The library
  could not consume before.
- New functions: `rrc_consumer_open`, `rrc_consumer_close`, `rrc_consumer_next`,
  `rrc_consumer_server_error`, `rrc_consumer_peer_host`, `rrc_consumer_peer_port`.
- New types: `rrc_consumer_t`, `rrc_consumer_options_t` (batch size in messages and bytes),
  `rrc_message_t`, `rrc_batch_t`. New constants: `RRC_SUB_NAME_MAX` (127),
  `RRC_BATCH_MESSAGES_MAX` (4096).
- New status `RRC_ERR_ENDED` (-11): the server ended the subscription for good, with
  `TOPIC_DELETED`, `UNKNOWN_TOPIC`, `DENIED`, `CURSOR_BEHIND_RETENTION` or `BAD_REQUEST`.
  `rrc_strerror` knows it.
- `rrc_consumer_next` returns `RRC_OK` with `count` 0 when no batch came in the wait. It does not
  say why: an idle topic, a standby and a full delivery window look the same.
- Not there yet: acknowledge, seek, reconnect and headers. Until acknowledge exists a consumer
  reads at most the delivery window (`[consume] window_messages`) and a later open starts at the
  same message. After a failure other than `RRC_ERR_ENDED` the consumer is closed and opened again
  by the caller.
- The library answers a `PING` of the server only inside `rrc_consumer_next`: a caller that does
  not call it for three times `client_keepalive_ms` loses the connection.
- The header now states the thread rules: no thread and no shared mutable state in the library,
  different connections and consumers on different threads, one of them moved between threads
  with one call at a time.
- Impact: optional.

### 2026-12-11 · 7da804b · C API behavior: a signal no longer fails a call

- Before: a signal that interrupted a read or a write of a connection (with a handler that does
  not restart system calls) failed the call with `RRC_ERR_IO`.
- Now the read or write is made again, in every function of the library. The timeout of the
  connection starts again with it.
- Impact: none.

### 2026-12-10 · d06a55c · Server behavior: a redirect skips a node with the group not open

- The case: a node reported a data group as not open on it (reason `GROUP_NOT_OPEN`), and another
  node answers a request for that group with a `REDIRECT` to a member.
- Before: the node was still picked as a target. It answered with a second `REDIRECT` or `BUSY`.
- Now it is not picked for that group, while its report is recent. It stays a target for the
  groups it has open. This holds for the three redirects that pick a member: `SUBSCRIBE` and
  `SAMPLE` asked of a node that the group does not list, the same two asked of the group's
  leader, and any request asked of a node that the group lists and that does not have it open.
- With no other member to pick, the answers are as before: the leader, or `BUSY`, or the leader
  serves the request itself.
- Impact: none. A client sees one hop fewer.

### 2026-12-10 · 5c97dfe · C API and tools: `RRC_HEALTH_GROUP_NOT_OPEN`, `group_not_open`

- New constant `RRC_HEALTH_GROUP_NOT_OPEN` (4): a reason bit of `rrc_health` and of the `reasons`
  of an `rrc_node_t`. A data group that lists the node is not open on it.
- New field `group_not_open` in `rrc_node_t`. `rrc_group_list` sets it on the row of a member
  that reported that group as not open on it. `rrc_node_list` leaves it 0. The struct grows:
  compile again.
- `degraded` of `rrc_group_t` is also set when a voter reported the group as not open. With
  `hosted` 0 it means that the node that answered is a voter of the group by the cluster's table
  and does not have it open; `member_count` is 0 then.
- `rr_health` prints `degraded: group not open`, exits 1 as for any degraded state, and writes a
  line to stderr that points to `rr_cluster list-groups`. It does not name the group.
- `rr_cluster list-nodes` shows the reason `a group not open`. `rr_cluster list-groups` shows
  `this group not open` on the member row of that group and `another group not open` on the
  node's rows in other groups. Asked of the node itself, the group line reads
  `not open on this node, degraded` and has no member rows.
- Impact: optional for code that uses the C API. Required for a script that reads the text of
  `rr_health` or `rr_cluster`, or that treats exit code 1 of `rr_health` as a failure.

### 2026-12-10 · 5c97dfe · Protocol: reason bit and row flag `GROUP_NOT_OPEN`

- New reason bit `GROUP_NOT_OPEN` (4) in the reasons of `HEALTH_OK` and of a member row: a data
  group that lists the node as a member is not open on it. The state with it is degraded or
  unhealthy, never ok.
- New row flag `GROUP_NOT_OPEN` (bit 5, value 32) in a member row of `GROUP_INFO`: that member
  reported this group as not open on it. It is never set in `NODE_LIST_OK`, and a decoder refuses
  it there.
- Impact: required for the row flag. A decoder that refuses unknown row bits must accept bit 5 in
  `GROUP_INFO`, or it refuses that answer from a node that sets the bit. Optional for the reason
  bit: an SDK that keeps unknown reason bits needs no change.

### 2026-12-10 · 5c97dfe · Server behavior: a node reports the data groups it does not serve

- A node whose copy of a data group is closed, lost or held out, while the group lists the node
  as a member, reported its health as ok. It now reports degraded with the reason
  `GROUP_NOT_OPEN`, in `HEALTH_OK` and in its row of `NODE_LIST_OK` and `GROUP_INFO`. The state
  `DEGRADED` (1) was defined before and never answered. An unhealthy node stays unhealthy and
  gets the reason bit too.
- `GROUP_INFO` from a node that runs the group: the row of a member that reported the group as
  not open has the flag `GROUP_NOT_OPEN`, and the group has `DEGRADED` when that member votes.
  The flag needs a report that is not stale; a member with no recent report is unknown, as
  before.
- A node whose copy is closed answers `GROUP_INFO` for that group with no member rows, as before:
  only a node that runs the group names the members. Ask another node. The group now has
  `DEGRADED` in that answer when the cluster table lists the node as a voter of the group.
- `LEADER_TRANSFER`: a node that is degraded only for this reason is still a target for a group
  it runs, and is refused with `NOT_CAUGHT_UP` for a group it reported as not open.
- Redirects do not read the report yet: a node that reported a group as not open is still a
  redirect target for that group, and it answers with a second `REDIRECT` or `BUSY`. The entry
  "a redirect skips a node with the group not open" above changes this.
- No report covers a node that holds its cluster group out; it still reports ok.
- Impact: required for a script or SDK that reads any state other than ok as down: `rr_health`
  and `rrc_health` now can answer degraded for a node that serves its other groups.

### 2026-12-10 · 782ca6a · Server behavior: a group that is not open on the node asked

- The case: the group of the topic lists the node that the client asked, and the node does not
  have the group open. It has not opened it yet, the open failed, or its copy is lost.
- Before: `PUBLISH`, `BEGIN`, `SUBSCRIBE` and `SAMPLE` were handled as requests for the default
  group. A node that did not lead the default group answered `REDIRECT` to the default group's
  leader, which is the wrong group; the default group's leader answered `BUSY`. A dry run of
  `TOPIC_DROP` or `TOPIC_ALTER` got `BUSY`.
- Now, for `PUBLISH`, `BEGIN` and the two dry runs: `REDIRECT` to the leader of the topic's own
  group when a health report names one. With none, `REDIRECT` to another member of the group that
  has a fresh report and is not unhealthy; that member is not the leader, so expect a second
  `REDIRECT` from it.
- Now, for `SUBSCRIBE` and `SAMPLE`: `REDIRECT` to such a member that does not lead the group.
  With none, to the leader, when its report is fresh and not unhealthy.
- With no node to name, the answer is `BUSY`, never `NO_LEADER`. The state can last until an
  admin repairs the node, so do not wait on this node: try another node, or report the error.
- The same holds when the default group itself is not open on the node. This covers a name in no
  topic table, a `PREPARE` and a `PUBLISH` inside a transaction with no open transaction: they
  need the default group and get the answers above, where a node that does not lead it answered
  `REDIRECT` to its leader before. Without the right on the topic the answer is `DENIED`.
- Not changed: a group that does not list the node still answers `REDIRECT` to its leader, or
  `NO_LEADER` when no report names one. A request that waits in a group while it closes still
  gets `BUSY`.
- Not covered yet: a node that lost its copy of the default group still answers as the
  2026-12-08 entry d7a5f67 says. A later change gives it the answers above.
- No wire change for clients.
- Impact: Required. Follow a `REDIRECT` to a node that is not the leader, and a second one after
  it. Treat `BUSY` on `PUBLISH`, `BEGIN`, `SUBSCRIBE` and `SAMPLE` as "try another node or try
  later", not as a failure of the request.

### 2026-12-08 · 5b1ae23 · Server behavior: a node that lost its cluster group

- A node that lost the saved state of the cluster group and kept its held mark took a member
  list from the default group and went on as a cluster voter with an empty cluster log. It could
  help elect a leader that lacked committed entries.
- What a client sees now: the node stays up and takes no part in the cluster group. It has no
  topic table, ACL rules or member list, so it opens only its default group. Admin requests and
  requests for topics get `NO_LEADER`, a redirect or `NOT_FOUND` from it. The exact answers were
  not tested per frame.
- No wire change for clients.
- Impact: none for an SDK that tries another node on these answers.

### 2026-12-08 · 31755fc · Server behavior: a member with no default group is not forming

- A clustered node that kept its cluster state and has no saved state of the default group and
  no held mark took itself for a new node: it answered `FORMING` to every request and accepted
  `FOUND_PREPARE` and `FOUND_COMMIT`. A commit would have replaced its cluster member list.
- What a client sees now: the node answers as a member and joins the default group again from
  the other nodes. The founding frames get `NOT_FORMING`.
- A node whose founding commit was cut short (its member list is saved and its cluster group
  never received anything) is still forming, so the commit can be sent again.
- No wire change for clients.
- Impact: none.

### 2026-12-08 · d7a5f67 · Server behavior: a node that lost its default group answers requests

- A clustered node that lost the saved state of the default group and kept its held mark is no
  longer forming. Before, it answered `FORMING` to every request except the founding frames, and
  it accepted `FOUND_PREPARE`.
- What a client sees now: the node answers requests as a member. Requests for its other groups
  and for the cluster group work. `FOUND_PREPARE`, `FOUND_COMMIT` and `FOUND_ABORT` get
  `NOT_FORMING`.
- Requests for a topic of the default group are answered from an empty copy that has no leader
  on this node: expect a redirect or `NO_LEADER`, as from any node that is not the leader. The
  exact answers were not tested per frame.
- No wire change for clients.
- Impact: none for an SDK that follows redirects.

### 2026-12-07 · dc76f85 · Server behavior: `SUBSCRIBE` is answered from current state

- A node now answers `SUBSCRIBE` only after it has applied everything that the group had committed
  when the request came in. Before, a follower that was behind filled `generation` and `cursor`
  of `SUBSCRIBE_OK` from its own older table, and checked the start (`EARLIEST`, retention)
  against it.
- What a client sees: a `SEEK_OK` or a takeover that came before the `SUBSCRIBE` is always in the
  `SUBSCRIBE_OK` that follows, on any node. The answer takes one round trip between nodes longer.
- New refusals of `SUBSCRIBE`, both safe to retry: `NO_LEADER` when no leader of the group
  confirmed in time, `BUSY` when the node could not catch up in time. The wait is two election
  timers.
- No wire change for clients.

### 2026-12-07 · 384eaf7 · Server behavior: a silent owner is fenced even with no standby

- A subscription whose owner node goes silent for `owner_timeout` (plus two refresh intervals)
  loses the active role. With no standby consumer waiting, the role was cleared and the generation
  stayed the same. Now the generation goes up by one, as it already did when a standby took over.
- What a client sees: the next `SUBSCRIBE_OK` for that subscription carries the higher generation.
  An `ACK` that the old owner's node still forwards with the old generation is dropped, so those
  messages are delivered again. Nothing is lost.
- This also holds for a consumer whose node is only cut off from the group leader for that long
  and then comes back: its role is given again at the higher generation, and what it had not
  acked through to the leader is redelivered. Before, such a lone consumer kept its generation.
- An owner that unsubscribes or disconnects cleanly is not fenced: no change there.
- No wire change. Impact: none for a client that handles redelivery (delivery is at least once).

### 2026-12-07 · c3fc2e6 · Protocol, C API: flag `NOT_HOSTED` in drop and alter replies

- New reply flag bits: `RR_NET_DROP_NOT_HOSTED = 2` in `TOPIC_DROP_OK` and
  `RR_NET_ALTER_NOT_HOSTED = 4` in `TOPIC_ALTER_OK` (bit 1 stays `CONFIRM_REDUCTION`, a request
  bit only). The answering node, the cluster leader, does not run the topic's group, so it did not
  read the group's files: in a drop, messages, bytes, consumers, cursors, transactions and group
  bytes are 0; in an alter, `detach_*` are 0. The topic id, partitions, ACL rules and the group
  name are filled.
- Before, such a drop, and an alter that cuts retention, answered `BUSY` at the deadline though
  the cluster had made the change. Other alters answered `OK` without the flag.
- Dry runs never carry the bit: they go to the group's leader (see the dry run entry below).
- C API: `rrc_topic_drop_info_t` and `rrc_topic_alter_info_t` gain `int not_hosted`. `rr_topic
  drop-topic` then prints the message count of its dry run.
- Decoders refuse unknown flag bits, so a client that knows only bit 0 refuses these replies: SDK
  0.1.0, SDK main, the UI and older C clients. Accepted before 0.1.
- Impact: required. An SDK must accept the bits, and should show that the counts were not read.
  Only the test hook makes groups that leave out the cluster leader today.

### 2026-12-07 · a38721f · Server behavior: dry runs of `TOPIC_DROP` and `TOPIC_ALTER`

- A dry run of `TOPIC_ALTER` is now answered by the leader of the topic's group, as a dry run of
  `TOPIC_DROP` already was. Another node answers `REDIRECT` to that leader. Before, the cluster
  leader answered it.
- A dry run of either, for a topic of a group this node does not run, now gets `REDIRECT` to the
  group's leader, from the health reports (`NO_LEADER` when no report names one). Before, it got
  `BUSY`, or a `REDIRECT` to the default group's leader. A group that lists this node but is not
  open here yet answers `BUSY`.
- A group leader that is not the cluster leader answers from the topic table it has applied, so
  right after an alter it may answer `TOPIC_VERSION`: read the topic from that node and try again.
- A real drop or alter still goes to the cluster leader. Nothing else changes.
- Impact: none for a client that follows `REDIRECT`. A client that checks which node answered a
  dry run of an alter sees the group leader now.

### 2026-12-07 · 9793ce7 · Protocol: row flag `FOUNDED` (bit 4) in `NODE_LIST_OK`

- New row flag `RR_NET_NODE_FOUNDED = 16` (bit 4). A node sets it on its own row (the one with
  `SELF`) in `NODE_LIST_OK` once it has applied the founding member list, the entry the
  `MEMBER_ADD` entry below describes. It is never set on another row, nor on a `GROUP_INFO` member
  row, though `GROUP_INFO` rows share the row check and accept it.
- Decoders still refuse a row with an unknown flag bit. A decoder that knows only bits 0 to 3
  refuses every `NODE_LIST_OK` from a node that applied the list, which is every node of a running
  cluster: SDK 0.1.0, SDK main, the UI and older C clients.
- Impact: required. An SDK must accept bit 4 on a node row. To know when `MEMBER_ADD` stops
  answering `BUSY` after a founding, wait until the leader's own row has the flag.

### 2026-12-07 · 9793ce7 · C API: `founded` in `rrc_node_t` and `rrc_found_wait_t`

- `rrc_node_t` gains `int founded`, set from the flag above (`rrc_node_list` self row only).
- `rrc_found_wait_t` gains `int founded`: the leader answered and its own row has the flag.
  `rrc_found_wait` now returns `RRC_OK` only once it is set, so `rrc_node_add` right after it
  does not get `BUSY` for the founding list. Before, it could return while the leader still
  answered `MEMBER_ADD` with `BUSY` (about one commit round after the first election).
- `rr_cluster start-cluster` waits for the flag too, and on a timeout says "the leader has not
  applied the founding member list".
- Impact: required for a C client that copies these structs by layout (both grow); none for one
  that rebuilds against the header.

### 2026-12-07 · 20bac5d · Server behavior: `MEMBER_ADD` before the founding list

- The first cluster leader now writes the founding member list into the cluster log, once,
  right after it takes over. Until the cluster leader has applied that entry, it answers
  `MEMBER_ADD` with `BUSY`. Before, it took the add at once. `MEMBER_PROMOTE` and
  `MEMBER_REMOVE` do not change.
- The window opens when the first cluster leader is elected and closes about one commit round
  later: in the in-process test cluster the list applied on every node 94 to 98 ms after the
  leader was free to write it (5 runs). A real cluster's round trip adds to that.
- `rr_cluster add-node` reports the `BUSY` and exits 3, as for any other refusal; it does not
  retry.
- Impact: required. An SDK that adds a node right after a founding must retry `BUSY` on
  `MEMBER_ADD`. A later change will let a client see that the list is applied.

### 2026-12-07 · ef2e5b6 · Server behavior: requests for a group this node does not run

- A group may leave cluster members out of its member list. On such a node, a request for a topic
  of that group now gets `REDIRECT`. Before, the answer was `BUSY`, or a `REDIRECT` to the default
  group's leader, which answered `BUSY` again. The nodes send each other health reports, and the
  target comes from them:
  - `BEGIN` and `PUBLISH` outside a transaction go to the group's leader, with the group's term.
    When no report names a leader, the answer is `NO_LEADER`.
  - `SUBSCRIBE` and `SAMPLE` go to a member of the group whose report is fresh and not
    unhealthy, a different one each time in turn, with the group's term (0 when no report names
    a leader). With no such member they go to the leader, and with no leader the answer is
    `NO_LEADER`.
- `TOPIC_LIST` on such a node now lists the topics of that group, read from the cluster table,
  with `messages` 0: the node holds none of their messages. Before, it left them out. Ask a member
  of the group for the count.
- `TOPIC_CREATE` into that group, and `TOPIC_ALTER` and `TOPIC_EXT` of its topics, sent to a
  cluster leader that is such a node, now answer once the cluster entry is applied. Before, they
  waited until the deadline and answered `BUSY`, though the change was made.
- A principal without the right on that topic now gets `DENIED`, as for any topic. Before, it
  could get `BUSY`.
- A group whose member list names the node but that the node has not opened yet still answers
  `BUSY`.
- Impact: none for a client that follows `REDIRECT` and retries `NO_LEADER` and `BUSY`. Only a
  test hook makes such groups today; placement in a later release will make them for real.

### 2026-12-07 · a7d0d51 · Protocol: error code `FOUNDED` (42)

- New error code `RR_NET_ERR_FOUNDED = 42` (`RRC_SRV_FOUNDED` in `rr_client.h`): "retry later: the
  node saved its member list and restarts as a member". A node answers it, in place of `FORMING`,
  to every request other than `FOUND_*` between its `FOUND_COMMIT` and its restart as a member
  (the grace time, 300 ms, then the restart under `rrd`). Before, it answered `FORMING` there too.
  `FORMING` now means only that the node has no saved member list.
- Impact: required. An SDK that waits on `FORMING` (for example while a founding or a join
  restarts its nodes) must treat 42 the same way, as "retry later"; else it sees an unknown error
  code in that window.

### 2026-12-07 · a7d0d51 · C API: `rrc_found_joiner` asks a node the cluster lists

- Before, `rrc_found_joiner` returned `RRC_OK` and did nothing when the cluster already listed the
  new node's address. Right after `rrc_node_drop` of that address every node, the leader too,
  still lists it until the removal is committed and applied: a node started again as forming got
  no member list and stayed forming.
- Now, when the cluster lists the address, the call connects to that node and sends `NODE_LIST`,
  which changes nothing there. A member answers it, or the node answers `FOUNDED`: `RRC_OK`, as
  before. The node answers `FORMING`: the call returns `RRC_ERR_SERVER` with `out->server_error`
  set to `RRC_SRV_BUSY`; call again once the removal applied. Any other failure of that
  connection or request is returned; before, a listed node that could not be reached gave
  `RRC_OK`.
- `rr_cluster add-node` says the drop has not applied yet and exits 3; it does not retry.
- Impact: required for an SDK that has its own copy of this step: without it, adding a node again
  right after dropping it can leave the node forming.

### 2026-12-06 · b1ee444 · Server behavior: client certificates under an intermediate CA

- `cmake --install` now makes `etc/tls/clients-ca.pem` with `pathlen:1`, so it allows one
  intermediate CA below it. Before, it had `pathlen:0`, and a client certificate under an
  intermediate made by `rr_certgen intermediate` was refused in the TLS handshake ("path length
  constraint exceeded"): the client saw the connection close. The node CA keeps `pathlen:0`.
- An install keeps a client CA that exists and warns when it has `pathlen:0`. `rr_certgen
  intermediate` refuses such a CA. The README section "Replace a client CA that allows no
  intermediate" gives the steps.
- No wire change. A client that presents a leaf certificate followed by its intermediate in its
  certificate file now connects to a node whose client CA was made by the install.
- Impact: optional. An SDK or service that issues client certificates under an intermediate (the
  Ratchet UI) needs a client CA with `pathlen:1` or no `pathlen`; an old install replaces its CA.

### 2026-12-05 · 50fb722 · Server behavior: `MEMBER_REMOVE` of a data group leader

- `MEMBER_REMOVE` (`rr_cluster drop-node`, `rrc_node_drop`) is now refused with
  `MEMBER_IS_LEADER` (30) when the node leads any data group, not only the default group. Before,
  the cluster leader accepted it, and the dropped node kept leading that group: it never applies
  its own removal.
- The cluster leader learns a group's leader from its own view and from the node health reports.
  Move the leader with `LEADER_TRANSFER` (`rr_cluster transfer-leader --group=NAME`), then send
  the remove again.
- `rr_cluster drop-node` now names each group that the node leads in its hint
  (`transfer-leader --group=NAME`); it said `--group=cluster` before.
- Impact: optional. An SDK that drops nodes treats code 30 as "move the leader of a group first"
  for every group. It may list the groups (`GROUP_LIST`) to name them, as the tool does.

### 2026-12-05 · bfa15cc · Server behavior: `ACL_CHANGE` for topic admins

- `ACL_CHANGE` no longer needs admin on `*`. A caller with admin on `*` is unchanged. Any other
  caller may change rules in its scope: the topic patterns of the ACL table rules that give it
  admin (never the bootstrap `admin_principal`). The cover rule is the one `ACL_LIST` uses: `P`
  ending in `*` covers every pattern or name that starts with `P` without the `*`; any other `P`
  covers only itself.
- The batch stays all or nothing. Every `ADD` and `REMOVE` row needs a topic pattern in the
  scope, and a remove-principal row needs every rule of that principal in the scope. Else the
  whole batch is `DENIED`. So a topic admin never changes a rule on `*` and never grants admin on
  a pattern wider than its own; it may remove a peer's rule on its own pattern, and its own last
  admin rule.
- An `ADD` row with `monitor` from a topic admin is `BAD_REQUEST`: the server checks `monitor`
  only on `*`. Removing a `monitor` bit in scope is allowed.
- A caller without admin on `*` that sends `ACL_CHANGE` to a node that does not lead the cluster
  group gets `REDIRECT` (or `NO_LEADER`), and the leader decides. Before, that node answered
  `DENIED` at once. The scope check runs before the check for a batch that changes nothing, so a
  no-op batch out of scope is `DENIED`, not `ACL_OK`.
- Impact: none for the wire. An SDK that documents `ACL_CHANGE` as full-admin only (the Java
  SDK's `acls().change()`) updates its docs. A client that took `DENIED` from a follower as the
  final answer now follows a redirect, as for any other request.

### 2026-12-05 · ec21aa7 · Protocol, C API: the group of a topic in `TOPIC_INFO`

- `TOPIC_INFO` gains the name of the topic's data group. The fixed part grows from 60 to 62
  bytes: a group name length (2) follows the extension version, and the group name bytes follow
  the topic name, before the extension names. A topic of the default group says `default`. A
  reply past the end of the list has no group name.
- `rrc_topic_info_t` gains `group`, filled by `rrc_topic_list`.
- `rr_topic list-topic` prints a `group:` line.
- Impact: required. A decoder of the old 60-byte layout reads the group length as the start of
  the topic name and fails on every reply.

### 2026-12-05 · ec21aa7 · Server behavior: `ACL_LIST` for every certificate

- `ACL_LIST` no longer needs admin on `*`. A caller with admin on `*` sees every rule, as
  before. Any other caller sees two kinds of rules, each rule once, in table order:
  - the rules whose principal pattern matches its own principal (the same match the server uses
    to check access);
  - the rules whose topic pattern is covered by a topic pattern it holds admin on. A pattern `P`
    that ends in `*` covers every pattern or name that starts with `P` without the `*`; any
    other `P` covers only itself. So admin on `orders.*` shows the rules on `orders.eu.*`,
    `orders.eu` and `orders.*`, but not on `orders*` or `*`. Only rules in the ACL table give
    this scope: the bootstrap `admin_principal` gives none.
- A principal filter in the request narrows that list. The total and the index count inside it.
  The version is the table version, as before.
- Before, a caller without admin on `*` got `DENIED`. Now it never gets `DENIED` from
  `ACL_LIST`: an SDK can no longer take a successful `ACL_LIST` as proof of admin on `*`. Look
  for a returned rule with the admin action on topic `*` instead. The bootstrap
  `admin_principal` has no rule, so it is not seen this way.
- The `rrc_acl_list` comment says so. The frame layout does not change.
- Impact: optional. An SDK can show every caller its own rights, and a topic admin the rules it
  is responsible for.

### 2026-12-05 · a3d9cfb · Server behavior: the group leader in `GROUP_INFO`

- The leader in `GROUP_INFO` (and the leader flag of its member row) now comes from two sources:
  the answering node's own view of the group, and the health reports of the other nodes, which
  name the groups each one leads and in which term. The highest term wins. At equal terms the
  newest source wins, and the node's own view counts as newest. A report older than 15 s still
  counts.
- Before, a node showed only its own view. Now a node cut off from a group can show the leader
  that a peer reports in a newer term, where it used to show the old leader.
- When no source names a leader, the leader is 0 and the group is degraded, as before.
- The frame layout does not change.
- Impact: none. Today every node runs every group, so the answer only differs while a node is cut
  off from a group.

### 2026-12-05 · f310652 · Server behavior: writes refused during a leader transfer (bug B19)

- While a leader transfer runs, the leader refuses new writes for at most one election timeout.
  A single publish, a `COMMIT`, a `PREPARE` and a `COMMIT` or `ROLLBACK` of a prepared
  transaction refused this way now all answer `BUSY` (6). Nothing was written. Before, the
  single publish and the `COMMIT` or `ROLLBACK` by id answered `INTERNAL` (7).
- A `COMMIT` or `PREPARE` answered `BUSY` keeps its transaction on the node: send the same
  request again, with no new `BEGIN`. Before, a `COMMIT` or `PREPARE` refused during a transfer
  dropped the transaction, and the retry got `TXN_UNKNOWN`.
- The retry commits only while the same node leads. An open transaction lives only in the memory
  of that node, not in the log. Most transfers finish, and then the transaction is lost: a retried
  `COMMIT` on the old node gets `TXN_ABORTED`, a retried `PREPARE` gets `REDIRECT`, and the new
  leader answers `TXN_UNKNOWN`. Run it again from `BEGIN`.
- A prepared transaction is in the log and survives the leader change: `COMMIT` or `ROLLBACK` it
  by its id on the new leader.
- `rrc_publish` now documents `RRC_SRV_BUSY`.
- Impact: optional. An SDK can now retry a publish on `BUSY` with the same message id, where it
  used to see `INTERNAL`, whose outcome may be unknown. An SDK that retries `COMMIT` or `PREPARE`
  on `BUSY` must still handle `TXN_ABORTED`, `TXN_UNKNOWN` or a `REDIRECT` by starting the
  transaction again.

### 2026-12-05 · 3e539e9 · Protocol, C API, server behavior: leader transfer

- New frames `LEADER_TRANSFER` (75) and `LEADER_TRANSFER_OK` (76). A request names the group
  (`cluster` for the cluster group) and optionally a target node by host and port. With no target
  the leader picks the voter with an ok health report and the highest log index, ties by the
  lowest id.
- Needs admin on `*`. A node that does not lead the group answers `REDIRECT` to its leader.
- `LEADER_TRANSFER_OK` means the transfer started, not that it finished. A target that already
  leads gets its own id at once.
- New error codes: `NOT_VOTER` (40) and `NO_CANDIDATE` (41). The request can also get
  `NOT_FOUND` (no such group), `NOT_MEMBER`, `NOT_CAUGHT_UP` (no ok report, or the target lacks
  committed entries) and `BUSY` (a transfer already runs: retry).
- `GROUP_INFO` flag bit 4 (`RR_NET_GROUP_TRANSFER`): the answering node leads the group and a
  transfer runs.
- While a transfer runs, the group refuses writes for at most one election timeout.
- C API: `rrc_leader_transfer`, `rrc_leader_transfer_t`, `rrc_group_wait_leader` (polls the group
  list on the same connection until the transfer is over), and `rrc_group_t.transferring`.
- Known issue, publish: a single publish refused during a transfer gets `INTERNAL` (7), not
  `BUSY` (6). The message was not committed. Until this is fixed, an SDK cannot tell this case
  apart from a real `INTERNAL`, whose outcome may be unknown.
- Known issue, transaction: a `COMMIT` refused during a transfer gets `BUSY` (6), but the server
  has already dropped the transaction. A retried `COMMIT` gets `TXN_UNKNOWN`: nothing of the
  transaction was committed, and it must be run again from `BEGIN`.
- Both are server bugs, to be fixed in the server. Impact: optional (new admin call). Until the
  fix, check how your SDK handles `INTERNAL` on a publish and `TXN_UNKNOWN` after a retried
  `COMMIT`.
- Fixed: both known issues, in the entry "writes refused during a leader transfer" above.

### 2026-12-05 · 03ca205 · C API: one call frees the group list

- `rrc_group_free(rrc_group_t *groups)` loses its count argument. The groups and the member rows of
  every group are in one block. `rrc_group_t.members` points into that block.
- Impact: required for an SDK that wraps the C API and used the two-argument form from bfddd32.
  That form was in no release.

### 2026-12-05 · bfddd32 · C API: group list

- New: `rrc_group_list`, `rrc_group_free`, `rrc_group_t`, `RRC_GROUP_CLUSTER_NAME` (`"cluster"`),
  `RRC_GROUP_DEFAULT_NAME` (`"default"`), and `RRC_ZONE_MAX`, `RRC_TAGS_MAX`, `RRC_TAG_MAX`.
- The list is the cluster group first, then the default group, then the others in the order they
  were made. The library reads the list again when its length changes during the read, and
  returns `RRC_ERR_SERVER` with `RRC_SRV_BUSY` when it keeps changing.
- Impact: optional (new admin call).

### 2026-12-05 · 4a87854 · Protocol, server behavior: GROUP_LIST

- New frames `GROUP_LIST` (73) and `GROUP_INFO` (74). One group per request, by index: 0 is the
  cluster group, 1 the default group, then the others in id order. An index past the end gets a
  reply with no name, tags or rows. A reply is at most 4,947 bytes.
- Needs monitor or admin on `*`. Any node answers from its own view: the request is never
  redirected.
- `GROUP_INFO` carries the leader, the members with their health (in the `NODE_LIST_OK` row
  layout, where bit 1 marks the leader of this group), the topic count, the log size (an upper
  bound), flags (cluster, default, degraded, hosted) and the zone and tag filters (empty until
  placement is built).
- Behavior change: in `NODE_LIST_OK`, the leader flag (bit 1) now marks the leader of the cluster
  group, not of the default data group.
- Behavior change: the group name `cluster` is reserved. `TOPIC_CREATE` with `NEW_GROUP` and the
  group `cluster` now gets `GROUP_EXISTS` (39). Before, such a group could be made.
- Impact: required if your SDK shows or uses the `NODE_LIST_OK` leader flag, or lets a user name a
  new group. Optional for the new frames.
