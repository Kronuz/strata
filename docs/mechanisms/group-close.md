# A group's close and its mode

`strata::group::close(mode)` (`include/strata/group/group.hh`) ends a replica's life on its loop:
it refuses new proposals, checkpoints until a bundle covers the commit index, keeps consensus's
closed state for a reopen in the same process (`closed_record()`, RFTCLOS1), closes the consensus
row with `Driver::close(id, mode)`, releases its install pins and leaves the loop's table
([replication-group.md](replication-group.md), Close). The mode is journal's `Close`, which
consensus passes unchanged to the Store's close (`close_store`, consensus:ba2ab65):

| Mode | The host's table record | When the close returns |
|---|---|---|
| `Close::now` (the default) | committed by the close, one table commit per close | the group is closed in the table and its log forgotten |
| `Close::deferred` | staged on the host; `Host::commit_closes()` commits every staged record in one table commit | the group is still open in the table, its records in the log |

A deferred close is for a host that closes many groups at once (Xapiand's Stop 3,
Xapiand docs/mechanisms/clean-close.md (c)): each close writes and syncs nothing of its own when the
group is clean, and one `commit_closes()` on the loop that owns the groups commits them all.
journal's `docs/mechanisms/clean-close.md` has the staged window's rules: a reopen withdraws the
staged record, a park skips it, and a delete, a loss or a close made now replaces it.

## The close paths

Every path that closes a consensus row passes the mode its caller names; the forms with no mode
keep `Close::now`.

| Path | Mode passed to `Driver::close` |
|---|---|
| `group::close(mode)`, on the loop | `mode`, or `now` if a close(now) of the group asked (Joined closes) |
| `group::close_blocking(mode)`, from a thread that is not the loop, the chore or the write lease's holder | the same |
| a failed `group::open(teardown)` or `open_blocking(teardown)`: the teardown closes the row before the open throws | `teardown`, or `now` as above |
| `witness::close(mode)` | `mode` |
| a failed `witness::open(teardown)` | `teardown` |

A group's two closes pass `Driver::close` through one place, `close_row`, on the loop.

## Joined closes

