# Re-found: a lone voter's group carried into another cluster

Status: design (quest strata-refound), revised after its design review (CHANGES: F1 to F11). It
builds after approval, in its own quest, once its two asks exist (Contracts). Line references:
strata:58dca8ef, consensus:6f7d92d, journal:0163834, completion:834bbbd, Xapiand:14eda2c05 (the
cluster branch).

A solo node's groups are lone voters of its own cluster. When it joins another (Xapiand's
cluster A9, M3), each group keeps its committed records as the lone voter of a group the new
cluster placed, and nothing of the old group can ever vote in it. No index or set bytes move.

## D1. A new group whose base is the old group's last checkpoint

The re-found closes the old group, which checkpoints at its commit index, and founds a new group
whose log starts at that checkpoint: base (P_b, T_b), the checkpoint's bundle as the base's
application artifact. Everything else is new:

| | Old group | New group |
|---|---|---|
| Group id | the old cluster's (single-node: `group_id(uuid)`, shard_group.cc:703) | the new root's reservation: the old id or one no group on this host holds (D4) |
| Configuration identity | old cluster id, `'G'` + old id + old record incarnation (shard_map.cc:74); single-node: `'X'`, `'G'` and zeros (shard_group.cc:529-530), the same on every solo node | the new cluster id, `'G'` + new id + new record incarnation |
| Member incarnation | the old node id (a fixed configuration's member is its node, worker.h:136) | the new node id, `next_incarnation` above it |
| Journal | rows under the old id and its host-table incarnation | a new host-table incarnation (host.h:259-269), its own journal identity |
| Log | deleted after the marker (D2) | base (P_b, T_b); hard state {term T_b + 2^32, no vote, commit P_b}; epoch 0; the first entry P_b + 1 |
| Index head H | (P_b, T_b): the close's checkpoint aligns strata at P_b (journal-binding D5) | unchanged: H equals the new log's base, journal-binding D2's first clause |

The base keeps T_b, the term the bundle and the index name. The hard term starts 2^32 above it,
so no term an old copy issues names a new entry: a copy that runs on as its own solo cluster
campaigns at T_b + 1 and appends at P_b + 1 exactly as an unshifted new group would. It reaches
T_b + 2^32 only after 2^32 elections, over a century at one a second; 64-bit terms leave room for
2^32 re-founds of one history.

## D2. The marker is the commit point

`rf` in the index directory (beside install's `ip` and repair's `rd`) holds a magic and version
(`STRF`, 1), the old id and its host-table incarnation, the target's id, cluster and configuration
identities, local node and journal identity, the close checkpoint's bundle bytes, and a CRC32C.
It is written as `rf.tmp`, made an ordering point ahead of its rename (a plain sync orders
nothing, so a cut could keep the rename without the bytes), renamed, then the directory synced
with the index device's flush (D3); an unknown version is refused, naming it.

It is written only when the old group closed into the host's table at the bundle: status
`closed`, its checkpoint at (P_b, T_b), its closed record present, strata applied at P_b. A close
can leave a `none` write durable past its last checkpoint (group.hh:316-326, 387-391; the store
releases instead, worker.h:690-697); then `refound` throws `refound_refused` with nothing written,
and the old group's reopen replays the write. Before the marker the old group stays whole; after
it recovery only goes forward, and the marker's bundle lets the old journal go before the new
group exists, as an equal id requires.

## D3. Full device flushes, in every mode

Plain mode on macOS syncs into the drive's cache, and journal commits end in plain directory
syncs (host.h:546-826). Plain mode's promise is that recent commits may be lost, not a whole
index; the re-found is rare, so it flushes the devices itself, whatever the mode:

| When | Device | Settles |
|---|---|---|
| before the close checkpoint's strata commit | the journal's | the old log through P_b: else a cut keeps strata's commit and loses the log's tail, and the old group is refused (journal older) |
| after that strata commit, before the close's table record | the index's | strata's head at P_b: else the journal's drive writes out the close's record, which forgets the log through P_b, while the index's drive loses the commit, and the old group is refused (index older) |
| the marker's sync | the index's | the marker |
| before the marker's unlink, on the recover path only (rule 4) | the journal's | the old group's delete and a found a kill cut before it returned, its record in the drive's cache: else a later cut keeps the unlink and loses both groups' state. A found that returned needs none: journal's `Store::found` flushes the device around its table commits and its publication's turn in every flush mode, durable on return (journal docs/mechanisms/sync-mode.md), the delete before it with it |

Each drive orders only its own cache, so every write a later one depends on is flushed on its own
device first. The marker needs no journal flush: what follows it reads the old group closed or,
when a cut lost the close's record, released (stored), and either leaves forward; that holds only
while the journal's table commit keeps its shard whole, old or new, under a plain power cut, which
the close's commit must do (journal: an ordered commit), not only the delete's.

A carry of many groups may batch each row once per device per phase (stop every shard's writes,
one flush, every close; every marker, one flush; every found, every unlink). The re-found's API has
no batched flush: `refound_cost`'s batched arm shares the journal's turns, not strata's flushes.

## D4. Ids and identities

`refound` refuses a target id the host holds (status not `none`) unless it is the old id. Xapiand's
root reserves target ids no group on the joining host holds (the join lists them), and Xapiand
deletes the old groups the carry does not re-found first; the root group is one (Xapiand
membership_root.cc:54). Every later decision names a group by its host-table incarnation, never by
id alone: two shards can trade ids across a carry.

## Lifecycle

Each state leaves by an event at this node. "Restart finds" is what recovery reads when the
process dies in that state.

| State | On disk | Leaves by | Restart finds |
|---|---|---|---|
| Serving old | old group stored; no marker | `refound(old, target)` passing R → Closing; refused by R: stays, nothing written | the old group; opens as today |
| Closing | proposals refused; checkpoints until one covers the commit index, the journal's device flushed just before each checkpoint's strata commit and the index's just after it (D3); the row closed | closed at the bundle (D2) → Marking. A checkpoint error, fence or ENOSPC: `refound` throws it; not at the bundle: `refound_refused`. Either way nothing is written and Xapiand reopens the old group | no marker: the old group, closed or released; it opens and replays; `refound` again |
| Marking | `rf.tmp` | renamed, then the index's device flushed (D3) → Marked | as Closing; the next marker write truncates `rf.tmp` |
| Marked | marker; old group closed, or released if a cut lost its close record | `Driver::leave` of the old id while the host holds the marker's incarnation there → Left | marker: `refound_finish` deletes it, then the target opens |
| Left | marker; no group at the old incarnation | the target's open (rule 3) → Founded | marker: the target's open founds |
| Founded | marker; the new group, durable on return | journal flush; the gate holds H = base → Opening | marker, the new group whole: the open recovers it |
| Opening | Start: term T_b + 2^32 + 1, NoOp at P_b + 1 | adopt the bundle; unlink the marker on the chore before any range applies → Serving new | as Founded |
| Serving new | no marker | none | the new group. The old id's open: distinct ids, no group, refused by journal-binding D4; equal ids, the new group, refused by Recovery's configuration check (storage.h:154) |

R, the refusals (`refound_refused`, nothing written): the membership is not one voter on this
node; the replica is damaged or holds a stage; the target is not a lone voter of its `local`; its
identities equal the old ones; its id is held by another group (D4); a marker already names
another target.

An old group lost or bounded after the marker cannot arise: only a recover bounds a group, and
nothing recovers the old group after its close. A lost turn log at the host's open (journal's
lost-bound) leaves it undeletable: with distinct ids the target still founds; with equal ids the
found is refused (host.h:265) and the open fails naming both, for the host's own salvage.

