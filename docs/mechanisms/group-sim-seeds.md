# The group simulator's failing seeds

`group_sim_test faults VOTERS 1 1000 10000` (the release gate's row, `test/group/sim_test.cc`) fails
five seeds at strata 4fef2872 with consensus at f6bc2785: seed 374 at 3 voters (reported as a digest
divergence at node 2), 523 at 3 voters, and 73, 322 and 617 at 5 voters (the cluster does not
settle). Each reproduces alone: `group_sim_test faults V S S 10000`.

## The cause

One cause for all five, in the simulator's host, not in `strata::group`. No seed diverges.

The invariant that breaks is "the cluster settles": at the first settle for 523, 73, 322 and 617,
at the second (after the clients drain) for 374. In each, one replica's retained log holds
consensus's `log_entries` limit, 64 (`test/group/world.hh:79`). A follower refuses every append past
that limit (consensus `include/consensus/core.h:1418`: `AppendResponse{false, 0, replace_from}`), so
its commit index never moves, and only a checkpoint of that replica frees its log.

| voters, seed | stuck replica | its log | the leader's append, refused | its last checkpoint |
|---|---|---|---|---|
| 3, 374 | node 2, applied 116 | base 53, last 117 | prev 117 (term 12): hint 118 | 53 (event 5961); one from event 7352 parked |
| 3, 523 | node 3, applied 126 | base 62, installed | prev 126 (term 10): hint 128 | none after the install |
| 5, 73 | node 5, applied 94 | base 32, last 95 | prev 95 (term 15): hint 96 | 32 (event 2649) |
| 5, 322 | node 2, applied 69 | base 8, last 69 | prev 69 (term 16): hint 70 | none past 8 |
| 5, 617 | node 5, applied 69 | base 5, last 69 | prev 69 (term 10): hint 70 | 5 (event 1250) |

The host's checkpoint policy (truncation, `docs/REPLICATION.md`, "Xapiand mapping") keeps each
replica's log under consensus's limits, each replica on its own schedule. The simulator's host has
no such policy: it checkpoints one random data member at 1/150 per step through one cluster-wide slot
(`sim_test.cc:617`), during the fault phase only (`sim_test.cc:639`), and `finish` heals, drains and
settles with no checkpoint (`sim_test.cc:723-725`; `world.hh:480`). A replica the dice skip for 64
entries, or one that installs late in the run, fills its log and stays full. The fault model it
breaks: each replica's host checkpoints that replica before its retained log reaches consensus's
log limits.

Seed 374 adds the slot's coupling. Node 2 leads with an install flight to node 1 that lost a
transfer frame to an isolated leader at event 6064. Its checkpoint from event 7352 is refused `Busy`
past the flight's bundle, and the group waits for the flight's release (`group.hh:1556`, D5). The
release comes at `snapshot_timeout` (3600 ms, `world.hh:84`), longer than the whole fault phase
(2976 ms of simulated time at event 10000). The slot stays held until node 2's crash at event 9944:
no replica checkpoints for 2,592 events, and node 2's log grows from 53 to 117.

The divergence of 374 is the check's reading of a lagging replica: `finish` compares every data
member with the replay through the first member's applied index (118, `sim_test.cc:740`), and node 2
applied 116. Node 2's digest equals the replay through its own 116.

## The proof

A checkpoint at every data member (the rows' `compact()`) before a settle that failed makes all five
seeds pass every check. A truncation policy in the simulator, each data member checkpointed once it
applied 32 entries past its latest bundle (`recovered().position`), one checkpoint per member at a
time, and every member truncated before each settle, passes seeds 1-1000 at 10,000 steps at 3 and 5
voters (local run of 4fef2872 with the patch: 10.6 and 10.8 million events, about 55,000 and 51,000
checkpoints) and the simulator's twelve ctest rows.