Closes of one group take `now` if any of them asks for it before the Store closes, as consensus's
own closes do (consensus `docs/mechanisms/lazy-noop.md`, Close modes): `group::close(Close::now)`
returns with the table record committed whether or not another close of the group is in flight.
The first close holds the checkpoint serializer through its teardown, so a second close waits for
it and returns once it tore down (with the first's error, if its own join failed). A close(now)
upgrades the close in flight in one of two ways, by when it arrives:

| A close(now) arrives while the close in flight | How it upgrades it | Tested by (`joined`) |
|---|---|---|
| checkpoints, before its mode reaches `Driver::close` | it sets `close_now_` before it waits for the serializer; `close_row` reads it and passes `now` | close(now) while the deferred close checkpoints (mutant `flag`) |
| has its `Driver::close` pending in the deferred mode (`row_closing_`, `row_mode_`, the loop's) | on the loop it calls `Driver::close(id, now)` itself, which joins the row's close; consensus sets the Worker's close mode to `now` before its Store closes | close(now) while the deferred close closes its row (mutant `join`) |
| has its Store closed already (consensus's window: the Driver still waits on the group's IO or a watch, or the close returned and has not torn down) | it cannot: the record is staged, and the host commits staged records only all at once (`commit_closes`) | not reachable by a test's order; the same window as consensus's |

A close(now) with no close in flight passes through both steps and changes nothing: the flag is its
own mode, and no row's close is pending.

## A closing group never waits on a peer

A checkpoint whose publication consensus refuses `Busy` (a learner's install flight is Sending, its
bundle below the capture: D5) waits for the flight's release and retries, bounded by
`snapshot_timeout` (60 s by default) per flight. A close never waits for that:

- `close()` sets `closing_` and wakes a publication waiting for a release (`wake_publication`),
  and a release waiter is done once `closing_` is set: a host's or a pinning checkpoint that holds
  the serializer answers `Busy` at once (mutants `wake`, `done`);
- from then on a refused publication rethrows `Busy` instead of waiting (mutant `rethrow`);
- the close's own checkpoints end at a `Busy`: it keeps no closed record, and `Driver::close`
  closes the row with its log after the last bundle, so the Store writes no record and the group
  is released, its records durable in the log (What reaches the Store); the reopen replays them
  (mutant `catch`).

The close then returns at once: `busy` holds a learner's flight Sending forever (its pin fetch never
answered), writes past the flight's bundle, and reads that close(now) returns after 1 ms of virtual
time (the flight would hold it for the world's `snapshot_timeout`, 3.6 s), that the table holds no
record for it, that a checkpoint that was waiting answers `Busy`, and that the reopened leader's
digest equals a replay of the log. Without `rethrow` the close's publication retries `Busy` on the
loop with no wait and never returns; the test's watchdog fails it after 60 s of wall time.

A learner's own install tasks are a different wait: the teardown waits for a stage in flight, which
fetches from its source under the fetch's deadline.

## What reaches the Store

The mode matters only when the close reaches the Store's close. consensus's Worker closes its Store
into the table when the log after the group's checkpoint holds nothing a recovery needs beyond the
closed record (consensus `docs/mechanisms/lazy-noop.md`):

- its checkpoint covers every batch: the record carries no hard state;
- or only hard state follows it (a lazy leader's ballot), or, for a group created and never
  written, its founding record (the options' own, RFTINIT2) and the ballot: the record carries
  the closed hard state, RFTHARD2 (term, vote, commit and the CRC32C of the group's fixed
  configuration, 40 bytes).

Otherwise (a fenced Worker, a refused recovery, a log change after the checkpoint, a founding
override, a group created from a capture and never published) the Store writes no record in any
mode: the group is released and its records stay in the log for the next recovery.

A failed open reaches the Store only when consensus recovered the group and strata's recovery then
failed (the application state, the file set or the index): consensus's refusals (the recover gate,
a configuration that does not match) fence the Worker first.

## What a close writes, in each mode

Measured by `group_close_mode_test modes` on faultfs, which counts every sync and mutation of the
journal host's device and of the group's directory (index and file set), for a lone voter that
leads and can close (its ballot durable):

| The group at the close | Mode | Host syncs | Host mutations | Directory syncs | Directory mutations |
|---|---|---|---|---|---|
| created, never written | now | 2 | 6 | 0 | 0 |
| created, never written | deferred | 0 | 0 | 0 | 0 |
| written and checkpointed | now | 2 | 6 | 0 | 0 |
| written and checkpointed | deferred | 0 | 0 | 0 | 0 |
| written past its checkpoint | now | 12 | 29 | 9 | 15 |
| written past its checkpoint | deferred | 10 | 23 | 9 | 15 |

A clean group's deferred close writes nothing: strata's checkpoint loop finds the bundle already
covering the commit index, and the record waits on the host. A group written past its checkpoint
checkpoints in both modes (the same directory syncs, one of them the index device's flush
after the commit, and one host sync the journal device's flush before it, as every fresh
checkpoint's: see the next section);
the mode changes only the table record.
`commit_closes()` then commits the six staged records in one table commit: 7 host syncs and 31
mutations, one sync per table shard it touches (six here) and one for the table, where six closes
made now sync 12.

The counts are macOS's (faultfs in completion's full flush mode); the test checks the zeros and the
relations (a deferred clean close writes nothing, a close made now adds one table record's syncs,
a dirty close's directory syncs do not depend on the mode, one `commit_closes()` syncs at most one
more than the records it commits), so the rows hold on every platform CI runs.

## Two devices: every checkpoint commit flushes both

The journal's host and the group's directory may sit on two devices. In plain flush mode a sync
stops in the drive's cache, and each drive orders only its own cache, never one against the
other. A checkpoint commits strata at P_b, then the journal records the checkpoint (its log's base
moves to P_b) and, for a close, the close. Unordered, a power cut after either could keep one side
without the other:

| Cut keeps | Cut loses | The reopen's refusal, without the flush | The flush that orders it |
|---|---|---|---|
| strata's commit (P_H = P_b) | the journal's log through P_b | "the journal is older than the index" (P_H > E) | the journal's device, after the files' syncs and before strata's commit |
| the journal's checkpoint, and a close's record (base P_b) | strata's commit | "the index is older than the journal" (P_H below the base) | the index's device, after strata's commit and before the publication |

So every checkpoint that commits a new artifact (`checkpoint()`, the chore's, a close's, the
re-found's close included) runs `sync_and_commit` as: the bundle's files synced,
the journal's device settled when the commit moves strata's head (the D197 section), strata
committed (or committed and pinned), the directory's device settled, then the publication; on two
devices in plain mode each settle is a device flush, and the rule table (next section) gives the
other layouts' calls. A checkpoint that is not fresh (nothing applied past the last
bundle) commits nothing and flushes nothing, so a clean close, made now or deferred, flushes
neither device. What each step flushes, counted by `close-cut` and `checkpoint-cut` on two
faultfs devices in plain mode (each row checked by value, every seed):

| The step | Mode | Journal device flushes | Index device flushes |
|---|---|---|---|
| `checkpoint()` over a write (a new artifact) | | 1 | 1 |
| a clean close (after that checkpoint, or nothing written) | now | 0 | 0 |
| a clean close (after that checkpoint, or nothing written) | deferred | 0 | 0 |
| a close with a write past its checkpoint (a new artifact) | now | 1 | 1 |
| a close with a write past its checkpoint (a new artifact) | deferred | 1 | 1 |

`IO::flush_device` flushes in any mode and the IO does not name its mode, so the host names it
(`loop::durability`, the rule table): a full-mode host that names it pays no flush past its syncs.

What the flushes cost before D199, by `refound_cost 50 checkpoint plain` and `refound_cost 50 release plain`
under a strict hold on the macOS development machine (job 261208-123805-d89abe, strata:90384831,
two runs each, alternated). The before side is strata:941e2e7a with this bench; both sides ran on
one APFS volume (no `host root`), so the numbers are flushes of one drive, not of two. The before
side's first run is cold (12.0, 8.1 and 1.5 ms); the table gives each side's two runs:

| Per group | Before | After | Device flushes | Time in them |
|---|---|---|---|---|
| a checkpoint over a write | 12.05, 5.79 ms | 49.98, 51.90 ms | 0 -> 2.00 | 41.4, 41.4 ms |
| a checkpointing close | 8.06, 4.74 ms | 33.65, 36.25 ms | 0 -> 2.00 | 25.9, 28.1 ms |
| a superseded pin's release that moves strata's head | 1.55, 1.03 ms | 22.57, 22.63 ms | 0 -> 1.00 | 20.5, 20.6 ms |

File syncs are unchanged (25.10, 21.12 and 4.00 per group). The flushes are the whole difference:
about 9x per checkpoint, 7x per checkpointing close and 22x per head-moving release on this drive
against the warm before run. Cutting them (one barrier where a flush is not needed, batched head
moves) is D199's: the rule table and its cost, next.
A release that keeps the head (strata at the checkpoint) flushes nothing. A learner's install pays
one index-device flush after its stage, beside a transfer of the whole image; it is not timed here.

## The rule table: what each site issues, by device count and mode (D199)

The flushes above order a record on one drive ahead of a change on another. Each site needs only
what its layout lacks (D199):

- two devices in plain mode: a device flush of the record's device (`IO::flush_device`), since
  each drive orders only its own cache;
- one device in plain mode: an ordering point on it (`IO::order_files_and_directory({})`,
  `F_BARRIERFSYNC` on macOS), since the drive orders everything before the point ahead of
  everything after it;
- full mode, one device or two: nothing, since every sync before the site was a full flush
  (`F_FULLFSYNC` on macOS) and the record is durable already.

The host names the layout: `strata::group::loop::durability`, `{one_device, full}`, read at each
site. `one_device` says the journal host's directory and every group's directory on the loop share
one device; `full` says both IOs sync in `FlushMode::full`. strata cannot learn either through
`IO` (it does not name its mode, and an `st_dev` match does not hold under faultfs's two-disk
model, whose devices all report 1), so the default is the costliest and the safe one, two
devices in plain mode: every site flushes as before D199. A host that names `one_device` for two
drives, or `full` for a plain IO, gives up the guarantee: a cut can refuse the reopen. Off macOS a
plain sync flushes already (fsync and fdatasync on Linux), so only macOS plain mode pays.

The barrier orders only where the platform promises it. On macOS plain (`F_BARRIERFSYNC`) the order
holds on an internal Apple SSD and is undocumented on external drives, Fusion and AppleRAID sets,
disk images and VMs (completion `docs/mechanisms/barriers.md`); plain mode's own turns (D198)
already rely on the same barrier. "One device" means one drive: two APFS volumes in one container
have different `st_dev` and count as one device, since a barrier is a command to the drive. FreeBSD
UFS issues no cache flush and gives no guarantee in either layout (as before D199). A host that
cannot be sure of its drive names two devices, the default.

The crash model cannot tell the barrier from no call on one device: with `settle` issuing nothing
there, 2,016 cut cases still pass (probe 261209-013744-7d88c7), because the D198 ordered turns,
strata's leading ordering points and the publication's ordering point already order one drive. The
barrier is insurance on real hardware, one per head move and not per turn. `rule-table` proves it
is issued, by value in every cell (A3).

Every site of the two tables below (the commits that move strata's head, and every removal and
rename) and of the install table above, with its restart twin. "J" is the journal host's IO
(`loop.host().io()`), "I" the group's directory. Each group-issued call goes through one function,
`settle(io)`, so a cell's value is the layout's, never the site's:

| Site | File | Orders | Plain, two devices | Plain, one device | Full, two devices | Full, one device | Restart twin |
|---|---|---|---|---|---|---|---|
| a checkpoint's commit, before it (`sync_and_commit` -> `commit_at`; the chore's, a close's, the re-found's close; `make_pin`'s two commits under one call) | group.hh | the journal's log through P_b ahead of strata's head at P_b | flush J | barrier J | none | none | a checkpoint after a kill commits again through the same `commit_at` |
| a checkpoint's commit, after it, before the publication | group.hh | strata's commit ahead of the record that moves the journal's base | flush I | barrier I | none | none | as above |
| an install's activation (`adopt` -> `resume` -> `basic_index::install`) | group.hh, install.hh | the journal's log through the image's boundary ahead of P_H there | flush J | barrier J | none | none | `resume` at the next open repeats it through `adopt`'s `commit_at` |
| a learner's complete stage, before the answer `validated` | group.hh | the stage ahead of the journal's base at the image | flush I | barrier I | none | none | a restage after a kill re-answers through the same call |
| a flight's pin, `pin_for` -> `make_pinned` | group.hh | nothing: strata at the bundle, the head kept | none | none | none | none | none |
| a pin's release: `release_superseded` (stale pins at recover, superseded pins at a publication, a refusal, an activation, a flight's end) and `release_pins_held` at a close | group.hh | nothing: a release runs only with strata at its durable head (`head_moves()` false), so it records the same head; one that would move it waits | none | none | none | none | a release that waits runs inside the next checkpoint's chore item right after its commit (`release_pins`), at that commit's head; at a close, a pin left stays in strata's manifest and the next open's `held_pins` queues it as stale |
| recovery's first removal of a set name the restored bundle omits (removals row 3) | group.hh, file_set.hh | the restored bundle, which a kill may have left in the journal drive's cache only, ahead of the removal | flush J | barrier J | none: the journal's open ordered the killed process's last turn (turn_log.h, L7), a full flush in full mode | none | it is its own twin: every open runs it |
| the re-found target's open, the marker's unlink after a found it recovered (removals row 12) | group.hh | the found, which a kill may have left in the journal drive's cache only, ahead of the unlink | flush J | barrier J | none: as row 3 | none | the open after a kill: the same call |
| `unlink_retired` (removals rows 1-2) | group.hh, file_set.hh | the bundles published before the journal's last `settle` | (relies on the first row: unlinks only through the last bundle published before it) | as two devices | as two devices: a publication is a turn's write and data sync, durable on return | as two devices | none: a new process holds no retired file |
| the re-found's marker, `write_marker`, and its twin `refound_finish` (removals rows 11 and 24) | refound_marker.hh, refound.hh | the marker ahead of the old group's deletion; and the re-found's answer is a promise (refound.md D3) | flush I | flush I | flush I | flush I | `refound_finish` (the column's call) |
| every ordering point of the removals table and the install table (rows 5-10, 13-19) | group/, core/ | as their rows | `order_files_and_directory` | the same | the same (the IO makes it a full flush) | the same | as their rows |
| the catalog's `commit` hook on a group's index | catalog_transitions.hh | outside the group (the host's hook) | not issued | not issued | not issued | not issued | the host's |

So two devices in plain mode keep one journal-device flush per head move and one index-device
flush per base move (D197 unchanged there); one device pays one barrier for each instead; full mode
pays nothing past its syncs. A pin's release never moves the head: before D199 a release made after
applies past the checkpoint committed strata at its applied position and paid a journal flush of
its own (review F1, the D197 table's two `release_superseded` rows); now it waits for the
checkpoint that already pays for the head's move. The re-found's marker keeps its index-device
flush in every layout: it is the re-found's commit point, rare, and its answer is a promise to the
host that a cut must not take back (refound.md D3); its close's checkpoints follow the first two
rows like every checkpoint's.


### What D199 costs, per layout

`refound_cost 50` per mode under an exclusive hold on the macOS development machine (job
261209-012925-a48a39, two runs each, alternated). Before is strata:98620271 (D196/D197, every site a
device flush); after is strata:1ec987cd with the layout the bench names. All runs share one APFS
volume, so "two devices" is the two-device rule paid on one drive: its flushes drain one cache.

| Per group, plain mode | Before | After, one device | After, two devices |
|---|---|---|---|
| a checkpoint over a write | 51.9, 48.9 ms | 6.4, 6.8 ms | 21.8, 18.9 ms |
| a checkpointing close | 33.4, 38.2 ms | 6.0, 5.6 ms | 16.4, 17.3 ms |
| a superseded pin's release | 21.9, 22.0 ms | 0.001, 0.001 ms | 0.001, 0.001 ms |
| the next checkpoint after that release | 25.0, 25.1 ms | 4.8, 5.7 ms | 16.3, 18.9 ms |

One device drops every device flush (2 per checkpoint, 1 per release before) for barriers of about
0.35 ms each: about 7.5x per checkpoint and 6x per checkpointing close. Two devices keep two
flushes per checkpoint but skip the rest: about 2.5x and 2x. A release now costs nothing; the head
moves at the next checkpoint, which costs less than before in every layout. Full mode is unchanged
by design (276.0, 275.0 ms per checkpoint before; 277.5, 268.8 ms after, one device): its file
syncs are themselves device flushes (17 per checkpoint), and D199 adds none past them.

## Two devices: strata's head never passes the journal's flushed log (D197)

A checkpoint is one of several strata commits. Every commit records strata's applied position as
the durable head P_H (`basic_index::commit`, `target_scalars`), so a commit made while the group
has applied past its last checkpoint moves P_H past the journal's last device flush. A plain
two-disk cut that keeps the index drive's cache and loses the journal's then leaves P_H > E:
"the journal is older than the index". The rule: before a commit that moves P_H (the head it
records is past `manifest().applied_index`), the journal's device is flushed; a commit that keeps
the head flushes nothing.

The index's flush orders its bytes before a journal record that relies on them. Two records move
the journal's base: a checkpoint's publication, after the checkpoint's commit, and an install,
after the learner answers validated, which consensus takes as the stage being the image. So the
index's device is flushed after a checkpoint's commit and after a complete stage, before the
answer; a later commit that a cut loses leaves P_H at an earlier head, which the base never passed.
"Flushed" here is the two-device plain cell; each site's call in every layout is the rule
table's (D199, above), through `settle(io)` (group.hh:1326).

Every site that commits strata a group's index sees. "Moves P_H" says when the head the commit
records can pass the durable one; the group's head-moving sites commit through
`commit_at(head, commit)` (group.hh:1320), which settles the journal's device when `head` is past
`manifest().applied_index`; a release commits only when it keeps the head (`head_moves()` false):

| Site | File:line | Moves P_H | Journal call before | Index call after |
|---|---|---|---|---|
| a checkpoint's commit, `sync_and_commit` | group.hh:1291, 1294 | a fresh checkpoint: yes | `commit_at` | yes, 1309 |
| a pinning checkpoint: `make_pin` in `sync_and_commit` (two commits, `basic_index::checkpoint`) | group.hh:1294, install.hh:372 | as the checkpoint | `commit_at` | yes, 1309 |
| `make_pin`'s release after a failed listing | install.hh:378 | no: the head its checkpoint just recorded | not needed | not needed |
| a flight's pin of the latest bundle, `pin_for` -> `make_pinned` | group.hh:1563 | no: it runs only with strata at the bundle (`applied() == recovered_.position`) | `commit_at` (issues nothing) | not needed |
| `release_pins`: the stale pins of an earlier process | group.hh:1685 | no (D199): queued at `recover` (1435), it can run after replay applied past P_H; then it waits, and the next checkpoint runs it right after its commit (1216), at that head | not needed | not needed |
| `release_pins`: a superseded pin | group.hh:1685 | no (D199): queued at a publication (1282), a refused one (1274), an activation (1840) and a flight's release, each of which can run after applies past the checkpoint (review F1: applied 33, head 32, job 261208-091011-a26efc); then it waits for the next checkpoint, as above (`release-cut`, mutant `release-moves-head`) | not needed | not needed |
| `release_pins_held`: a close's, made now or deferred | group.hh:1764 | no (D199): when the close's checkpoints stopped short of the commit index (a refused or failed publication), the pin stays in strata's manifest and the next open releases it as stale; `held-cut` reaches it: a voter holding the installed bundle's pin closes after uploads applied past strata's head, its checkpoint too large for its replacement pool (mutant `held-moves-head`) | not needed | not needed |
| a learner's stage, `stage_image` -> `stage`, then the answer `validated` | group.hh:1793, 1813, 1827 | no strata commit; consensus records the image's boundary as the journal's base on the answer | not needed | yes, 1813, before the answer |
| an install's activation: `adopt` -> `resume` -> `activate` -> `basic_index::install` | group.hh:1445, install.hh:679 | yes: to the image's boundary, which consensus holds before it activates | `commit_at` | not needed: the settled complete stage is an accepted base (`binding`) until the stage's removal, which the activation orders behind the install (below) |
| an index open's rollover after a fallback (`commit_files`) | index_open.hh:380 | no: the same state again | not needed | not needed |
| the catalog's `commit` hook on a group's index (merge output, shutdown, bound close, replace) | catalog_transitions.hh:437, 510, 530, 637 | yes: a bare commit while the group has applied past its checkpoint (group-catalog.md) | **no**: the hook is the host's (catalog.hh `commit`, default `index.commit()`), outside the group | not needed |

At strata:a6e6973b the checkpoint's two rows flushed the journal unconditionally and the release,
install and catalog rows not at all (this table's first form, strata:102e319a). The stage's row
came from `release-cut`'s install case: with the stage in the index drive's cache, a cut that
loses it reopened the learner at P_H = 0 under the journal's base 7 (job 261208-104112-c02956).

### The install path on the index's device

An install's steps after `validated` all run on the index's directory, one device, so what orders
them is an ordering point (`IO::order_files_and_directory`), not a device flush: a cut keeps every
epoch before some point whole and nothing after it. In plain mode a `sync_directory` orders nothing
(faultfs: "a plain directory sync changes nothing"), so each step that removes a fallback or makes
a later state visible has the state it relies on ordered ahead of it. Every such step, from the
stage to the end of the activation:

| Step | File:line | Moves or makes visible | Must be on the device first | The call that puts it there |
|---|---|---|---|---|
| a stage's start drops an earlier stage's marker | install.hh:499 | no complete stage | nothing: a marker found there never names the journal's base (`resume` activated or swept it at open; consensus starts no install before the last one's activation) | not needed |
| a stage's marker, `ip.tmp` -> `ip` | install.hh:599 | a complete stage | its staged bytes, once consensus can take it as the base | the index flush before `validated` (next row); a marker a cut keeps without its bytes waits above the restored bundle, and the restage refetches by CRC32C |
| the answer `validated` | group.hh:1813, 1827 | the journal's base at the image (consensus's record) | the complete stage | `settle(files_.io())`, 1813 |
| the set's files, `ia.*` renamed into place (first, ahead of strata's install: [install-activation.md](install-activation.md)) | install.hh:673 | the set at the pin's bytes; the old index reads the same bytes in each file, which the pin's extend byte for byte | nothing of its own: a repeat renames what is left | not needed: strata's commit (next row) orders them ahead of its manifest |
| the activation's strata commit, `adopt` -> `resume` -> `activate` -> `basic_index::install` | group.hh:1445, install.hh:679 | P_H at the image's boundary | the journal's log through it, and the renames (no cut keeps the new manifest without them) | `commit_at`, 1445; strata's commit ordering point |
| the staged manifest's removal | install.hh:692 | the stage stops being strata's fallback | strata's install (its rollover's manifest, its segment copies) | an ordering point, 691 |
| the staged segments' removal | install.hh:694 | a stage without its strata files | the staged manifest's removal, so a repeat finds the whole staged checkpoint or strata holding it | an ordering point, 693 |
| the damage marker's removal, `clear_damaged` | install.hh:697 | the replica sound | the renames and strata's install | not needed: the stage's marker goes only after it (next row), and a repeat clears it again |
| `sweep`'s marker removal at the activation's end | install.hh:640 | the install done: the stage no longer the fallback | the renames, strata's install, `clear_damaged` | `sweep`'s ordering point, 639 |
| `sweep` after a stage strata or the CRC32C refuses: `mark_damaged`, then the marker's removal | install.hh:664, 684, 640 | the stage gone, the replica damaged | the damage marker (`rd`) | `sweep`'s ordering point, 639 |
| `sweep`'s other names after the marker | install.hh:647 | nothing: names no marker vouches for | nothing | not needed |
| `release_quarantine` after the activation | group.hh:1453 | a damaged index's set-aside bytes gone | the reinstall | `sweep`'s ordering point: it follows the marker's removal |
| a stale or refused stage's `sweep` (`resume` at or below the restored bundle; a stage `check_stage` refused) | install.hh:711, group.hh:1818 | the stage gone | nothing: consensus never took it as the base | not needed (`sweep` orders it all the same) |

