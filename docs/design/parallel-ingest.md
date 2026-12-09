# Parallel ingest: the segment build off the group's journal-commit thread

Status: design, for the design lens (quest strata-parallel-ingest, A1; Xapiand campaign D200,
indexing-restructure design review D4 and Q4). Measurements: `docs/perf/parallel-ingest.md`.
Code cited at strata:4fdfaa23, prospect:3e7e1e6, Xapiand:d338f90e6, Lucene 10.4.0, Tantivy 0.26.0.

## Answer

A shard group's journal-commit thread (JC, the group's chore) applies every committed entry and,
at each checkpoint, builds the segment of everything buffered. On speed-floor's corpora the
segment build is 35% (C-logs) and 52% (C-wiki) of JC's busy samples; strata's inversion into the
buffer is 3.3% on both, and at most 12.0% and 9.8% with all of stage 1 counted. Most of the rest
is Xapiand's own transaction build (49% and 33%).

The mechanism is (c), **freeze, build, install**: JC freezes the active buffer at a cut, a build
job writes the frozen buffer's segment on the index's executor while JC applies the next entries
into a new buffer, and JC installs the segment in freeze order. A checkpoint seals its edit at P_b
on JC and writes it once its builds are done. Stage 1, inversion and every log-order decision stay
on JC, so the invariants hold by construction; the index at each commit is the serial one, byte
for byte, merges and budget pressure aside (below). JC's cap goes from 55k to 85k documents a second on C-logs and from 19k to 40k on
C-wiki. What is left on JC is then mostly Xapiand's transaction build: the next limit, Xapiand's.

The group's host API does not change. basic_index gains group-facing members; `refresh()`,
`commit()` and `apply()` keep their contracts.

## JC today

```
 loop ──Committed──▶ group queue ──▶ chore (JC), one entry per resume
   apply_entry  group.hh:960
     1 effects        ShardApplication::effects        (Xapiand shard_group.cc:244)
     2 transaction    ShardApplication::transaction    (shard_group.cc:338: decode each document,
                                                         restamp a replace_key, append_write)
       write          group.hh:992 -> basic_index::apply  index_apply.hh:9
                        stage 1: evaluate (keys, versions, docids, records)   :359
                        stage 2: invert_pending -> tuple buffer   index_buffer.hh:263
                        flush_owed (buffer due) -> ix_->refresh()  group.hh:1005
     3 advance, 4 applied_, 5 quorum waiter, wake_readers
   checkpoint_work  group.hh:1199 (one chore item)
     capture P_b -> sync_and_commit :1291: files_.sync, commit_at(P_b) :1320 (settle J when the
     head moves), basic_index::commit() index_commit.hh:14 (flush: freeze, flush_active builds the
     segment, install; commit_files), settle(I) :1326, release_pins
```

Xapiand indexes with an inverting layout: `flush_threads` is 1, so `inverting()`
(index.hh:2721) holds and documents invert at apply (`invert_pending`) into prospect's tuple
buffer, whose `flush` (prospect tuple_buffer.hh:357) is the segment build. Xapiand's requests
commit on exit: `ShardEndpoint::commit` takes the turn and awaits `commit_group`, the group's
checkpoint (shard.cc:444-525), so each request's build runs on JC with the turn held.

Cost per 1,000 documents on JC (the perf note's split of the profile's samples):

| | C-logs | C-wiki |
|---|---|---|
| JC today, CPU-s | 0.018 | 0.052 |
| segment build | 35.1% | 52.2% |
| the commit's edit (`commit_files`) | 2.3% | 1.2% |
| strata stage 1, records and inversion | 12.0% | 9.8% |
| of which the tuple buffer's own frames | 3.3% | 3.3% |
| Xapiand's transaction build (decode, `append_write`, allocation and free) | 48.7% | 33.3% |
| Xapiand's file effects | 1.5% | 3.3% |

### The invariants JC holds

1. **Log order per key.** Stage 1 runs one entry at a time at `(index, 1)` and reads the newest
   copy of a key across the active buffer, the frozen buffers and the segments (`lookup_key`,
   `locate_docid`, single-document-write.md). Versions, docids and verdicts are functions of the
   entries before.
2. **Updates and deletes against earlier entries.** A superseded segment copy becomes a pending
   delete of the buffer that superseded it (`remove_copy`, index_apply.hh:244), applied to the
   segment's deleted set at that buffer's freeze (`apply_pending`, index_flush.hh:93). A buffered
   copy is shadowed by the version map until the flush drops it (`newest`).
