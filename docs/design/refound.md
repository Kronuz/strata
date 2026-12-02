# Re-found: a lone voter's group carried into another cluster

Status: design (quest strata-refound), for the design review. Builds after it is approved, in its
own quest, once `consensus:create-from-capture` exists (Contracts). Line references:
strata:58dca8ef, consensus:6f7d92d, journal:0163834, Xapiand:14eda2c05 (the cluster branch).

A solo node's groups are lone voters of its own cluster. When it joins another (Xapiand's
cluster A9, M3), each group keeps its committed records as the lone voter of a group the new
cluster placed, and nothing of the old group can ever vote in it. No index or set bytes move.

## D1. A new group whose base is the old group's last checkpoint

The re-found closes the old group, which checkpoints at its commit index, and founds a new group
whose log starts at that checkpoint: base (P_b, T_b), the checkpoint's bundle as the base's
application artifact. Everything else is new:

| | Old group | New group |
|---|---|---|
| Group id | the old cluster's (or, single-node, `group_id(uuid)`, shard_group.cc:703) | the new root's reservation; may equal the old id numerically |
| Configuration identity | old cluster id, `'G'` + old id + old record incarnation (shard_map.cc:74); single-node: `'X'`, `'G'` and zeros (shard_group.cc:529-530), the same on every solo node | the new cluster id, `'G'` + new id + new record incarnation |
| Member incarnation | the old node id (a fixed configuration's member is its node, worker.h:136) | the new node id, `next_incarnation` above it |
| Journal | rows under the old id and its host-table incarnation | a new host-table incarnation (host.h:259-269), its own journal identity |
| Log | deleted after the marker (D2) | base (P_b, T_b), hard state {term T_b, no vote, commit P_b}; the first election is T_b + 1, the first entry P_b + 1 |
| Index head H | (P_b, T_b): the close's checkpoint aligns strata at P_b (journal-binding D5) | unchanged: H equals the new log's base, journal-binding D2's first clause |

Terms continue from T_b: the bundle and the index name the entry (P_b, T_b), and a hard term
below the base term is not a Raft state. Entries through P_b are the old group's history.

## D2. The marker is the commit point

`rf` in the index directory (beside install's `ip` and repair's `rd`) names: the old id, its
host-table incarnation and its fixed configuration; the target's id, cluster and configuration
identities, local node and journal identity; the close checkpoint's bundle bytes; a CRC32C. It is
written as repair's marker is (repair.hh:62-76): `rf.tmp`, synced, renamed, directory synced.

Before the marker the old group stays whole; after it recovery only goes forward. The marker
holds the bundle, so the old journal goes before the new group exists, as an equal id requires.

## D3. Full barriers, whatever the flush mode

The close checkpoint's strata commit and the marker are synced with a full barrier
(`F_FULLFSYNC` on macOS) even in plain mode. A lone voter has no source to reinstall from: if a
power cut kept the marker and dropped strata's commit, the new group's base would be past H and
the gate would refuse it with nothing to repair (journal-binding D6). Two barriers per group, once.

## Lifecycle

Each state leaves by an event at this node. "Restart finds" is what recovery reads when the
process dies in that state.

| State | On disk | Leaves by | Restart finds |
|---|---|---|---|
| Serving old | old group stored; no marker | `refound(old, target)` passing R → Closing; refused by R: stays, nothing written | the old group; opens as today |
| Closing | proposals refused (`closing_`); the close's checkpoints run until one covers the commit index (group.hh:380-393) | the close checkpoint published, the row closed → Marking | no marker: the old group, closed or stored; Xapiand opens it and calls `refound` again |
| Marking | `rf.tmp` | renamed, directory synced → Marked | as Closing; the open sweeps `rf.tmp` |
| Marked | marker; old group closed (or stored, if its close was not yet durable) | old group deleted → Left | marker: `refound_finish` deletes the old group, then the new one opens |
| Left | marker; the host holds no group at the old incarnation | `group::open` as the target, status `none` → found from the marker's bundle → Founded | marker, no old group: the target's open founds |
| Founded | marker; new group's base (P_b, T_b) and artifact | the open's gate holds H (= base) → Opening | marker, new group whole: the open recovers it as any stored group |
| Opening | Start: term T_b + 1, NoOp at P_b + 1 | adopt the bundle, unlink the marker on the chore before any range applies → Serving new | as Founded: a NoOp is the only entry past P_b |
| Serving new | no marker | — | the new group; the old id's open over this directory finds no group and its index head refused by D4 |

R, the refusals (`refound_refused`, before `closing_`, nothing written): the membership is not one
voter on this node; the replica is damaged or holds a stage; the target is not a lone voter of its
`local`; the target's cluster and configuration identities equal the old ones; a marker already
names another target.

The open's rules with a marker (journal-binding's lifecycle, steps 2 and 12):

