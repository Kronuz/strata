# Re-found: a lone voter's group founded again as a new group

A solo node's groups are lone voters of its own cluster. When the node joins another cluster,
each group is founded again at its last checkpoint as a new group: new group id (or the same),
new cluster, configuration and journal identities, its hard term 2^32 above the base's term. No
index or set bytes move, and no copy of the old group can vote in the new one. The design and
its rationale are `docs/design/refound.md` (D188); this note is how the code does it.

## The calls

`include/strata/group/refound.hh`:

- `refound(old, target)`, on the old group's loop: R (the refusals, below), then the old group's
  close (whose checkpoints flush the journal's device before each strata commit and the index's
  after it, as every close's do: [group-close.md](group-close.md)), the close-at-bundle check, the marker, and Left (`Driver::leave` of the old id while the host holds
  the marker's incarnation). Answers the base (P_b, T_b).
- `refound_pending(directory)`: at start, the marker's target id, if any.
- `refound_finish(directory, loop)`: Left again, for a restart that found the marker; nothing
  when the host no longer holds the old incarnation, so a repeat, or a group a later re-found
  founded at the freed id, stays.

`include/strata/group/refound_marker.hh` holds the marker `rf` (magic `STRF`, version 1, the old
id and host-table incarnation, the target's id and identities, the close checkpoint's bundle,
CRC32C) and its write: `rf.tmp` written and made an ordering point (`order_files_and_directory`)
so its rename never reaches the disk without its bytes, renamed, the directory synced, the
index's device flushed.

The target's open (`group::open`, `include/strata/group/group.hh`) reads the marker with the
binding and applies the open's rules:

1. The open's id is not the marker's target: `group_fenced` "re-founded as group N of cluster C".
2. Its identities differ from the marker's: `group_fenced`, naming both.
3. The host does not hold the target (`none`): strata's head H must be the marker's (P_b, T_b),
   else `group_fenced` with nothing written; then `Driver::create_from_capture` with the marker's
   bundle at term T_b + 2^32.
4. The host holds the target at another incarnation than the old one: the stored path (recover).

The old group still held at the marker's incarnation under the target's id (equal ids, Left not
run) is refused: `refound_finish` leaves it first. With a marker the open takes no closed record.
Once the group recovered at the bundle, on the chore and before any range applies, the marker is
unlinked. A found that returned is durable, the old group's delete before it with it: journal's
`Store::found` flushes the device around its table commits and its publication's turn in every
flush mode (journal docs/mechanisms/sync-mode.md; consensus's `create_from_capture` returns once
the record is durable, DRIVER.md). On the stored path (rule 4) the found may be one a kill cut
before it returned, its record recovered from the drive's cache, so the journal's device is
flushed before the unlink there. That flush settles the drive's cache only; a record a kill left
unsynced needs the journal's recovery to sync it (`crash ... later`, below).

## Lifecycle and crash points

| State | Leaves by | A crash here restarts as |
|---|---|---|
| Serving old | `refound` passing R | the old group |
| Closing | the close's checkpoints, each: files synced, journal device flushed, strata committed, index device flushed | no marker: the old group, closed or released; `refound` again |
| Marking | `rf.tmp` and its ordering point, rename, directory sync, index device flush | as Closing; the next marker write truncates `rf.tmp` |
| Marked | `Driver::leave` of the old incarnation | marker: `refound_finish` leaves it, the target's open founds |
| Left | the target's open: `create_from_capture` | marker: the target's open founds (rule 3) |
| Founded | recovery at the bundle; on the stored path, the journal device flushed | marker: the target's open recovers (rule 4) |
| Opening | the marker's unlink | as Founded |
| Serving new | none | the new group |

The device flushes are what plain mode needs (macOS's plain fsync stops in the drive's cache,
and each drive orders only its own): the journal's before the close's strata commit (else a cut
keeps strata at P_b and loses the log's tail: the old group is refused, journal older); the
index's after that commit (else the journal's drive writes out the close's record, which forgets
the log through P_b, while the index's drive loses the commit: index older); the index's after
the marker (it settles before the old group is deleted); the found's own before the unlink (the
delete and the found settle before the marker goes), and the journal's on the stored path, where a
kill kept a found's record in the drive's cache before the found returned. The marker needs no journal flush: after
it the old group reads closed, or released when a cut lost the close's record, and both go
forward, provided the journal's close commit keeps its table shard whole (old or new) under a
plain power cut. At journal a2f10bf it does not: a plain close alone, then a power cut, leaves
the group `lost` (`close-cut`), and the crash sweep's "the journal holds no group" refusals are
that tear. Nor does it order a checkpoint's artifact ahead of the record naming it, so a cut of
the journal's drive alone can leave the old group's checkpoint naming an empty artifact
("artifact metadata read made invalid progress"). journal-record-order orders both (journal
c49ac00 and 08d2242).

## How it is checked

`test/group/refound_test.cc` (ctest `group_refound`, `group_refound_crash_full`,
`group_refound_crash_plain`):

- `crash [words]` (C1): a lone voter with a write in flight at `none` or `quorum`, re-founded to
  distinct or equal ids, its journal and index on two devices or one, in full or plain mode; the
  journal's and the index's mutations from the re-found's start to the marker's unlink are each
  cut in turn, by a kill or a power cut. The history before the re-found is settled on both
  devices first, so a cut tests the re-found's writes, not the ordinary checkpoint's. A write in
  flight lands past the close's checkpoint, so the first re-found is refused (D2); the run then
  reopens the old group and re-founds again, as the host does, inside the cut window, and the
  uncut run must serve the target. Each restart ends Serving new (the target's identities,
  no marker, the old incarnation gone, the hard term past T_b + 2^32, the records a replay of what
  the node applied) or Serving old, where a second re-found completes.
  A cut lands only at the cut device's own mutations, so each power row without `split` also cuts
  the power once the target serves, three ways: the journal's drive loses every unsynced byte
  while the index's keeps all it wrote, the reverse, and both by the seed's coin (one disk: that
  disk loses them, and the coin); the restart must serve the target again. `after` runs only the
  cuts once the target serves. `later` gives each kill's restart that serves the target the first
  of these too, which reaches a found recovered on the stored path. It is out of ctest: a kill
  keeps bytes no sync reached (the turn's write before its barrier), the journal recovers them as
  durable, the restart builds on them, and the later cut loses them (seed 1: full mode, two disks
  journal cuts 72 and 75, one disk index cuts 91 and 94; plain also 24 and 36). That is the
  journal's recovery, not the re-found's, until it syncs what it recovers.
  `split` (plain, two devices, power) loses only the cut device's cache, the other's drive having
  written its own out: each drive orders its own cache, never one against the other. `seed=N[-M]`
  sweeps crash seeds; `journal` or `index` cuts one disk only; a failed restart names the marker
  it found and the host's status of both ids. A plain power cut whose restart meets one of the two
  tears journal-record-order orders prints `BLOCKED on journal-record-order` and counts apart: the
  close's table commit torn under the marker (both ids `lost`, the open's "the journal holds no
  group" refusal), or, with no marker and the old group stored, its checkpoint naming an artifact
  the cut emptied ("artifact metadata read made invalid progress"). Any other refusal fails,
  whatever its words. A run with only those exits 77, which ctest reports as skipped, and
  `refound_mutants.py` counts as the mutant surviving. Strata pins journal-record-order next, and
  then the gate goes.
- `marker-cut`: the marker's write cut at each mutation in plain mode over 64 seeds: no marker or
  the whole one, never a torn one.
- `close-cut [N]`: a plain close alone (no re-found), made now or deferred, with and without a
  write before it, then a power cut; the group must open (closed or stored), and on two devices
  the close flushes each device once when it checkpoints a write, else never
  ([group-close.md](group-close.md)). Not in ctest until strata pins journal-record-order, whose
  close no longer tears. `checkpoint-cut [N]`: that write checkpointed by an ordinary checkpoint
  before a clean close, which commits and flushes nothing: a split cut keeps the ordinary
  checkpoint's journal record over an index drive that lost its commit, or the reverse, and the
  group is refused. That is the ordinary checkpoint's hazard, open (strata-close-flush-both-devices'
  journal); the crash sweep's write in flight makes the close's checkpoint fresh.
- `points` (C3): writes at both ack levels and a re-found started at each event of their run.
- `chained`: shard C re-founds to A's freed id; A's `refound_finish`, run after C's target
  founded there, leaves C's group alone.
- `open-rules`, and R's cases (C4): each refusal leaves the index, the set and the journal
  byte-equal.

`test/group/refound_mutants.py` names each mutant and the case that kills it:
`close-unbarriered`, `close-flush-early`, `close-index-unflushed`, `unlink-unbarriered` (the
stored path's flush; `crash plain kill`), `found-unflushed` (journal's four found flushes removed
from the build's journal source; `crash plain after`), `marker-unsynced`, `marker-unordered`,
`marker-after-delete`, `unlink-before-found`, `id-only`, `voters-unchecked`, `target-unchecked`.

`bench/refound/refound_cost.cc` (C6) re-founds COUNT lone voters on real directories, one at a
time or each phase at once, and prints wall time, file syncs and device flushes per phase. The
counters count calls, not drive flushes: on macOS `syncs` are `fsync` and `F_BARRIERFSYNC` and
`flushes` are `F_FULLFSYNC` (full mode makes every file sync one, and `IO::flush_device`); on
Linux `syncs` are `fsync` and `fdatasync` and `flushes` are `syncfs`. On ext4 each `fsync` and
`fdatasync` also flushes the drive's cache, so its drive flushes are syncs plus flushes; on APFS
they are the flushes. The batched arm runs each phase's groups at once and shares the journal's
turns, but each `refound` and each found flushes its own devices: nothing batches strata's
flushes. At strata:ca78f4b1 (journal a2f10bf, full mode, 1,000 groups per arm), drive flushes
per group: APFS re-found 27.35 serial, 26.08 batched, open 17.11 and 13.15; ext4 re-found 30.35
and 29.08, open 17.11 and 13.15. The open there still flushed the journal before every unlink;
A5 is measured again at the landing head.

The model, `docs/design/refound/refound_model.py`, checks the crash order, the close and the ids
over the design's steps in plain and full modes on one and two devices, and kills the same
mutants; it is the design's check, the tests above are the build's.