3. **Read index and read-your-writes.** `read_applied` (group.hh:392) runs its function on the
   chore once `applied_` reaches the Driver's read index: it sees every entry through it, in the
   buffers or the segments. A request's commit returns after its checkpoint published, so a search
   after it sees its documents (searchers of an inverting layout see segments only,
   `live_reads()` is false).
4. **Crash recovery from the journal.** Nothing is durable until a commit's edit; the edit at P_b
   names the segments of everything applied through P_b, and recovery replays the log above
   strata's head P_H (replication-group.md, Recovery). A checkpoint keeps the rule table's order
   at every commit site (group-close.md, D197, D199).
5. **The commit row.** Xapiand's commit (`commit_group`) covers `applied_` at its start and returns
   once the checkpoint published; the catalog's commit hook commits the index bare, outside the
   group (group-close.md's last row, D202), and returns once the edit is durable.

## The candidates

| | (a) pre-inverted entries | (b) per-thread buffers (DWPT) | (c) freeze, build, install |
|---|---|---|---|
| What leaves JC | inversion (3.3%, at most 12%); the decode only if the entry is applied in place | inversion, and the build per thread | the build (35% / 52%) |
| What stays on JC | stage 1, merging each entry's postings into the buffer's term table | stage 1, routing documents to threads | stage 1, inversion, freeze, install, the edit |
| JC cap (C-logs / C-wiki) | 57k / 20k | 90k / 43k, with N buffers | 85k / 40k |
| Memory bound | as today, plus larger log entries | N buffers, each up to the share, and N builds | 2x the buffer share, plus the builds' working memory (Lucene's stall) |
| Invariants | log order kept; entry bytes and the log format change (Xapiand) | deletes across N buffers by log position; N segments per freeze; stored reads race the threads | kept by construction: no log-order decision moves |
| Host API | the application's entry format; Detent's entries too if strata owns it | the application concept splits (keys on JC, documents on threads) for the decode to move | none for the group |
| Code | prospect merge of per-entry runs, Xapiand's encoder: ~700 lines | lookups over N buffers, per-buffer pending deletes, N-way freeze: ~1,500 | ~700 (below), less the scan it replaces |

**Lucene** inverts on the indexing thread into its own `DocumentsWriterPerThread` and flushes it
there (DocumentsWriter.java:409-451, DocumentsWriterPerThread.java:226, :274, :406). Deletes are
ordered by a global queue's sequence numbers and applied to a DWPT's own documents below its
`docIdUpTo` (DocumentsWriterPerThread.java:339-347). Flushes run concurrently without a lock, but
publish in ticket order: "we must maintain the order of the flushes before we can apply the
flushed segment" (DocumentsWriter.java:478-503; DocumentsWriterFlushQueue.java:38, :67, :89-94).
A commit is a full flush that swaps the delete queue as the cut (DocumentsWriter.java:628-641)
and clones the segment infos while indexing goes on into new DWPTs (IndexWriter.java:3675, :3712,
:3753). Indexing stalls past twice the RAM buffer (DocumentsWriterFlushControl.java:104-107).

**Tantivy** stamps each operation (index_writer.rs:727-731) into a bounded channel of 10,000
documents (:40, :304); each worker thread owns a `SegmentWriter`, fills it to its memory budget,
finalizes it and applies the deletes whose opstamps follow each document's (:182-226, :95-110,
:414-450). A commit drops the channel and joins every worker (:618-650): indexing stops, and
each worker's segment ends at the commit.

Both parallelize inversion because their inversion is the whole per-document cost: analysis runs
inside it. Here analysis ran before the log (Xapiand's prepare), stage 1 must run in log order
against every copy of a key, which neither engine has (Lucene has no versions; Tantivy deletes by
opstamp), and strata's inversion proper is 3.3% of JC. (b) would add N buffers, N segments per
freeze and cross-buffer deletes to move at most 12% beyond what (c) moves; its build parallelism
is what (c) gives with one buffer. (a) moves even less inside strata, and the decode it could also remove is Xapiand's
(below). Two things carry over: Lucene's publication in ticket order, as the install in freeze
order, and its stall at twice the buffer, as the memory bound. Lucene's commit does not pause
indexing; Tantivy's does; (c)'s does not.

## The mechanism

### Objects

- **A frozen buffer**: the active buffer at a freeze, immutable from then. The freeze drains the
  tuple buffer's last batch (`drain_for_flush`, tuple_buffer.hh:387), applies the buffer's pending
  deletes (`apply_pending`), computes its newest records (`newest`, one version-map probe per
  record) and, when any is left, allocates the segment's id and identity, in freeze order, as the
  serial flush does at index_flush.hh:179. It stays in `frozen_`, so lookups and `get` keep
  reading it until its install.
- **A build job**: writes the frozen buffer's segment to its file, unsynced, through the const
  steps of the tuple buffer's flush (`plan`, `add_documents`, `field_plan`, the term merge;
  tuple_buffer.hh:374-378) or the documents' runs (D18, index_flush.hh:208). It reads only its
  frozen buffer and returns the segment, its size and the plan's `renumber` (buffer ordinal to
  segment ordinal). It runs on `options.background` when the index has one, inline otherwise.