At strata:dd61f3d2 the staged manifest's removal, the segments' and `sweep`'s marker removal had
no ordering in plain mode: `release-cut 256`'s install case at the coin's end failed 28 of 2304
cases, the learner reopening at P_H = 0 under the journal's base 7 or with the bundle past P_H
(job 261208-115749-697ae3; the same 28 with journal-running-cut, completion's barrier and
faultlab's F_BARRIERFSYNC model, job 261208-115751-e78134). `install_test plain` cuts the
activation at each of its operations and after its end, the cache kept by the coin, and a
damaged stage's activation after its end; each ordering point has a mutant it kills
(`install-unordered`, `holder-unordered-plain`, `sweep-unordered`; `refound_mutants.py
activation-unordered` on `release-cut`). An ordering point is a barrier, not a device flush
(`F_BARRIERFSYNC` on macOS plain), and runs once per activation.

`refound_test release-cut` reaches three rows where a release could move the head, then cuts power
at each end (each drive losing its cache in turn, and the coin), on one disk and two: a superseded
pin's release (the voter's chore held while a write commits, so the write applies before the
release), the stale pin's release after a kill and replay, and a learner's install. Such a release
waits and moves nothing (the head unmoved, no flush, checked by value); the next checkpoint runs it
at its own head. `running-cut` cuts a running group after a checkpoint raced
by a write, on one disk and two.

