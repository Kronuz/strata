# Re-found: a lone voter's group founded again as a new group

A solo node's groups are lone voters of its own cluster. When the node joins another cluster,
each group is founded again at its last checkpoint as a new group: new group id (or the same),
new cluster, configuration and journal identities, its hard term 2^32 above the base's term. No
index or set bytes move, and no copy of the old group can vote in the new one. The design and
its rationale are `docs/design/refound.md` (D188); this note is how the code does it.

## The calls

`include/strata/group/refound.hh`:

- `refound(old, target)`, on the old group's loop: R (the refusals, below), then the old group's
  close with the journal's device flushed before each of its checkpoints' strata commits and the
  index's after it (`group::flush_around_commits`), the
  close-at-bundle check, the marker, and Left (`Driver::leave` of the old id while the host holds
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
Once the group recovered at the bundle, on the chore and before any range applies, the
journal's device is flushed and the marker unlinked.

## Lifecycle and crash points

| State | Leaves by | A crash here restarts as |
|---|---|---|
| Serving old | `refound` passing R | the old group |
| Closing | the close's checkpoints, each: files synced, journal device flushed, strata committed, index device flushed | no marker: the old group, closed or released; `refound` again |
| Marking | `rf.tmp` and its ordering point, rename, directory sync, index device flush | as Closing; the next marker write truncates `rf.tmp` |
| Marked | `Driver::leave` of the old incarnation | marker: `refound_finish` leaves it, the target's open founds |
| Left | the target's open: `create_from_capture` | marker: the target's open founds (rule 3) |
| Founded | recovery at the bundle, journal device flush | marker: the target's open recovers (rule 4) |
| Opening | the marker's unlink | as Founded |
| Serving new | none | the new group |

The device flushes are what plain mode needs (macOS's plain fsync stops in the drive's cache,
and each drive orders only its own): the journal's before the close's strata commit (else a cut
keeps strata at P_b and loses the log's tail: the old group is refused, journal older); the
index's after that commit (else the journal's drive writes out the close's record, which forgets
the log through P_b, while the index's drive loses the commit: index older); the index's after
the marker (it settles before the old group is deleted); the journal's before the unlink (the
delete and the found settle before the marker goes). The marker needs no journal flush: after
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
  `split` (plain, two devices, power) loses only the cut device's cache, the other's drive having
  written its own out: each drive orders its own cache, never one against the other. `seed=N[-M]`
  sweeps crash seeds; `journal` or `index` cuts one disk only; a failed restart names the marker
  it found and the host's status of both ids. A plain power cut whose restart meets the journal's
  own torn records (an id `lost` in its table, or a checkpoint naming a missing or torn artifact)
  prints `BLOCKED on journal-record-order` and counts apart: a run with only those exits 77, which
  ctest reports as skipped, and any other failure exits 1. Detent's journal-record-order orders
  both records; strata pins it next, and then the run has none.
- `marker-cut`: the marker's write cut at each mutation in plain mode over 64 seeds: no marker or
  the whole one, never a torn one.
- `close-cut [N]`: a plain close alone (no re-found), with and without a write before it, then a
  power cut; the group must open (closed or stored). Not in ctest while journal's close tears.
- `points` (C3): writes at both ack levels and a re-found started at each event of their run.
- `chained`: shard C re-founds to A's freed id; A's `refound_finish`, run after C's target
  founded there, leaves C's group alone.
- `open-rules`, and R's cases (C4): each refusal leaves the index, the set and the journal
  byte-equal.

`test/group/refound_mutants.py` names each mutant and the case that kills it:
`close-unbarriered`, `close-flush-early`, `close-index-unflushed`, `unlink-unbarriered`,
`marker-unsynced`, `marker-unordered`,
`marker-after-delete`, `unlink-before-found`, `id-only`, `voters-unchecked`, `target-unchecked`.

`bench/refound/refound_cost.cc` (C6) re-founds COUNT lone voters on real directories, one at a
time or each phase at once, and prints wall time, file syncs and device flushes per phase.

The model, `docs/design/refound/refound_model.py`, checks the crash order, the close and the ids
over the design's steps in plain and full modes on one and two devices, and kills the same
mutants; it is the design's check, the tests above are the build's.