- **An install**: on the writer (JC), in freeze order: the segment joins `segs_`, the frozen buffer
  leaves `frozen_`, and every later buffer's pending deletes naming it are renamed to the segment.
- **A seal**: on the writer, at a commit's position P: a freeze, then what the edit reads that
  later applies change, copied: the scalars (`cur_`), the change lists' lengths, the per-segment
  live figures, and the segments frozen through P. **A complete** writes the sealed edit once its
  builds are done, through `commit_files`; a **finish** publishes the view, frees views, retains
  and reclaims, as `commit()` does after its edit (index_commit.hh:24-29).

### Rules

1. **Stage 1 treats a copy in a frozen buffer as the segment copy it becomes.** `remove_copy` of
   such a copy records a pending delete `(frozen buffer, ordinal)` in the active buffer, with its
   undo step; a docid-only find notes `first_docid_only` as for a segment. At the install the
   name becomes `(segment id, renumber[ordinal])`, or is dropped when the plan left the document
   out (superseded inside its own buffer). The delete reaches the segment's deleted set at the
   superseding buffer's freeze, as a segment copy's does. This replaces `install_flushed`'s scan of
   every key against the newer buffers (index_flush.hh:132-160), which would charge a later
   entry's delete to an earlier commit.
2. **A freeze is decided by the active buffer alone.** `needs_flush`, `fits` and the docs cap read
   the active buffer, as they do today when no frozen buffer exists during apply. The freezes then
   fall at the entries where the serial path's flushes fall.