1. The open's id is not the marker's target: refused, `group_fenced` "re-founded as group N of
   cluster C"; the old group never serves again.
2. The target's identities differ from the marker's: refused, naming both.
3. The target with host status `none`: `create_from_capture` with the marker's bundle, then the
   stored path; `restored` is the marker's bundle.
4. The target stored or closed: the stored path; the marker goes at step 12 as in 3.

A crash inside the found leaves the host without the new group or with it whole (the ask's
requirement), so rule 3 never founds over a group that served.

## Why an old copy never votes

An old copy is any byte copy of the old journal, index or data directory, taken at any time.

1. Transport: a hello carries the cluster, group and epoch identities and each side refuses
   another (hello.h:48-52); the old copy's are the old ones. Before that, its node hello names the
   old cluster (host_transport.h:46) and its certificate chains to the old CA.
2. Recovery: a journal copy placed under the new id fails `Recovery`, whose checkpoint state must
   carry the expected configuration (storage.h:154); a closed record binds the identities, the
   group id and the host-table incarnation (driver.h:786-792).
3. Membership: the new group's membership names one incarnation, the new node id. A vote counts
   only from a voting member (`votes_in`), and a new member joins as a learner at an incarnation
   above `next_incarnation` (membership.h:128-130), so an old copy can enter only as a new learner
   that installs from the leader, in an empty directory (journal-binding Q2).
4. Without D1's identity change, the old single-node identity (`'X'`, `'G'`, local 1) is the same
   on every solo node, and node 1 is the new cluster's founder: an old copy would speak as
   incarnation 1 of a group whose hello it matches. R refuses a target with the old identity.

## Contracts