The open's rules with a marker (journal-binding's lifecycle, steps 2 and 12). The target's open
takes no closed record: one kept by id names the old group's identity (core.h:105).

1. The open's id is not the marker's target: refused, `group_fenced` "re-founded as group N of
   cluster C"; the old group never serves again.
2. The target's identities differ from the marker's: refused, naming both.
3. The target with host status `none`: H must equal the marker's (P_b, T_b), else refused with
   nothing written (create takes no `accept`); then `create_from_capture` with the marker's bundle
   at term T_b + 2^32, epoch 0, and the stored path with `restored` the marker's bundle.
4. The target stored or closed at an incarnation other than the marker's old one: the stored path.

Before the unlink on the stored path, the journal's device is flushed; a found that returned is
already durable (D3).

## Why an old copy never votes

An old copy is any byte copy of the old journal, index or data directory taken before the join
commits; a copy taken after holds the new identity, and Xapiand's admission refuses it (M7, A11).

1. Transport: a hello carries the cluster, group and epoch identities and each side refuses
   another (hello.h:48-52); the old copy's are the old ones. Before that, its node hello names the
   old cluster (host_transport.h:46) and its certificate chains to the old CA.
2. Recovery: a journal copy placed under the new id fails `Recovery`, whose checkpoint state must
   carry the expected configuration (storage.h:154); a closed record binds the identities, the
   group id and the host-table incarnation (driver.h:786-792).
