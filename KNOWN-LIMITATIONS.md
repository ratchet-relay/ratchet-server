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
node at once: there is no repair of one group yet.

Fix planned: yes. The per-group member commands of V5-5 repair one group, and a copy id lets the
cluster repair a lost copy on its own.


## A node that lost its cluster group serves nothing until it is repaired

What happens: a node that held a copy of the cluster group and starts without its saved state
(`<txlog_dir>/0`), while the held mark `<txlog_dir>/0.held` is still there, stays up and holds the
cluster group out: it gives no vote and takes no log and no snapshot of it. It logs an ERROR every
5 seconds. Without the cluster group the node has no topic table, no ACL rules and no member
list. It opens only its default group, and with no member list it links to no other node and
refuses their links: that copy gets no message of the group and gives no vote. The other nodes
still count it as a voter of the cluster group and of the default group, so each has one voter
less until the repair. They keep dialing the node, and it logs a WARN for each link it refuses.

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


## A lost default group takes no part until the node is repaired

What happens: a node that held a copy of the default group and starts without its saved state
(`<txlog_dir>/1`), while the held mark `<txlog_dir>/1.held` is still there, stays up and holds the
group out: it runs an empty copy that takes nothing from the other nodes, gives no vote and takes
no snapshot. It logs the same ERROR every 5 seconds as for any other group. Its other groups and
its vote in the cluster group go on. The other nodes still count it as a voter of the default
group, so that group has one voter less until the repair.

Who is affected: an operator whose node lost `<txlog_dir>/1`.

What to do, clustered: repair the node as in "A node that lost its copy of a group is repaired by
hand". What to do, standalone: there is no other copy. Restore `<txlog_dir>/1` and `<data_dir>/1`
from a backup. To start the default group empty and accept the loss, stop the node, delete the
file `<txlog_dir>/1.held` and start it. For another group of a standalone node there is no way to
accept the loss yet: without its mark the group opens with no voter and never gets a leader.

A node that lost `<txlog_dir>/1` together with the mark is not held out: see "A copy lost
together with its held mark is not noticed". It is not forming and takes no founding.

Fix planned: yes. The default group becomes a group like every other, which removes the empty
copy.