`strata:refound` (strata::group provides; Xapiand's cluster A9 consumes), in
`include/strata/group/refound.hh`:

```cpp
struct refound_target { cs::GroupId id; cs::GroupOptions options; jn::Identity identity; };
struct refound_refused : std::runtime_error { using std::runtime_error::runtime_error; };

// On the old group's loop, the group open and lone voter. Closes it at its commit index, writes
// the marker, deletes the old group; the base the new group will hold, (P_b, T_b). Then open a
// group(to_loop, {target.id, target.options, target.identity}) over the same directory and index:
// its open founds it (D2's rules). Throws refound_refused before anything changes; any failure
// after the marker is completed by refound_finish and the target's open.
template <class App> task::task<cs::LogBoundary> refound(group<App>& old, refound_target target);
// At start, before any group opens over `directory`: the marker's target id, if any.
std::optional<cs::GroupId> refound_pending(jn::IO& directory);
// Deletes the old group the marker names, in `from`'s host, when it still holds that incarnation:
// closed, by the host's delete; stored, by recovering it ungated with the marker's configuration,
// then Driver::leave. No marker: nothing.
task::task<void> refound_finish(jn::IO& directory, loop& from);
```

Xapiand's carry (M3), per shard, after the root commits the reservation: `refound`, then the
target's open. At each start, per shard directory: `refound_pending`; with a target,
`refound_finish` and the target's open, never the old group's.

`consensus:create-from-capture` (consensus provides; strata consumes), an ask for Detent's lead:

```cpp
// Founds the group as create does, its log's base at the capture's (through, term): hard state
// {term, no vote, commit = through}, applied = through, the capture's bytes the base checkpoint's
// application artifact. A crash leaves the host without the group or with it whole. Recover then
// restores the base as from any checkpoint; Start campaigns at term + 1.
template <capture Capture>
task::task<void> create_from_capture(GroupId, journal::Identity, Capture source, task::cancel_token = {});
```

## Alternatives

| | Cost | Lost because |
|---|---|---|
| **Chosen**: new group at the old checkpoint's boundary | one consensus addition (a founding base); a marker and three calls in strata; no core change | — |
| Rebase: a fresh group at base 0, strata's head rewritten to (0, 0) | no consensus change; a strata core path that moves the applied position back, which applied-term refuses (applied-term.md:15); a second seed artifact beside consensus's checkpoints | a group opened with no bundle unlinks the set's files and empties the application state (group.hh:1289, 1320, 1325), so the set and state need that seed: two ways to start a group's state, and every position strata keeps (pins, stages, bundles) restarts at 0 |
| Re-identify in place: consensus rewrites the stored configuration | no new group; the largest consensus change | the id must change anyway (two roots' counters collide, and journal rows are keyed by it), and checkpoints, closed records and turn-log records carry the old identity: a rewrite of records consensus treats as immutable |

## Checks

Group tests in `test/group/`, each run as a job; each mutant fails only its case
(`--fails-without`).

- C1, a crash at every step: kill and power cut (journal's fault IO, full and plain modes) at
  each write from the close checkpoint's commit to the marker's unlink, ids distinct and equal,
  hosts one and two. Each restart ends Serving new with C3's digest, the old incarnation absent,
  the base (P_b, T_b); or, before the marker, Serving old, and a second `refound` completes.
  Mutants: `marker-after-delete` (a crash between leaves neither group nor marker: D4 refuses),
  `marker-unsynced` (no directory sync before the delete), `id-only` (`refound_finish` decides by the id, not
  the host-table incarnation: with equal ids it keeps the old group, and the target's open fails
  recovering the old journal), and
  `plain-capture` (D3's barrier dropped: the power-cut case is refused).
- C2, an old copy never votes: a copy of the data directory taken before `refound`. (a) Its
  journal placed under the target id is refused at recovery; (b) run as a solo node beside the new
  cluster, its frames to the new group are refused and no leader of the new group, grown to three
  voters, counts its vote over 20 elections; (c) the old group's open over the re-founded
  directory is refused (rule 1). Mutant `identity-kept` (R's identity check removed, the target
  given the old identity): (b) dies.
- C3, the records identical: a digest of every document, every set file's bytes and the
  application state, taken before `refound`, after the target's open, after a restart, and on
  each of two learners installed from the founded base. A write after the re-found lands at
  P_b + 2, term T_b + 1. Mutants `found-empty` (the found without the artifact) and
  `close-unwaited` (the bundle taken before the checkpoint covers the commit index: an
  acknowledged write is missing).
- C4, refusals change nothing: two voters, a learner, a damaged replica, a stage, a marker
  naming another target, the target's identity equal to the old; the index, the set and the
  journal's recovered state byte-equal. Mutant `voters-unchecked`.
- C5, consensus's own (Detent's quest): `create_from_capture` killed at each write leaves the
  host without the group or with it whole; recover restores the base, hard term and artifact;
  Start campaigns at T + 1.
- C6, the cost: 1,000 lone voters re-founded on one host under `quiet exclusive`, on APFS and
  ext4: wall time and syncs per group, reported as measured (M3 budgets only the root's commits).

## Open questions

- Q1. An index hand-copied from an old copy that ran on after the copy (its own solo cluster)
  into the new group's directory can hold (P, T) with the same pair as a new entry: the binding
  cannot tell two groups' histories apart. This is journal-binding's limit between any two groups
  today, not the re-found's. (a) Accept, stated in group-open.md; (b) bind the index's uuid to the
  journal identity at open, its own quest. Recommend (a).
- Q2. Index salvage (Xapiand M9) re-forms a group from one surviving voter of several: the same
  call with R's lone-voter rule relaxed gives it a fresh identity no old member can vote in.
  Recommend: refuse here; M9's design decides.

## First buildable steps

1. `consensus:create-from-capture` (Detent's lead).
2. Meanwhile, in strata: the marker (encode, decode, the synced write and unlink), R, and
   `refound` through Left with the old group's close keeping its last bundle; C4.
3. With the ask: the open's rules 1 to 4, `refound_pending`, `refound_finish`; C1 to C3, C6.