## Every removal and rename, and the record it relies on

A removal, a truncation or a rename destroys what an earlier state names. It is safe only once the
record that stops naming it (a bundle in the journal, strata's manifest edit, a damage marker, a
re-found marker) is on the device ahead of it: a cut that keeps the change and loses the record
reopens over a state that names what is gone (damaged), or that lacks what vouches for the change
(refused). On one device that takes an ordering point between the record and the change; across
the journal's and the index's devices it takes a device flush of the record's device. On one disk
the journal and the index share the device, so the same call orders both.

Every operation that removes, renames or truncates has a restart twin: the same call run again by
a later process over what a killed one left (recovery, a reopen, `refound_finish`, an
activation's repeat), or a retry after a failed ordering point. A twin may find the change already
made; it must then place the ordering point its first run places after that change, since the
killed process may have died before placing it. The "Restart" column names, for each row, what the
twin does.

Every site in `include/strata/group/` and `include/strata/core/`, by the operation that reaches it
(retire, recovery, quarantine, reclaim, close, checkpoint, release, install, re-found). "Plain"
names the call that puts the record on the device first in plain mode (a device flush on two devices, an ordering point on one: the rule table); "Full"
the same in full mode, where each sync is durable on return and a site issues nothing past it. F1 to F4 are round 5's correctness
findings, C1 and C5 the whole-mechanism review's (Detent `.campaign/detent/reviews/`):

| # | Operation: site | File:line | Removes or renames | Relies on | Plain: two devices flush, one device barrier | Full | Restart | Cut test | State |
|---|---|---|---|---|---|---|---|---|---|
| 1 | checkpoint and close: `unlink_retired` after the publication | group.hh:1281 -> file_set.hh:106 | set files retired at or below the bundle | a bundle at or past the retire, in the journal: a cut must restore none that names the file | `unlink_through` (group.hh:1785-1786) unlinks only through the last bundle published before a journal settle (`settle_journal`, group.hh:1337, which every `commit_at` that moves the head runs): a flush of the journal's device on two devices, a barrier on one; a retired file waits one checkpoint longer. Without the settle none: the publication's turn is pushed, not flushed (journal turn_driver.h:60) | none: a publication is a turn's write and data sync, durable on return (journal `TurnBarrier`), so `settle_journal` issues nothing in either layout and `unlink_through` gates the same | a new process holds no retired file: its recovery removes what the restored bundle omits (row 3) | `retire-cut`, `mid-cut` | F1 fixed; mutant `retire-unflushed` |
| 2 | release: `release_superseded`'s `unlink_retired` | group.hh:1678 -> file_set.hh:106 | set files a released pin held | as row 1 | as row 1 | as row 1 | as row 1 | `retire-cut` | F1 fixed, as row 1 |
| 3 | recovery and activation: `files_.recover`'s removals | group.hh:1460 -> file_set.hh:141 | set names the restored bundle omits | the restored bundle in the journal; after a kill it may be in the journal drive's cache only | `recover`'s `before_first_removal` (file_set.hh:140) is `settle_journal` (group.hh:1460): the journal's device settled once, before the first removal, only when one is due: a flush on two devices, a barrier on one | none: the journal's open ordered the killed process's last turn (turn_log.h, L7), a full flush in full mode | itself: every open runs it, so a repeat after a kill settles before its first removal | `kill-cut` (the kill before the retiring checkpoint: the second bundle cached, `up-900` retired) | F2 fixed; mutant `recover-unflushed` |
| 4 | recovery: `files_.recover`'s truncation | file_set.hh:132 | a set file's bytes past the bundle's length | nothing: a name's length only grows from bundle to bundle (apply writes positionally; no name is reused) | not needed | not needed (the file's sync, file_set.hh:133) | a repeat truncates again | `kill-cut` | holds |
| 5 | open: `open_index`'s damage marker, `rd.tmp` -> `rd` | group.hh:227 -> repair.hh:79 | the marker made visible | its reason's bytes (repair.hh:75) | an ordering point over the reason's file before the rename (repair.hh:77), as `write_marker`'s (refound_marker.hh:152-153) | the same point, then the directory sync (repair.hh:82) | an `rd.tmp` a kill left is rewritten from the start (repair.hh:71); a marker already there stays (repair.hh:67) with the bytes its rename was ordered behind | `quarantine-cut` (the reopen's reason is the marker's, by value) | F3 fixed; mutant `damage-reason-unordered` |
| 6 | quarantine: `quarantine_strata`'s set-aside renames and removals | group.hh:228 -> repair.hh:103, 105 | strata's names, to `iq.*` | the damage marker's rename: without it the reopen finds no index and no marker, and the gate refuses ("the index is older than the journal") | an ordering point after the rename (repair.hh:81), ahead of the caller's next change (one directory in both layouts) | the same point, and the directory sync (repair.hh:82) | `mark_damaged` over a marker already there places the same point and sync (repair.hh:81-82): a kill between the rename and the point leaves the rename unordered, and the reopen's quarantine would share its epoch | `quarantine-cut`; `quarantine-kill-cut` (the damaged open killed at each index mutation, the reopen, then a cut) | F3 and C1 fixed; mutants `damage-rename-unordered`, `damage-marked-unordered` |
| 7 | recovery, damage found: `mark_damaged` on the set's damage, then `adopt_damaged` | group.hh:1462 -> repair.hh:79 | the marker made visible | its reason's bytes, as row 5; nothing after it removes | as row 5 (repair.hh:77, 81) | as row 5 | as rows 5-6 | `kill-cut` (a damaged recovery) | F3 fixed (the same `mark_damaged`) |
| 8 | any damage at run time: `become_damaged` | group.hh:1920 -> repair.hh:79 | the marker made visible | as row 7 | as row 5 | as row 5 | as rows 5-6 | none: a lost marker re-finds the damage at the next open | F3 fixed (the same `mark_damaged`) |
| 9 | install: `sweep`'s damage paths, `mark_damaged` then `sweep` | install.hh:664, 684 -> repair.hh:79 | the marker made visible | as row 5; `sweep`'s ordering point (install.hh:639) orders the rename ahead of its removals | as row 5 | as row 5 | as rows 5-6; `sweep` places its point whenever the stage's marker is there | `install_test plain` (damaged stage) | F3 fixed (the same `mark_damaged`) |
| 10 | install: `clear_damaged`, `release_quarantine` | install.hh:697 -> repair.hh:88; group.hh:1453 -> repair.hh:117 | the damage marker; `iq.*` | the renames and strata's install (the install table above) | install.hh:691; `sweep`'s point, install.hh:639 | the same points; their directory syncs (repair.hh:89, 118) | `clear_damaged` finding no marker (repair.hh:87) and `release_quarantine` finding no name (repair.hh:118) skip their syncs: what a killed activation removed was ordered behind its install (install.hh:691), and no record names an `iq.*` name | `install_test plain` | holds |
| 11 | re-found: the marker's rename | refound_marker.hh:155 | `rf.tmp` -> `rf` | its bytes | refound_marker.hh:153 | the same point; the sync and flush at refound_marker.hh:156-157 | a restart reads a whole marker (its bytes ordered first) and makes it durable (row 24) | `marker-cut`, `crash` | holds |
| 12 | re-found: the marker's removal at the target's open | group.hh:340 -> refound_marker.hh:163 | `rf` | the found, durable in the journal | a found that returned (`create_from_capture`, group.hh:309) is durable on return, journal `Store::found` flushing the device in every mode (journal 804b671, L7); one the open recovers after a kill may be cached, so `settle_journal()` (group.hh:339) settles the journal's device first: a flush on two devices, a barrier on one | none: the found is durable on return, and the open's recovery is row 3's (turn_log.h, L7) | the open after a kill finds the found recovered, not returned (`founded` false), and settles (group.hh:339) | `crash` (both modes, one disk and two, kill and power) | holds; mutants `unlink-unbarriered` (`crash plain kill`), `found-unflushed` (`crash plain after`) |
| 13 | install: the stage's start, and its staged bytes trimmed or started over | install.hh:494, 497, 503; 510, 568, 579 (truncations) | an earlier stage's `ip`, `ip.tmp`, `is.*` and `ia.*`; a staged file's bytes past its pinned length (510), or all of one that fails its CRC32C (568, 579) | nothing: no record names a staging name, and no stage's marker names these bytes before they are rewritten and synced (install.hh:584-594) | not needed | not needed | a restage repeats them | `install_test crash` | holds |
| 14 | install: the stage's marker, the activation's removals and renames, `sweep` | install.hh:599, 640, 647, 673, 692, 694 | the install table's rows | the install table's rows | the install table's rows | the same points; the syncs at install.hh:600, 641, 695 | `resume` repeats the activation (install.hh:708) from the renames: a rename already made is skipped, so the stage's remaining `ia.*` move and strata installs; a strata install already held places its point again (install.hh:691); a staged manifest already removed skips 691 and 693, and `sweep`'s point (install.hh:639) orders that removal ahead of the marker's and the segments'; with the marker gone, `resume`'s `sweep` (install.hh:711) removes only names no marker vouches for | `install_test plain`, `release-cut` | holds |
| 15 | every strata commit: the manifest log's rollover, `.tmp` -> `log-<g>` | index_commit.hh:275 | the new log made visible | the new log's bytes and the commit's files | index_commit.hh:273 | the same point; the directory sync, index_commit.hh:277 | an open after a kill takes the new log as its inherited head, owed until retention's gate (row 19) | `mid-cut` | holds |
| 16 | checkpoint, close, release: `commit`'s reclaim after its edit | index_commit.hh:28 -> index_storage.hh:162, 172 (truncation, removal) | files the edit dropped: segments, a pin's files, earlier logs | the edit (`append_edit`'s plain sync, index_commit.hh:323) or the rollover's rename (index_commit.hh:275) | `order_reclaim` (index_storage.hh:148 -> 138), an ordering point before a round's first truncation or removal, unless a point since the dropping head (the next edit's or rollover's leading one, index_commit.hh:308, 273) ordered it: `retain` clears `reclaim_ordered_` (index_checkpoint.hh:141), every point sets it ("Reclaim's ordering point" below) | the same point | row 19 | `mid-cut`, `release-cut` | F4 fixed; mutant `reclaim-unordered` |
| 17 | reclaim posted to the delete executor | index_storage.hh:149 -> 117 -> 41, 53 (`run_delete`) | as row 16 | as row 16 | row 16's point, before the post (index_storage.hh:148) | the same point | row 19; a requeued posted delete was ordered before its post | none in the group's tests (their index runs no executor); strata core's `reclaim_bg_test` | F4 fixed (the same point) |
| 18 | merge publication's reclaim; `reclaim()`; `drain()` | index_merge.hh:295; index_storage.hh:13, 264 | files the last commit's head dropped | as row 16: the last edit | row 16's point (`reclaim_files`) | the same point | row 19 | none in the group's cut tests (row 16's point) | F4 fixed (the same point) |
| 19 | open: the opened head's retention after a kill, run by the open when a file on record is one the head does not name | index_open.hh:407 (`recover`) -> index_checkpoint.hh:143, then row 18 | files the opened head drops | the opened head, which after a kill may be in the index drive's cache only | retention's gate, `sync_inherited` (index_storage.hh:220): an ordering point over the inherited log and the directory, which `order_reclaim` takes as the head's (index_storage.hh:134); a later directory sync still makes the head durable (`sync_dir`, index_storage.hh:205). Before it, `sync_files_and_directory`, which in plain mode orders nothing | the same point | it is rows 15-18's twin | `kill-cut` (the kill's reopen, before any commit) | F4 fixed; mutant `inherited-unordered` |
| 20 | open: an earlier rollover's `.tmp` log | index_open.hh:398 | `log-<g>.tmp` | nothing: no head names a `.tmp` | not needed | not needed | a repeat removes what is left | `mid-cut` | holds |
| 21 | open: `clear_uncreated` | index_open.hh:300 | strata names in a directory with no created index | nothing: no manifest names them | not needed | not needed | a repeat removes what is left | none | holds |
| 22 | failure clean-up and temporaries: a partial segment, log or merge output; a failed manifest append's undo; a marker's temporary started over | index_flush.hh:52, 193, 296; index_merge.hh:229; manifest_log.hh:1311; refound_marker.hh:147; repair.hh:71 | a file no edit named; the bytes past the log's last committed record; `rf.tmp`, `rd.tmp` | nothing: no head names them, no commit returned for the undone bytes, and a temporary is renamed only after its bytes are ordered | not needed | not needed | a repeat cleans or rewrites again | none | holds |
| 23 | spills and scratch files | index.hh:245, 276, 2377, 2402, 2441; section_io.hh:157 | a file no edit named | nothing | not needed | not needed | none: a new process names none | none | holds |
| 24 | re-found: the old group's deletion, `leave_old` -> journal `Driver::leave` | refound.hh:96 (`refound`), 115 (`refound_finish`) -> 67 | the old group: its table row and its log | the marker, durable on the index's device: the target's open founds from it (rule 3), and with no marker and no old group no group opens over the index | the marker's directory sync and the index's device flush: refound_marker.hh:156-157 in `refound`, refound.hh:113-114 in `refound_finish` | the same calls | `refound_finish` is the twin: it reads a marker a killed re-found may have left in the index drive's cache and makes it durable before it leaves the old group | `crash` (the re-found); `refound-kill-cut` (each kill that leaves the marker unfinished, each journal mutation of the restart, plain and full, one disk and two) | C5 fixed; mutants `marker-unsynced`, `finish-unflushed` |

The class: rows 1-3 and 16-19 remove what a record that may still be in a drive's cache names, rows
5-6 rename ahead of the record that vouches for them, and row 24 deletes the old group ahead of
the marker that replaces it; each has its ordering point or flush. On the restart axis, rows 6
and 24's twins skipped their first run's point (C1, C5) and now place it; every other twin places
its first run's point again, or orders what is left through a later point (rows 10 and 14,
`sweep`'s). Rows 4, 13, 15, 20-23 rely on no record or are ordered already.

What the points cost: row 3, one journal settle (a flush on two devices, a barrier on one, none in
full mode) per open or activation that removes a set
name (none when the directory already matches the bundle); rows 5-9, two ordering points on a
damage path, and one point and one directory sync more when the replica was already marked (a
reopen after a killed damaged open, or a second damage before the reinstall); rows 16-19, one
ordering point per reclaim round whose queue holds a file dropped by a head no point has ordered
yet, so a commit that drops a file and reclaims it pays one, and a drain after the next commit
pays none (macOS plain: a barrier; Linux: a directory fsync; full mode on macOS: `F_FULLFSYNC`);
row 24's restart, one directory sync and one index device flush per start that finds a re-found
marker. strata-flush-cost (D199) measures them with the flushes above.

### Reclaim's ordering point (rows 16-19)

An ordering point on the index's directory orders every head written before it. Reclaim needs, for
each file it truncates or removes, one point after the head that dropped the file; the next edit's
own leading point (`append_edit`'s, over its new files) or a rollover's (before its rename) is one.
Two flags in `basic_index` track it: `head_ordered_`, a point since strata's head last changed, and
`reclaim_ordered_`, every queued file's dropping head ordered. `head_ordered_` implies
`reclaim_ordered_`.

| Event | `head_ordered_` | `reclaim_ordered_` | Point it places |
|---|---|---|---|
| construction, open (the inherited head, owed) | false | true: the queue is empty | none |
| an ordering point: `append_edit`'s leading point, `roll_over`'s before its rename, `order_reclaim`'s, retention's gate (`sync_inherited`) | true | true | itself |
| the head changes: `append_edit`'s edit, `roll_over`'s rename | false | unchanged | none |
| `retain` queues files the head dropped | unchanged | false unless `head_ordered_` | none |
| `retain` queues a file the open's inherited head dropped, that head owed | as the gate | as the gate | the gate, unless `head_ordered_` |
| a merge output queued (no head named it); a posted delete requeued (ordered before its post) | unchanged | unchanged | none |
| a reclaim round (queue and bytes), `reclaim_ordered_` | unchanged | unchanged | none |
| a reclaim round, not `reclaim_ordered_`, the inherited head owed | true | true | the gate |
| a reclaim round, not `reclaim_ordered_` | true | true | `order_reclaim`'s; failed: both unchanged, the round stops |
| `sync_dir` (a directory sync; plain mode orders nothing) | unchanged | unchanged | none |

The cut tests, plain unless named, one disk and two, at four ends unless named (each drive losing its cache in turn, the coin,
and the index's drive keeping its names and ordering points but none of its unflushed bytes):

- `retire-cut` cuts after the second checkpoint (the retired file kept) and after the third (unlinked);
- `mid-cut` cuts at each index mutation of a checkpoint that drops a segment and unlinks a retired
  set file, and after its end;
- `kill-cut` kills before that checkpoint and at each of its mutations, reopens on what the caches
  hold (the open runs strata's retention; `reclaim()` after it finds nothing left), then cuts;
- `quarantine-cut` cuts after an open that found a damaged index, marked it and set it aside; the
  reopen holds the marker's reason, by value.
- `quarantine-kill-cut` kills an open that finds a damaged index at each of its index mutations,
  reopens, then cuts (row 6's restart);
- `refound-kill-cut` kills a lone voter's re-found at each index mutation and, for each kill that
  leaves the marker with the re-found unfinished, cuts the restart (`refound_finish`, the target's
  open) at each journal mutation, plain and full, at two ends (the index's drive losing its cache
  while the journal's keeps it, and the coin; row 24's restart);
- `held-cut` cuts after a close whose pin release would move strata's head and so waits, at the first
  three ends (the D197 table's `release_pins_held` row); the next open releases the pin as stale.

Every reopen in `refound_test` fails on damage it did not expect (`opened`), and each cut case,
settled, checks that what both devices flushed survives and that its records equal a replay of
what it applied (`replayed`).

## A created, never-written group

A group created in this process and closed before its first write closes over its founding record:
the table record holds the ballot's hard state under RFTHARD2, and the log forgets the founding
record and the ballot. What each open finds afterwards:

| After the close | Same configuration | Another configuration (identity or cluster) |
|---|---|---|
| same process, with `closed_record()` | resumes the closed term, no election, nothing applied | not reached |
| new process | recovers the founding membership from the options and hard state T from the record, elects T+1 lazily | refused: `stored fixed configuration does not match` |
| kill -9 after a close made now | the same as a new process | the same |
| kill -9 after a deferred close, before `commit_closes()` | the table holds the group open and the log its founding record and ballot T: the same state, elected T+1 | refused by the founding record, with the same error |

## Tests

`test/group/group_close_mode_test.cc`:

- `modes`: each mode through `close()` and `close_blocking()` (with no mode, `now`, `deferred`) for
  the three groups above, the Store's record read from the host's table and the syncs and
  mutations as values; one `commit_closes()` for every staged record; a failed open's teardown in
  each mode (the reopen's state does not decode after consensus recovered the group); a witness's
  close in each mode, and a witness's refused open, whose fenced Worker writes no record.
- `created`: the table above, each row by value, for a close made now and a deferred close, with
  and without a kill -9 after it returned.
- `joined`: a close(now) racing a deferred close of a group written past its checkpoint, in the
  first two rows of the Joined closes table (the first close's capture held; the second started
  from `close_row_hook` as the first passes its mode). Both return, the table holds the record
  committed, and again after a kill -9 with no `commit_closes()`; the reopen serves the write.
- `busy` (on `world.hh`): A closing group never waits on a peer, for the close's own checkpoint
  and for a host checkpoint already waiting on the flight, two seeds each.

`modes` runs `joined` and `busy` too.