3. **Installs run in freeze order** (Lucene's ticket order): a finished build waits for the builds
   frozen before it.
4. **The memory bound.** A freeze that leaves the frozen buffers' bytes above `buffer_limit()`
   waits on its caller's thread for the oldest build and installs it, until they are at or below
   it. A group's index then holds at most twice the buffer share, plus the builds' working memory,
   which grows with the frozen bytes (`flush_working_pct` of them). Every byte stays charged to
   the budget's permit, so the node's ceiling holds; one index's peak rises from one share to two.
5. **Edits are written in seal order, and a later one covers an earlier.** A seal records the
   change lists' lengths; an edit writes the prefix through its seal, and a durable edit drops that
   prefix. A seal whose position the durable head already passed completes as nothing (P_H >= P_b
   holds). So a bare `commit()` that meets a group's pending seal never waits for it: it seals at
   its own position, completes, and the group's seal finds the head past it.
6. **No merge publishes between a seal and its complete**, except at a later seal, which makes
   the earlier one stale (rule 5). Merges finished meanwhile publish at the finish, so a sealed
   segment list is the one its edit names.

### Lifecycle of a buffer

| State \ event | entry applied | freeze | build done | build fails | install | read (lookup, `get`) | seal | complete | fence or close | crash |
|---|---|---|---|---|---|---|---|---|---|---|
| active | stage 1 and inversion into it | becomes frozen; a new active buffer on the next entry | - | - | - | read | frozen (P's) | - | dropped with the index | lost; replay rebuilds it |
| frozen, building | supersedes name it (rule 1) | - | built | failed | - | read; the build reads it too | named by the seal if frozen at or before it | - | the close waits for its build (like `wait_merges`); a fence lets it end and drops it | its file is an orphan |
| built | as frozen | - | - | - | installed, in freeze order | read | as frozen | needs it built, not installed | as frozen, its file removed | orphan |
| failed | as frozen | - | - | - | the install throws the build's error: ENOSPC is `space_error`, others fence, as `flush` does | read | - | the complete throws it | - | orphan |
| installed (a segment) | supersedes are segment pending deletes | - | - | - | - | read | named if installed before | its edit names it | as any segment | named only once an edit is durable |

What each step bumps and who watches: the freeze bumps the index's frozen count and bytes (rule
4 watches them); a finished build bumps a built count and calls the group's notifier, which queues
an install item on the chore; the install drops the frozen bytes; a durable edit moves
`manifest().applied_index`, which `commit_at` and `head_moves()` read.

An orphan is a segment file no durable edit names, the kind a flush and a crash before its
commit leave today; the open inherits it (`inherited_owed_`, index_open.hh:385-386).

### Why the index is the serial one

Stage 1, the inversion and the freeze points are the serial path's, on the same thread, in log
order (rules 1 and 2). Segment ids and identities are allocated at the freeze in freeze order, and
a build is a function of its frozen buffer, so each segment's bytes are the serial flush's. Rule 1
puts each delete in the deleted set at the freeze the serial path puts it. A seal copies the state
at P, and rule 5 writes the edits in order, so the edit at P_b is the serial commit's at P_b.
Two inputs are not functions of the entries in either path, so the identity test holds them
still: merges (off, or published only at commits) and the budget's pressure (none), which moves
freeze points (`pressure_flush_divisor`). Under pressure the index's documents and their deletes
are still the serial ones; only segment boundaries may differ.

### The invariants, one by one

1. **Log order per key**: no decision leaves JC; the frozen buffers stay in every lookup until
   their install, and rule 3 keeps `segs_` in freeze order.
2. **Updates and deletes**: rule 1, at the serial path's freeze.
3. **Read index and read-your-writes**: `read_applied` still runs on the chore after `applied_`
   reaches the read index, over the active buffer, the frozen ones and the segments. A request's
   commit still returns after its checkpoint published (below), so a search after it sees its
   documents. A `refresh()` still returns with every applied document searchable: it freezes,
   waits for every build and installs them.
4. **Crash recovery**: nothing becomes durable before the edit, the edit at P_b is the serial one,
   and the rule table's calls keep their order at every site (below). A crash at any step leaves a
   durable head at an earlier edit and orphans; recovery replays the journal above P_H as today.
5. **The commit row**: `commit_group` and the catalog's hook keep their contracts; rule 5 orders a
   bare commit against a pending seal without a wait between them.

### The group's driver

- **flush_owed** (group.hh:1005): the group calls `rotate()` instead of `refresh()`: install what
  is built, freeze, queue the build, and wait only under rule 4. The entry retries at once.
- **Installs** run as chore items between entries, queued by the build notifier, so an idle group
  keeps no frozen buffer once its build ends.
- **A checkpoint** splits into two chore items around the build. Item 1 is `checkpoint_work`'s
  capture of P_b, then the seal at P_b. The coroutine (`checkpoint_held`) awaits the seal's
  builds; item 2 then installs them and runs `sync_and_commit` (group.hh:1291) unchanged, with
  `ix_->commit()` replaced by the sealed complete: `files_.sync(b.files)`, `commit_at(P_b, ...)`
  (settles J when the head moves), the complete, `settle(I)`, and the finish. Publication and the
  unlink follow as today. Between the two items JC applies entries above P_b.
- **Pins and releases keep one item.** When the checkpoint pins (`pin_wanted`, `make_pin`'s two
  commits) or a release waits for it (`release_pins`, D199), item 1 seals, waits for the builds
  on the chore and runs item 2's steps and `release_pins` inside it, as today: no entry applies
  between the commit and the release, so a release still keeps the head. It is the same seal,
  build and complete, awaited in place.
- **The rule table** keeps every row: the same calls in the same order at the same sites. Row 1
  (the journal through P_b ahead of strata's head at P_b) holds because entries through P_b were
  in the journal before JC applied them; entries applied after the seal are flushed too, harmlessly.
  Row 2 (strata's commit ahead of the publication) holds because `settle(I)` follows the complete
  and precedes `driver().checkpoint`. The release rows hold because releases run only in the
  one-item form. The catalog row (bare commit, D202) is unchanged.
- A close repeats checkpoints until one covers the commit index, as today; its teardown waits for
  the builds in flight.

### Host API

- **strata::group**: no change. `open`, `propose`, `read_applied`, `checkpoint`, `close`, the
  `application` concept and `loop::durability` keep their signatures and contracts.
- **basic_index**: additive members for the group (`rotate`, `seal`, `complete`, `install_built`,
  the build notifier), behind a group-facing access class, not for hosts. `apply`, `refresh`,
  `commit`, the owed verdicts and their meanings do not change.
- **What a host can observe**, named for Detent and Xapiand:
  1. With `options.background` set, segment builds run on that executor beside merges; a host
     sizing that pool sees the builds there. Without it, builds run inline, as today.
  2. A group's index holds up to twice the buffer share while builds are in flight (rule 4),
     inside the budget.
  3. A close or a fence waits for the index's builds in flight.

### What Xapiand changes

Nothing is required for the invariants. For A5's end-to-end row two Xapiand changes matter, both
outside strata and owned by Xapiand's quests: `ShardEndpoint::commit` holds the turn across the
checkpoint's wait (shard.cc:471-484), which now waits on a build that no longer occupies JC, so
the turn, not JC, serializes requests (indexing-restructure S5); and the transaction build
(shard_group.cc:338-427), 75% (C-logs) and 70% (C-wiki) of what is left on JC, decodes each
document twice (`Document::unserialize` into a hashed `StrataDocument`, then `append_write` into
owned strings and vectors). Building prospect's document from the entry once, without the hashed
document, is the next JC lever; it changes neither the log format nor strata's API.

## Proof plan

- **A2 identity**, `test/parallel_ingest_test.cc` (`identity`): seeded random entry sequences over
  a small key set (add, replace and delete by key and by docid, metadata, field declarations,
  repeated keys inside one entry and across entries), commits at random entries, and a small
  buffer share so flush_owed fires mid-sequence. Each runs twice: inline builds (the serial path),
  and a group with a test executor that delays and reorders builds by seed and a catalog-style bare
  commit between a seal and its complete. At every commit both directories are equal byte for
  byte (manifest logs and segment files), and both equal main's at the same stream
  (`test/digest_vs_ref.py`'s method, T6). Mutants: rule 1 off (the scan restored, deletes at the
  install), rule 2 off (`needs_flush` counts frozen bytes), rule 3 off (install on completion),
  rule 5 off (a stale seal written after a later edit), ids allocated at the build. Each FAILs.
- **A3 durability**, faultlab: a crash at every step of the new path (each freeze, a build's
  writes, after a build, each install, the seal, each sync of the complete, the edit's write,
  the finish), and recovery crashed again at each point, in `group_crash_lone_voter`'s oracle; the
  directory after recovery equals the serial run's at the same head. On the new commit path:
  `refound_mutants.py` (every mutant still killed), and `group_refound_test`'s `rule-table`,
  `checkpoint-cut`, `close-cut`, `running-cut`, `release-cut` and `held-cut`, one and two disks.
  Mutants: the complete without `commit_at`'s settle, the finish's release in item 2 (a release
  after an entry moves the head), the seal not copying the live figures.
- **A4 concurrency**: TSan on `group_lifetime` and the identity test with builds on threads, and a
  stress case where reads (`read_applied`, `get`) hit a frozen buffer while its build runs.
  Mutants: the freeze not draining the last batch (TSan on the build's read), the install off the
  writer, rule 4 off (a test holding builds asserts the bound by value).
- **A5 measurement**: `bench/group_ingest.cc`, a lone-voter group applying prepared transactions
  from C-logs and C-wiki (converted once from Xapiand's documents), committing every 1,000
  documents and once at the end, with 1, 2, 4 and 8 cores (executor threads, pinned on Linux),
  reporting documents a second and JC's busy share; Linux and macOS, `quiet exclusive`, A/A beside
  A/B. Then Xapiand's `load_index` rows on speed-floor's corpora with per-thread CPU. The table
  shows JC no longer the cap or names the next limit; the prediction is the turn, then Xapiand's
  transaction build.

## Phases

1. **The split, inline** (may land early: behavior-preserving). Freeze, build job and install as
   three steps of `flush`, run inline; rule 1 replaces `install_flushed`'s scan; ids at the
   freeze; the identity test against main. No thread changes.
2. **Builds off the writer.** Build jobs on `options.background`; `rotate`, the build notifier,
   installs as chore items, rule 4. TSan and the rule 2 and 3 mutants.
3. **The sealed commit.** `seal`, `complete`, `finish` (rules 5 and 6); the checkpoint's two items
   and the one-item form for pins and releases; A3's crash points and the refound cases.
4. **Measurement** (A5), then the Xapiand rows once its commit stops holding the turn across the
   checkpoint's wait.

The complete stays on the chore: its syncs and device flushes (D199) block JC for their latency.
If A5 shows that latency as JC's next limit, moving the complete to the executor is a follow-up
round with its own lifecycle table (it shares `m_` and the log with the finish).