3. Membership: the new group names one incarnation, the new node id. A vote counts only from a
   voting member (`votes_in`), and a new member joins as a learner above `next_incarnation`
   (membership.h:128-130): an old copy enters only as a new learner installing from the leader.
4. Without D1's identity change, the single-node identity (`'X'`, `'G'`, local 1) is the same on
   every solo node, and node 1 is the new cluster's founder: an old copy would speak as
   incarnation 1 of a group whose hello it matches. R refuses a target with the old identity.

## Contracts

`strata:refound` (strata::group provides; Xapiand's cluster A9 consumes),
`include/strata/group/refound.hh`:

```cpp
struct refound_target { cs::GroupId id; cs::GroupOptions options; jn::Identity identity; };
struct refound_refused : std::runtime_error { using std::runtime_error::runtime_error; };

// On the old group's loop, the group open and a lone voter. Closes it at the bundle, writes the
// marker, leaves the old group; answers the new group's base (P_b, T_b). Then open
// group(to_loop, {target.id, target.options, target.identity}) with no closed record over the same
// directory and index: its open founds it. refound_refused, or a close's own error, before the
// marker: nothing written. After it, refound_finish and the target's open complete it.
template <class App> task::task<cs::LogBoundary> refound(group<App>& old, refound_target target);
// At start, before any group opens over `directory`: the marker's target id, if any.
std::optional<cs::GroupId> refound_pending(jn::IO& directory);
// Driver::leave of the marker's old id on `from` when the host holds the marker's incarnation
// there (closed or released); else nothing. No marker: nothing.
task::task<void> refound_finish(jn::IO& directory, loop& from);
```

Xapiand's carry (M3), per shard, after the root commits the reservation (D4): `refound`, then
the target's open. At each start, per shard directory: `refound_pending`; with a target,
`refound_finish` and the target's open, never the old group's.

Two asks for Detent's lead, under Blocked on in the quest's journal:

```cpp
// consensus:create-from-capture. Founds the group as create does, its log's base at the
// capture's (through, term): hard state {term, no vote, commit = through}, term >= the
// capture's; applied = through; epoch 0; the capture's bytes the base checkpoint's artifact.
// Completes once the founded group (table entry, base checkpoint, artifact, hard state) is
// durable; a crash before leaves the host without the group or with it whole. Recover restores
// the base as from any checkpoint; Start campaigns at term + 1.
template <capture Capture>
task::task<void> create_from_capture(GroupId, journal::Identity, Capture source, Term term, task::cancel_token = {});

// completion:flush-device. A flush of the device's cache under this IO's directory now, whatever
// the flush mode: F_FULLFSYNC on macOS; on Linux and FreeBSD the directory's fsync, which already
// flushes there. journal::Host::flush_device() forwards to its IO.
virtual void IO::flush_device();
```

## Alternatives

| | Cost | Lost because |
|---|---|---|
| **Chosen**: new group at the old checkpoint's boundary | two small library additions (a founding base, a device flush); a marker and three calls in strata; no core change | none |
| Rebase: a fresh group at base 0, strata's head rewritten to (0, 0) | no consensus change; a core path moving the applied position back, which applied-term refuses (applied-term.md:15); a seed artifact beside consensus's checkpoints | a group opened with no bundle unlinks the set's files and empties the state (group.hh:1289, 1320, 1325): two ways to start a group's state, and every position strata keeps restarts at 0 |
| Re-identify in place: consensus rewrites the stored configuration | no new group; the largest consensus change | the id must change anyway (two roots' counters collide, and journal rows are keyed by it), and checkpoints, closed records and turn-log records carry the old identity, which consensus treats as immutable |

## Checks

Group tests in `test/group/`, each run as a job; each mutant fails only its case
(`--fails-without`). The crash order, the close and the ids are also modeled (Model).

- C1, a crash at every step: kill and power cut (faultfs, full and plain modes, the world's
  `host_disk` and `dir_disk` and one disk) at each write from the first journal flush to the
  unlink, and a power cut once the target serves (each drive losing its cache alone, and both);
  ids distinct, equal, and chained (shard C takes A's freed id; D4 refuses a swap); writes in
  flight at both ack levels. Each restart ends
  Serving new with C3's digest, the old incarnation absent, the base (P_b, T_b); or, before the
  marker, Serving old, and a second `refound` completes. Mutants: `close-unbarriered`, `close-flush-early` (the journal flush before the checkpoint
  loop: a write placed during the loop is past it),
  `unlink-unbarriered` (the stored path's flush before the unlink dropped), `found-unflushed`
  (journal's found flushes dropped, so nothing settles it before the unlink), `marker-unsynced` (the marker without its
  device flush), `marker-after-delete`, `unlink-before-found` (the found answered before it is
  durable), `id-only` (`refound_finish` deletes by id: A's finish deletes C's new group at A's
  freed id).
- C2, an old copy never votes: a copy of the data directory taken before `refound`. (a) Its
  journal placed under the target id is refused at recovery; (b) run as a solo node beside the new
  cluster, its frames to the new group are refused, and no leader of the new group, grown to three
  voters, counts its vote over 20 elections; (c) the old group's open over the directory, with the
  marker (rule 1) and after the unlink, ids distinct and equal (Serving new's row). Mutant
  `identity-kept` (R's identity check removed, the target given the old identity): (b) dies.
- C3, the records identical: a digest of every document, every set file's bytes and the state,
  before `refound`, after the target's open, after a restart, and on two learners installed from
  the founded base, with writes in flight at both ack levels and a `refound` at every event of
  lifetime's `points` harness. A write after the re-found lands at P_b + 2, term T_b + 2^32 + 1.
  Mutants `found-empty` (the found without the artifact), `marker-on-released` (the marker over a
  close that left a `none` write past the bundle).
- C4, refusals change nothing: two voters, a learner, damaged, a stage, a marker naming another
  target, the old identity, the target id held by another group, two shards swapping ids (both
  refused, D4), the open with other identities than the marker's (rule 2), rule 3's
  H off the bundle. The index, the set and the journal's recovered state byte-equal. Mutants
  `voters-unchecked`, `target-unchecked`.
- C5, the asks' own (Detent's quests): `create_from_capture` cut at each write leaves the host
  without the group or with it whole, and a power cut right after it returns recovers it whole;
  recover restores the base, the hard term and the artifact. `flush_device` in plain mode on
  faultfs settles the device's pushed writes.
- C6, the cost: 1,000 lone voters re-founded on one host under `quiet exclusive`, on APFS and
  ext4, flushes per group and batched per phase: wall time and flushes, reported as measured.

Model: `docs/design/refound/refound_model.py` (the review's `switch_crash_model.py` beside it,
extended; its job is in the build quest's journal) passes the design in plain and
full modes on one and two devices, and kills `close-unbarriered`, `close-flush-early`, `unlink-unbarriered`,
`marker-unsynced`, `marker-after-delete`, `unlink-before-found`, `marker-on-released`,
`target-unchecked` and `id-only`. Its ids part models kills only, not power cuts.

## Open questions

- Q1. Index salvage (Xapiand M9) re-forms a group from one surviving voter of several: the same
  call with R's lone-voter rule relaxed gives it a fresh identity no old member can vote in.
  Recommend: refuse here; M9's design decides.

## First buildable steps

1. The two asks (Detent's lead).
2. Meanwhile, in strata: the marker (encode, decode, its write and unlink), R, the close-at-bundle
   check, and `refound` through Left; C4.
3. With the asks: the flushes, the open's rules, `refound_pending`, `refound_finish`; C1 to C3,
   C6.
