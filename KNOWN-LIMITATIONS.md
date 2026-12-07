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
that group for the first time or after it lost its copy. The window closes when the group's log
reaches the node.

What to do: let one membership change finish before the next one starts.

Fix planned: yes. The leader of the group sends its member list to a node that joins, so the node
never starts from the row.
