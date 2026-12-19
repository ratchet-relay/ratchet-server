# Known limitations

This file lists limits of the server that are known and accepted for now: what happens, who is
affected, and what to do about it. Each entry says whether a fix is planned.

Limits that come from a standard's own limits (name lengths, nesting depth and so on) are not
listed here. They are in the design file of their subsystem and in the error that refuses the
input.


## A node dropped from the cluster keeps its group copies

What happens: a node that is removed from the cluster never applies its own removal, so it never
sees the group rows that stop listing it. Its copies of data groups stay on its disk, and its
groups stay open while it runs.

Who is affected: an operator who removes a node from the cluster and keeps the machine.

What to do: stop the removed node and delete its `txlog_dir`, `data_dir` and `datadir` folders.
Do this before `rr_cluster add-node` brings the machine back: a node that kept its disk is not
taken back as it is.

Fix planned: yes. The two-step node drop of V5-5 first takes the node out of every group row,
so each copy is deleted while the node still applies the cluster log, and only then removes it
from the cluster.


## A node that opens a group with no saved state can start with a wrong member list

What happens: the node takes the group's nodes and votes from the group's row. The row is what the
group will be, not what it is: a listed voter that the group has not added yet counts as a voter
on this node until its add arrives (a Debug build stops on a Raft assert there), and a node that
was dropped from the cluster but is still in the group is missing until its removal arrives.

Who is affected: a cluster that changes a group's row, or drops a node, while another node opens
that group for the first time. The window closes when the group's log reaches the node.

What to do: let one membership change finish before the next one starts.

Fix planned: yes. The leader of the group sends its member list to a node that joins, so the node
never starts from the row.


## A node that lost its copy of a group is repaired by hand

What happens: a node that held a copy of a data group and starts without the group's saved state
does not open that group. It logs an ERROR every 5 seconds that names the group and the folders,
and its other groups run. The other nodes still count it as a member of the group, so the group
has one voter less until the repair. While a group is refused, the node looks for groups to open
or delete every 5 seconds, not at once.

Who is affected: an operator whose node lost `<txlog_dir>/<group id>`. A crash while a node
installs a snapshot is not affected: that copy held nothing, and the node takes the snapshot again.

What to do: run `rr_cluster drop-node` for the node, stop it, delete its `txlog_dir`, `data_dir`
and `datadir` folders, start it and run `rr_cluster add-node`. This repairs every group of the
node at once: there is no repair of one group yet. A standalone node has no other copy: restore
`<txlog_dir>/<group id>` and `<data_dir>/<group id>` from a backup. To accept the loss, stop it,
delete the file `<txlog_dir>/<group id>.held` and start it: the group starts empty, with the node
as its only voter.

Fix planned: yes. The per-group member commands of V5-5 repair one group, and a copy id lets the
cluster repair a lost copy on its own.


## A data group whose files cannot open or whose consensus fails is held out until rrd restarts

What happens: a data group whose open fails in a way that does not clear while rrd runs is held
out on that node: it is not opened and not tried again, its other groups run, and health reports
the node degraded with the group named. Such a failure is damaged or missing saved data
(status -5), a setting that does not fit the saved files, such as `file_encryption_enabled`, or a
file from another format version (status -1), and a topic folder that holds the files of another
topic (status -11). The node logs one ERROR that names the group, the reason and the folders.
Other failures, such as a folder without permission or a full disk, are tried again every 5
seconds and the group opens once the cause is fixed. A data group whose consensus step fails
while it runs is held out the same way: an I/O error that the step returns (status -2), or a copy
that disagrees with the leader on a committed entry (status -5, see "A cluster node cannot be
restored" below), a failed write or sync of its log (status -2), or a write of its topic segments
that fails other than for a full disk or no memory. Its clients are sent to the other nodes. A log
that finds the disk full when it starts a new file is not a failure: the group waits for space and
resumes without a restart (health reason `log disk full`). Nor is a segment write that finds the
disk full or no memory: the group stops applying entries, tries the write again every second and
resumes without a restart (health reason `segment writes stalled`). On Linux one full-disk case is
held out instead: the early writeback of a segment (`segment_writeback_bytes`) that finds the disk
full, which happens mostly on thin-provisioned, network or copy-on-write storage. After such a
failure the kernel may have dropped the data, as after a failed fsync, so a retry is not safe.
The cluster group is
not held out this way: damaged cluster group data, a failed write or sync of its log, or a failure
that its consensus step returns while it runs, stops the node.

Who is affected: an operator whose node has damaged files in one group, or who changed
`file_encryption_enabled` on a node that holds data.

What to do: fix the cause (restore the setting or the file) and restart rrd. To repair damaged
data from the other copies, repair the node as for a lost copy (above). A few failures that do
not clear are still tried again every 5 seconds: a block larger than `total_allocated_memory`
and a disk read error. Alert on degraded health (`rr_health` exit 6), not only on unhealthy
(exit 7): a held-out group shows only there and in one ERROR line.

Fix planned: yes. The per-group member commands of V5-5 repair one group without a restart.


## A very large partition write that finds the disk full holds its group out

What happens: a write of the topic segments that finds the disk full or no memory is kept and
tried again every second, and the group resumes by itself (see above). One case is not: an entry
with more than 32,768 messages for one partition is written on the Raft thread, not through the
partition's writer, so it cannot wait there. If that write finds the disk full or no memory, the
group is held out on the node until rrd restarts, with an ERROR that names the group.

Who is affected: an operator whose clients send many small messages to one partition in one
transaction or batch (an 8 MB entry of 200-byte messages has about 40,000), on a node whose
`data_dir` fills up.

What to do: free space in `data_dir` and restart rrd. The entry is in the log and is written at
the start.

Fix planned: not yet. It needs a way to keep such a write on a writer that is not in its queue.


## Damage to the newest log writes, after the synced mark, is taken for a torn write

What happens: when rrd opens a group, the last block of the log and of each topic segment may
fail its check. A block at or below the group's last checkpoint, or a log entry at or below its
synced mark (`synced.mta`), was synced, so the damage is reported: the group is held out (the
cluster group stops the node) and no byte is changed. A log entry written after both cannot be told
apart from a write that a crash cut short, so it is cut off as a torn write, with no error. With
the default `[storage] synced_mark_interval = 1s` that is up to one second of the newest writes. A
segment block cut after the checkpoint is written again from the log, so it loses nothing.

Who is affected: a node whose disk damages its newest data (a bad sector, a bit flip) and then
crashes or is killed within the mark interval. In a cluster the cut entries come back from the
other copies; on a standalone node they are lost.

What to do: set `synced_mark_interval = 0` where no write may be lost this way; each commit batch
then costs a second fsync. Use disks that report read errors. A damaged block that is reported
stays on disk for a repair from a backup or from the other copies.

Fix planned: no, it is the trade-off of `synced_mark_interval`. A command that drops a damaged tail
on purpose is GitHub issue 184.


## A node that lost its cluster group serves nothing until it is repaired

What happens: a node that held a copy of the cluster group and starts without its saved state
(`<txlog_dir>/0`), while the held mark `<txlog_dir>/0.held` is still there, stays up and holds the
cluster group out: it gives no vote and takes no log and no snapshot of it. It logs an ERROR every
5 seconds. Without the cluster group the node has no topic table, no ACL rules and no member
list. It opens no data group, and with no member list it links to no other node and refuses
their links. The other nodes still count it as a voter of the cluster group and of each data
group that lists it, so each has one voter less until the repair. They keep dialing the node, and it logs a WARN for each link it refuses.
It answers every client request with `NO_LEADER`, which a client retries on another node, except
health: that answers any client with a certificate of the cluster's CA, unhealthy with the reason
`cluster group copy lost`, so `rr_health` exits 7. No other node sends a client to it.

Who is affected: an operator whose node lost `<txlog_dir>/0`.

What to do, clustered: run `rr_cluster drop-node` for the node, stop it, delete its `txlog_dir`,
`data_dir` and `datadir` folders, start it and run `rr_cluster add-node`. What to do, standalone:
restore `<txlog_dir>/0` from a backup. There is no way to accept the loss of the cluster group of
a standalone node yet.

Fix planned: yes. Automatic repair of a lost copy, planned with the copy id, covers the cluster
group too.


## A copy lost together with its held mark is not noticed

What happens: the mark `<txlog_dir>/<group id>.held` is how a node knows that it held a copy. If
the mark is lost with the copy while the node's cluster state survives, the node takes the group
for a new one and joins it without a vote, while the other nodes still count it as a voter. It
then never asks for votes in that group. This holds for the default group and for the cluster
group too. The node gives no vote in the group before it has the log again. The same path is
right for a copy that held nothing: a snapshot install that a crash cut short.

Who is affected: an operator who deletes files inside `txlog_dir` by hand. A lost `txlog_dir` as
a whole is not affected: the node then has no cluster state and must be added again.

What to do: repair the node as in the entry above.

Fix planned: yes. A copy id in the group's member rows, planned with V5-5.


## A cluster node cannot be restored from a copy of its folders

What happens: a cluster node started from an older copy of its folders (a disk or volume
snapshot, a file copy) votes and acknowledges as if nothing had happened. Entries it had
acknowledged before the restore may have been committed with its vote, so a leader elected
without them loses committed data. A node that holds an entry as committed while the cluster
has another one in its place logs an ERROR that names the group. A data group is then held out on
that node, also after a restart, and the node goes on with its other groups; in the cluster group
the node stops. A node knows that an entry was committed up to its synced mark, also after a
crash. Not compared, so replaced without an ERROR: the entries committed in the last
`[storage] synced_mark_interval` before a crash (with `off`, all of them since the last checkpoint),
and the entries under a snapshot that the leader sends in place of its log.

Who is affected: an operator who restores a cluster node from a disk snapshot or backup. A
standalone node may be restored: it has no other copy to disagree with. Its clients then see the
offsets and sequences handed out after the copy given out again.

What to do: bring a cluster node back by dropping it, emptying its folders and adding it again
(`rr_cluster drop-node`, then `rr_cluster add-node`).

Fix planned: yes. A backup and restore tool that takes a consistent copy from a running node and
founds a new cluster from it.


## Each client connection has its own thread

What happens: the server starts a thread for each client connection, up to `max_connections` plus
the reserved monitor and admin slots. `[resources] network_threads` is read but not used yet. The
connections to the other nodes do run on a few event loops (`node_connection_threads`).

Who is affected: a node with many client connections, which pays a thread stack and a context
switch per connection.

What to do: keep `max_connections` to what the machine runs well as threads.

Fix planned: yes. Client connections move onto `network_threads` event loops, as the node
connections did.


## The resolve-txn dry run does not show the state of the transaction

What happens: `rr_cluster resolve-txn --id=GROUP:INDEX --abort` without `--force` prints the id
and what the rollback does, then exits 3. It does not say whether the transaction is prepared,
committed or unknown: no client call reads the state of one prepared transaction.

Who is affected: an operator who decides whether to roll back a prepared transaction.

What to do: read the WARN line of the server log, "prepared transactions pin the log, the oldest
is GROUP:INDEX and is N s old": it names the oldest prepared transaction and its age. Then check
the database of the client before you give `--force`. With `--force`, a committed or unknown id
changes nothing: the tool says so and exits 3.

Fix planned: yes. A client call that reads the state of a prepared transaction, from the client
library work; the dry run then prints the state.


## A request whose outcome is unknown gets no reply

What happens: a request that was taken (its log entry is in the log) gets a definite answer,
however late. But in a few cases the node cannot learn the outcome, and it closes the connection
with no reply: the node crashes or is killed, the drain ends (`[server] shutdown_drain_ms`) with
the entry not yet applied, the group of the request closes on this node, or the connection is
lost first. The entry may still commit on the other nodes. A client that times out first
(`RRC_ERR_TIMEOUT`) is in the same place.

Who is affected: a client that sends a change or a publish and loses the node before the answer.
A retry of a publish can store the message twice, and a retry of `TOPIC_CREATE` can get
`TOPIC_EXISTS` for a topic it created itself.

What to do: treat `RRC_ERR_IO` and `RRC_ERR_TIMEOUT` on a request as "outcome unknown". Read the
state before a retry (the topic list, the ACL, the cursor), or give each publish a message id so
that a repeat is refused as a conflict. `BUSY` and `STOPPING` are always safe to retry.

Fix planned: yes. An idempotency key on each request (issue 75) lets a client send the same
request again and get the answer of the first one.


## A snapshot sent just after a topic drop fails until the next checkpoint

What happens: a node sends a lagging peer the snapshot of its last checkpoint. When that
checkpoint is older than a topic drop that this node has applied, the snapshot names the dropped
topic, whose folder this node has already moved aside under `.dropped-<topic id>`. Reading the
topic's files by name fails, the transfer fails, and the peer asks again. The checkpoint that
follows the drop (begun as soon as the drop's writers are done) moves the snapshot past the drop,
and the next try works.

Who is affected: a peer that needs a snapshot in the short window after a topic drop, usually one
checkpoint long.

What to do: nothing; the peer retries. A drop on a node whose disk is full keeps its tombstone
folder until a checkpoint can be saved, the same as the files of the dropped topic stayed before.

Fix planned: no. A snapshot could read a dropped topic's files from its tombstone folder, at the
cost of a source path per file; the window is too short to pay for it today.
