# Parallel ingest: the segment build off the group's journal-commit thread

Status: design, revised for the design lens's findings D1-D6 and notes N1-N6 (Xapiand home,
`.campaign/xapiand/reviews/strata-parallel-ingest-design.md`, at strata:326f2c61); quest
strata-parallel-ingest, A1; Xapiand campaign D200. Measurements: `docs/perf/parallel-ingest.md`.
Code cited at strata:4fdfaa23, prospect:3e7e1e6, Xapiand:d338f90e6, workpool:bdf8932, Lucene
10.4.0, Tantivy 0.26.0.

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
for byte, merges and budget pressure aside (below). With builds in a group of their own, one at a
time per index, a group's cap goes from 55k to 85k documents a second on C-logs and from 19k to
38k on C-wiki (17k to 34k by the per-thread figure). What is left on JC is then mostly Xapiand's
transaction build: the next limit, Xapiand's.

The group's host API does not change. basic_index gains group-facing members, the executor gains
one additive member (`open(work_kind)`), and hosts observe the changes listed under "Host API".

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

Cost per 1,000 documents on JC (the perf note's split of the profile's samples; JC's total from
the profile's stage table, 0.052 CPU-s on C-wiki, or 0.059 from its per-thread figure, N1):

| | C-logs | C-wiki |
|---|---|---|
| JC today, CPU-s | 0.018 | 0.052 (0.059) |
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
   once the checkpoint published; the catalog's commit hook commits the index (Xapiand's hook
   through the group, `commit_blocking`, pool.cc:725; strata's default bare, D202) and returns once
   the edit is durable.

## The candidates

| | (a) pre-inverted entries | (b) per-thread buffers (DWPT) | (c) freeze, build, install |
|---|---|---|---|
| What leaves JC | inversion (3.3%, at most 12%); with entries carrying their inverted form, Xapiand's `Document::unserialize` too (10.4% / 14.7%) | inversion, and the build per thread | the build (35% / 52%) |
| What stays on JC | stage 1, merging each entry's postings into the buffer's term table | stage 1, routing documents to threads | stage 1, inversion, freeze, install, the edit |
| JC cap (C-logs / C-wiki) | 57k / 20k; 64k / 23k with the decode gone | 90k / 43k, with N buffers | 85k / 40k (38k with the build lane, below) |
| Memory bound | as today, plus larger log entries | N buffers, each up to the share, and N builds | 2x the buffer share, plus the builds' working memory (Lucene's stall) |
| Invariants | log order kept; entry bytes and the log format change (Xapiand) | deletes across N buffers by log position; N segments per freeze; stored reads race the threads | kept by construction: no log-order decision moves |
| Host API | the application's entry format; Detent's entries too if strata owns it | the application concept splits (keys on JC, documents on threads) for the decode to move | none for the group; the executor's additive `open(work_kind)` |
| Code | prospect merge of per-entry runs, Xapiand's encoder: ~700 lines | lookups over N buffers, per-buffer pending deletes, N-way freeze: ~1,500 | ~900 (below), less the scan it replaces |

(a) composes with (c): it removes JC work that (c) leaves. Its lever is Xapiand's decode, not
strata's inversion, so it is Xapiand's follow-up (below, "What Xapiand changes").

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
is what (c) gives with one buffer. Three things carry over: Lucene's publication in ticket order,
as the install in freeze order; its delete sequence numbers, as the freeze number that orders
deletes against a seal (rule 1); and its stall at twice the buffer, as the memory bound (rule 4).
Lucene's commit does not pause indexing; Tantivy's does; (c)'s does not.

## The mechanism

### Objects

- **A frozen buffer**: the active buffer at a freeze. The freeze drains the tuple buffer's last
  batch (`drain_for_flush`, tuple_buffer.hh:387), applies the buffer's pending deletes (rule 1),
  computes its newest records (`newest`, one version-map probe per record), takes the next
  **freeze number** `e` (one counter per index), and, when any record is left, allocates the
  segment's id and identity, in freeze order, as the serial flush does at index_flush.hh:179. It
  stays in `frozen_`, so lookups and `get` keep reading it until its install. From the freeze on,
  the build reads `inv` (the tuple buffer), `lane`, `order` and the freeze's newest list; JC reads
  `keys`, `lane` and `docids` for lookups and may build `docids` lazily (`find_docid_in` ->
  `build_docids`, index_buffer.hh:124-135), a member the build never reads (N3). The buffer
  carries its own storage reservation and permit share (`reserved_`, `permit_.settle()`, today per
  index, index_flush.hh:126-128), settled at its install (N4).
- **A build job**: writes the frozen buffer's segment to its file, unsynced, through the const
  steps of the tuple buffer's flush (`plan`, `add_documents`, `field_plan`, the term merge;
  tuple_buffer.hh:374-378) or the documents' runs (D18, index_flush.hh:208). It reads only its
  frozen buffer and returns the segment, its size and the plan's `renumber` (buffer ordinal to
  segment ordinal). Its state is one atomic word: queued, running, built or failed. Whoever moves
  it from queued to running runs it: an executor worker, or a waiter (below).
- **An install**: on the writer (JC), in freeze order: the segment joins `segs_`, the frozen buffer
  leaves `frozen_`, the deletes deferred to it apply (rule 1), and the active buffer's pending
  deletes naming it are renamed to the segment. An install publishes no view (rule 7).
- **A seal**: on the writer, at a commit's position P: a freeze, then the shares and copies of the
  seal table (below), which make the edit a function of the state at P. **A complete** writes the
  sealed edit once its buffers are installed, through `commit_files` over the sealed state; a
  **finish** publishes the seal's cut, frees views, retains and reclaims, as `commit()` does after
  its edit (index_commit.hh:24-29). A bare `commit()` is a seal at `cur_.applied`, a complete and a
  finish back to back, so the serial and the group paths run one code.

### Rules

1. **Stage 1 treats a copy in a frozen buffer as the segment copy it becomes.** `remove_copy` of
   such a copy records a pending delete in the active buffer naming the frozen buffer by its
   segment id (allocated at its freeze) and the buffer ordinal, flagged as a buffer ordinal, with
   its undo step and its `pending_keys` entry; a docid-only find notes `first_docid_only` as for a
   segment. When that buffer B freezes (freeze number `e_B`), each pending delete goes, by what it
   names:
   - an installed segment: to its deleted set and `deleted_since_`, now, as today;
   - a frozen buffer F not yet installed: onto F's **deferred list**, tagged `e_B`. F installs
     before B (rule 3), and its install applies the list in tag order, each named
     `(segment id, renumber[ordinal])` or dropped when the plan left the document out.

   So every delete naming F is, at any moment, in the active buffer's pending list (renamed at
   F's install) or on F's deferred list, and reaches F's segment before the buffer that superseded
   it installs. This replaces both `apply_pending`'s fence on a delete that names no segment
   (index_flush.hh:99) and `install_flushed`'s scan of every key against the newer buffers
   (index_flush.hh:132-160), which would charge a later entry's delete to an earlier commit. It
   covers every way B can freeze before F installs (D2): the docs cap and `map_bytes` triggers
   (index_buffer.hh:99), a byte rotate while F's build is queued or running, and a seal.
2. **A freeze is decided by the active buffer alone.** `needs_flush`, `fits` and the docs cap read
   the active buffer's bytes, map bytes and records; today `buffered_bytes()`, `map_bytes()` and
   `buffer_size()` sum every buffer (index_buffer.hh:65-77), which equals the active buffer's only
   because no frozen buffer outlives a flush. The frozen buffers' bytes are a counter of their own
   (rule 4). The freezes then fall at the entries where the serial path's flushes fall.
3. **Installs run in freeze order** (Lucene's ticket order): a finished build waits for the builds
   frozen before it.
4. **The memory bound (Lucene's stall).** Let L be `buffer_limit()` and T the largest
   transaction's bytes, as the buffer accounts them: its records and map entries, and a lane
   chunk it opens, charged whole (`next_chunk`: 4 KiB past a lane's first, a 32nd of the lane
   past 128 KiB; at a 4 KiB share T is about L). Before an apply, JC waits while the frozen bytes plus the active buffer's
   bytes are at or above 2L; under the budget's pressure, at or above L. The active buffer
   freezes at L (rule 2), at most T past it, so:
   - **Byte-driven ingest pipelines.** A buffer F1 of L freezes and builds while the next one
     fills; only when that one reaches L too (F1 + F2 = 2L) does JC wait, for F1's install. One
     build overlaps each fill: ingest serializes only when a build is slower than a fill, and then
     JC claims the queued build (the waits, below) rather than idle.
   - **The bound.** Frozen plus active stays below 2L + T per index (today L + T). Under
     pressure, freezes come at a quarter share (`pressure_flush_divisor`) and the stall drops to
     L: up to three frozen quarter-buffers build while the next fills, and the index holds what it
     holds today.
   - **The node.** Every buffered byte stays charged to the budget's permit (`charge()`), which
     never blocks; its pressure makes buffers freeze sooner and tightens the stall to L, so at the
     limit each index is back to today's peak. Builds charge their working memory past the
     capacity, as flushes and merges do (`flush_charge`, index.hh:766-769): 26% of their buffer
     (`flush_working_pct`). Today at most one flush per group runs at once, on JC; now at most one
     per group (JC's claim) plus one per background worker the executor gives builds. The node's
     overshoot above the capacity is then at most `(G + W) x 0.26 x (L + T)` for G busy groups and
     W background workers (`threads - reserve` in workpool), against `G x 0.26 x (L + T)` today:
     a 16-thread pool with one reserve worker adds 15 x 0.26 = 3.9 buffer limits.
5. **Edits are written in seal order, and a later one covers an earlier.** A seal takes the change
   lists (the seal table); an edit writes what its seal took, and a durable edit drops it. A seal
   whose position the durable head already passed completes as nothing (P_H >= P_b holds). So a
   bare `commit()` that meets a group's pending seal never waits for it: it seals at its own
   position, completes, and the group's seal finds the head past it and drops what it took.
6. **No merge publishes between a seal and its complete**, except at a later seal, which makes
   the earlier one stale (rule 5). Merges finished meanwhile publish at the finish, so a sealed
   segment list is the one its edit names.
7. **A published view is a cut.** Installs publish nothing. The finish publishes the seal's cut
   (its segments with their sealed deleted bits, the shares a view already takes,
   index_publish.hh:65-72), whatever the live buffers hold: `publish_point` today publishes only
   with every buffer empty (index_publish.hh:58), which a group applying past P_b rarely is. A
   `refresh()` installs every frozen buffer and publishes the live state. Neither publishes a cut
   older than the view already published. Without this, the finish could publish a segment whose
   copy a post-seal delete removed while the copy that superseded it is still unbuilt, and a
   search would see neither.

### The seal table (D1)

A seal takes the same shares a view takes (`build_view`, index_publish.hh:65; views share
segments, deleted bits, metadata and fields until the owner writes them, index.hh:1340-1345), the
change lists and the scalars. Every field the complete and its durable step read or write:

| Field | Read or written at (index_commit.hh) | Sealed form | The durable step |
|---|---|---|---|
| `cur_` scalars (last_docid, next_segment, applied, applied_term, schema_version, configured, uuid) | `target_scalars` :76-99, `state_now` :170 | copied | - |
| `applied_since_commit_` | revision :79; reset :235; `uncommitted()`, `merge_output_unsynced()` :10 | its value n_P | subtracts n_P |
| `segs_`, the list | `commit_files` :186-198, `figures_now`, `edit_now` :139-150, `state_now` :174 | the segments installed or frozen at the seal (`keep_` shares; frozen ones join at their install) | erases the sealed segments whose sealed dead count is their doc count; the live list keeps the others |
| a segment's `deleted` bits | `entry_of` :119 (added segments, rollover) | `deleted.share()`; for a segment frozen at the seal, its bits at its install after the deferred deletes tagged at or below `e_P` and before the others | - |
| a segment's `dead` | erase :186, `figures_now` :58-70 | copied with the bits | - |
| a segment's figures (`live_figures`) | `figures_now`, `target_scalars`, `edit_now`, `state_now`, `entry_of` | computed at the complete from the sealed bits, dead counts and `deleted_since_` part | writes `ref.live_count`, `ref.live_length` :229-230 for sealed segments only |
| `deleted_since_` | `figures_now` :47-64; cleared :233 | the entries tagged at or below `e_P` (a delete is tagged with its buffer's freeze number) | drops those entries; later ones stay |
| `deletes_dirty` | `prepare_commit` :39, `figures_now` :59; reset :231 | - | clears it on a sealed segment whose live dead count equals its sealed one |
| `unsynced` files | collected :195-198; reset :228 | the sealed segments' files | resets those only |
| `facts_known`, the mapping | `prepare_commit` :34-43, `figures_now` :66 | read on the sealed segments, by their sealed dead counts | - |
| `meta_` values | `edit_now` :151-158, `state_now` :175 | the metadata share (`meta_` is shared until written, as a view's) | - |
| `meta_since_` | `edit_now` :151; cleared :234 | taken whole at the seal; the live set restarts empty | drops the taken set |
| `fields_` | `edit_now` :160-163, `state_now` :176 | its length and the field table's share | - |
| `attributes_owed_` | `edit_now` :129, `state_now` :177; reset :239 | copied | resets it if unchanged since the seal |
| `pending_pin_`, `pending_unpin_`, `drop_pins_` | `target_pins` :102-107; reset :236-238 | copied (pins change only in the one-item form, below) | resets each if unchanged since the seal |
| `m_`, the log (`appender_`, `rollover_owed_`, `log_edits_`, `next_generation_`, `kept_files_`) | the edit, the rollover :202-224, :240 | live: only edits change them, in seal order (rule 5) | as today |

A rollover inside the complete writes `state_now` from the sealed form: the sealed segments and
their entries, `m_.metadata` with the sealed changes, the sealed field prefix and attributes, the
sealed scalars. A complete that throws before its edit is durable (a `space_error` at a bare
commit) puts what the seal took back ahead of the live lists, so the next commit writes it; in the
group, the checkpoint fences as today (group.hh:1247).

The cost: one bit clone per sealed segment that a post-seal delete reaches (`deleted_bits`
clones on its first write when shared, shared-reader D3), and the change lists' tags.

### Build jobs and waits (D4)

**The lane.** Builds post to an executor group of their own per index, opened beside the merges',
the scan runs' and the deletes' (index_merge.hh:112-115), with `executor::open(work_kind::flush)`.
The member is additive: its default calls `open()`, so an executor that does not distinguish
classes runs builds as it runs merges. `work_pool_executor` posts that group's items as
`WorkClass::flush`, which workpool runs ahead of merge turns until a merge ticket has aged past
`merge_age` and keeps off the reserve workers (work_pool.hh:63, :216-241). Its width is the
executor's `per_group`: one build at a time per index under Xapiand's `work_pool_executor(pool, 1)`
(pool.cc:754). Builds take no `rate`: today's flush on JC takes none, and `rate` keeps merges
from starving foreground writes, which a build is.

The arithmetic (CPU-s per 1,000 documents; the profile's merge row for merges; C-wiki's figures in
parentheses apply the same shares to the per-thread total, 0.059):

| Lane | C-logs | C-wiki |
|---|---|---|
| JC after (c) | 0.0117: 85k | 0.0249: 40k (0.0282: 35k) |
| Builds, own group, one at a time | 0.0063: 159k | 0.0271: 37k (0.0308: 32k) |
| Builds sharing the merge group (rejected) | 0.0063 + 0.010: 61k | 0.0271 + 0.015: 24k (22k) |
| Merges, own group | 0.010: 100k | 0.015: 67k |
| The group: JC, and the build lane with JC's claims | 85k (JC) | 38k (both threads: 2 / 0.052) (34k: 2 / 0.059) |

Sharing the merges' group would make the build lane the cap on both corpora; a group of its own
leaves JC the cap on C-logs, and C-wiki's build lane 8% below JC on either figure, where JC's
claims (below) take the excess. A second build per index (`per_group` 2) would lift C-wiki only
to JC's own cap (40k, or 35k): A5 measures one row with it before anything changes.

**Waits.** JC never blocks on the executor. A `WorkGroup::wait` off a worker reaches the pool's
`block_guard` (work_pool.hh:893-897), and Xapiand's guard aborts in Debug on a task scheduler's
thread (sync.cc:48-66), which JC is (`task::blocking_scheduler`, shard_group.h:218-220).

1. **The notifier.** Every build's end fires the index's build notifier (`build_signal::ended`):
   `run_build`'s end wherever it runs, and `drop_builds` for each queued build it fails. It bumps
   the count of ended builds, failed ones included, then calls the group's `build_done`, which
   unparks the chore and wakes a waiting checkpoint under `mu_`.
2. **A checkpoint never claims.** Item 1 takes the seal's `build_job` handles; off the chore the
   checkpoint waits until every one ended, reading their states under `mu_` (no lost wakeup), and
   only then queues item 2 at the chore's back. A later build that ends first wakes it, and it
   waits again. Item 2 installs and commits; entries apply meanwhile. The wait takes no cancel
   token: the serializer stays held until the seal commits, so one seal is pending at most.
3. **JC claims** (queued -> running, the compare-and-swap a worker does) only at rule 4, in the
   one-item form (D199), at `resume()`'s retry of a failed build, and for a synchronous caller.
   For a build running on a worker, JC returns `step::build_wait` with the count it read;
   `drain()` parks unless the count moved meanwhile, and the notifier's `kick()` resumes it. The
   item keeps the front, so no entry applies while it waits.
4. **A synchronous caller** (a bare `refresh()` or `commit()`, a standalone writer at rule 4)
   claims queued builds and waits on a running build's word (`std::atomic::wait`), never through
   `WorkGroup::wait`: no `block_guard`.
5. **Liveness and bounds.** A queued build runs: the executor runs a group's work until the
   group ends (executor.hh:31-37), and the build group ends only in `end_builds`, under the
   close, which holds the checkpoint serializer. A checkpoint's commit latency now includes
   executor queueing (D207): the flush class runs ahead of merges until `merge_age`, and item 2
   then queues behind the ranges delivered meanwhile, which consensus's in-flight bound limits.
   The consensus log lags by one seal build of applies more than before.
6. **Close.** The index's close waits for its build group as it waits for merges
   (`wait_merges`), from the host's close chore; a fence requests the builds' stop and returns,
   and the close waits.

### A failed build (D6)

A build that fails removes its partial segment and spill files and makes the removal durable
(`sync_dir`) before it reports failed, as `write_unsynced` does (index_flush.hh:45-55); a failure
of that removal fences. Its frozen buffer keeps its freeze-time id and identity:

- **ENOSPC.** The install, in freeze order, meets the failure and does not install: in the group
  the install's chore item returns `step::stall`, the stall a `no_space` verdict puts the group
  in, so `stalled()` reports it and nothing installs or applies past it. No entry's verdict
  carries it: the entries in the failed buffer were accepted at their apply, as a serial flush's
  were. The host's `resume()` re-queues the build with the same id and identity; the buffers
  frozen after it (built or not) install after it, so `segs_` stays in id order
  (`commit_files`' fence, index_commit.hh:192-194). A pending seal stays pending; its second item
  is behind the stalled install, and it completes after the retry installs. A bare caller gets
  `space_error`, as today's flush throws, and its next call retries.
- **Any other error** fences, as `flush` does.

The rule "never reused, even after a failure" (index_flush.hh:179, :232) relaxes to "never reused
while a file of that name may exist". That is the rule's reason: `create_exclusive` and an
orphan's inheritance (`inherited_owed_`, index_open.hh:385-386) must never meet a live file of the
same name. A durable removal before the retry gives it, as the open gives it for ids a crash left
unnamed, which replay allocates again today. The retried build's bytes are the failure-free
build's, so the index after a failure and a retry equals the serial run's with no failure.

### Lifecycle of a buffer

| State \ event | entry applied | freeze | build done | build fails | install | read (lookup, `get`) | seal | complete | fence or close | crash |
|---|---|---|---|---|---|---|---|---|---|---|
| active | stage 1 and inversion into it | becomes frozen (number `e`); its pending deletes apply or defer (rule 1) | - | - | - | read | frozen (`e_P`) | - | dropped with the index | lost; replay rebuilds it |
| frozen, queued or running | supersedes name it (rule 1); deferred deletes join its list | a later freeze defers deletes naming it | built | failed, its files durably removed | - | read; the build reads it too | named by the seal if frozen at or before it | - | close: queued ones dropped, running ones awaited; fence: stop requested | its file is an orphan |
| built | as frozen | as frozen | - | - | installed, in freeze order: deferred deletes apply, pending ones rename | read | as frozen | needs it installed | as frozen, its file removed | orphan |
| failed (ENOSPC) | as frozen | as frozen | - | - | the install stalls the group; `resume()` re-queues it, same id | read | as frozen | waits behind the stall | as frozen | orphan, or none once removed |
| installed (a segment) | supersedes are segment pending deletes | its pending deletes apply | - | - | - | read | its bits shared | its edit names it | as any segment | named only once an edit is durable |

What each step bumps and who watches: the freeze bumps the freeze number and the frozen bytes
(rule 4 watches them); a finished build bumps the finished count under the group's `mu_` and
kicks the chore (a parked JC wait watches it); the install drops the frozen bytes and settles the
buffer's reservation; a durable edit moves `manifest().applied_index`, which `commit_at` and
`head_moves()` read.

An orphan is a segment file no durable edit names, the kind a flush and a crash before its
commit leave today; the open inherits it.

### Why the index is the serial one

Stage 1, the inversion and the freeze points are the serial path's, on the same thread, in log
order (rules 1 and 2). Segment ids and identities are allocated at the freeze in freeze order and
kept across a retry, and a build is a function of its frozen buffer, so each segment's bytes are
the serial flush's. Rule 1 puts each delete in the deleted set before the buffer that superseded
it installs, tagged with that buffer's freeze; the seal takes exactly the deletes tagged at or
below its own freeze, which are the ones the serial commit at P_b holds. The seal table makes
every other input of the edit a value at P, and rule 5 writes the edits in order, so the edit at
P_b is the serial commit's at P_b. Two inputs are not functions of the entries in either path, so
the identity test holds them still: merges (off, or published only at commits) and the budget's
pressure (none), which moves freeze points (`pressure_flush_divisor`). Under pressure the index's
documents and their deletes are still the serial ones; only segment boundaries may differ.

### The invariants, one by one

1. **Log order per key**: no decision leaves JC; the frozen buffers stay in every lookup until
   their install, and rule 3 keeps `segs_` in freeze order.
2. **Updates and deletes**: rule 1; a superseded copy leaves search no earlier than the copy that
   superseded it arrives (rules 3 and 7).
3. **Read index and read-your-writes**: `read_applied` still runs on the chore after `applied_`
   reaches the read index, over the active buffer, the frozen ones and the segments. A request's
   commit still returns after its checkpoint published the cut at P_b (rule 7), so a search after
   it sees its documents. A `refresh()` still returns with every applied document searchable: it
   freezes, waits for every build and installs them.
4. **Crash recovery**: nothing becomes durable before the edit, the edit at P_b is the serial one,
   and the rule table's calls keep their order at every site (below). A crash at any step leaves a
   durable head at an earlier edit and orphans; recovery replays the journal above P_H as today.
5. **The commit row**: `commit_group` and the catalog's hook keep their contracts; rule 5 orders a
   bare commit against a pending seal without a wait between them.

### The group's driver

- **flush_owed** (group.hh:1005): the group calls `rotate()` instead of `refresh()`: install what
  is built, freeze when the active buffer is due, queue the build, and wait only under rule 4.
  The entry retries at once. Unlike the `refresh()` it replaces, `rotate()` publishes no view and
  schedules no merge. A publish there is no cut while a frozen buffer is unbuilt (rule 7), and
  publishing finished merges there would put one between a seal and its complete once the
  checkpoint's items run apart (rule 6). Finished merges publish at the chores (`run_chores`)
  and the finish; `maybe_merge()` runs at each checkpoint's `commit()`. A merge of segments
  installed between checkpoints starts at the next checkpoint: no searcher sees them before it
  (rule 7), so search cost is unchanged, and the merge starts at most one checkpoint interval
  later.
- **Installs** run at the chore's next `rotate()` (a `flush_owed` answer), at item 2, or in a
  synchronous caller's `flush()`, in freeze order; the notifier only unparks the chore and wakes a
  waiting checkpoint. Each install site is idempotent: one that finds the buffer installed moves on.
- **A checkpoint** splits into two chore items around the build. Item 1 is `checkpoint_work`'s
  capture of P_b, then the seal at P_b. Item 1 also takes the seal's build handles. The coroutine
  (`checkpoint_held`) waits off the chore until they ended ("Waits"), then queues item 2 at the
  back (mechanisms "Item 2's lifecycle"), which installs them and runs
  `sync_and_commit` (group.hh:1291) unchanged, with `ix_->commit()` replaced by the sealed
  complete: `files_.sync(b.files)`, `commit_at(P_b, ...)` (settles J when the head moves), the
  complete, `settle(I)`, and the finish. Publication and the unlink follow as today. Between the
  two items JC applies entries above P_b.
- **An image install ends every pending seal** (D209). The activation's `install()` replaces
  the content every pending seal describes: it erases each (dropping its share of the old
  segments) and its `clear_buffer()` drops the seal's builds, which fires the notifier. A waiting
  item 2 wakes and finds no seal: no edit, no publication, and the serializer goes. A seal whose
  item 2 a damaged replica refused ends the same way, at the repair's install.
  The install never takes the serializer item 2 holds, so neither waits on the other. Item 2 at
  the chore before the install commits first, and the install then finds no seal.
- **Pins and releases keep one item.** `pin_wanted` (group.hh:1571) is read in item 1. When the
  checkpoint pins (`make_pin`'s two commits) or a release waits for it (`release_pins`, D199),
  item 1 seals, waits for the builds in place and runs item 2's steps and `release_pins` inside
  it, as today: no entry applies between the commit and the release, so a release still keeps the
  head. Item 2 never pins: a flight that starts between the items waits for the next checkpoint's
  one-item form.
- **The rule table** keeps every row: the same calls in the same order at the same sites. Row 1
  (the journal through P_b ahead of strata's head at P_b) holds because entries through P_b were
  in the journal before JC applied them; entries applied after the seal are flushed too, harmlessly.
  Row 2 (strata's commit ahead of the publication) holds because `settle(I)` follows the complete
  and precedes `driver().checkpoint`. The release rows hold because releases run only in the
  one-item form. The catalog row (bare commit, D202) is unchanged.
- A close repeats checkpoints until one covers the commit index, as today; its teardown waits for
  the builds in flight in the chore's form, then the index's close waits for the build group.

### Host API

- **strata::group**: no change. `open`, `propose`, `read_applied`, `checkpoint`, `close`, the
  `application` concept and `loop::durability` keep their signatures and contracts.
- **basic_index**: additive members for the group (`rotate`, `seal`, `complete`, `install_built`,
  the build notifier), behind a group-facing access class, not for hosts. `apply`, `refresh`,
  `commit`, the owed verdicts and their meanings do not change.
- **executor**: `open(work_kind)`, additive, defaulting to `open()`; `work_pool_executor` maps
  `work_kind::flush` to `WorkClass::flush`.

**What a host can observe** (D5). The lead sends this list to Detent's lead before phase 2.

1. **Executor use.** With `options.background` set, every index's segment builds run there, in a
   group of their own per index, flush class, `per_group` wide, without `rate`. A host sizing its
   pool sees builds beside merges and ahead of them. An executor that does not override
   `open(work_kind)` runs them as merge work. Without an executor, builds run inline, as today.
2. **Memory.** An index holds up to 2L + T while builds are in flight (today L + T), L under the
   budget's pressure; the node's overshoot above the budget's capacity grows from
   `G x 0.26 x (L + T)` to `(G + W) x 0.26 x (L + T)` (rule 4). Outside rule 4, for one
   checkpoint's window: copy-on-write copies of the sealed segments' deleted bits, and finished
   merges that rule 6 holds back.
3. **Commit and checkpoint latency.** A group's checkpoint, and so `commit_group` in Xapiand,
   waits for its seal's builds on the workers: its latency includes the executor's flush-class
   queueing (ahead of merges until `merge_age`) and then item 2's place behind the entries
   delivered meanwhile (D207). Entries keep applying during that wait, so the consensus log lags
   by one seal build of applies more than before and `LogFull` comes sooner. A bare commit and
   the catalog's commit hook (merge output, shutdown, bound close, replace) run a queued build on
   the caller's thread and await a running one, at most its remainder.
4. **Bare `refresh()` and `commit()`** from any host thread run the queued builds themselves and
   wait for running ones on the build's word, not on the executor group: no `block_guard` call.
5. **ENOSPC.** A build's ENOSPC surfaces at its install: the group stalls on a chore item
   (`stalled()`), not on the entry whose apply froze the buffer, and `resume()` retries it. A bare
   `refresh()` or `commit()` throws `space_error`, as today.
6. **Searchers.** A checkpoint publishes the cut at P_b, not the entries applied after it; the
   next checkpoint or `refresh()` publishes those. Installs publish nothing.
7. **Close and fence.** A close waits for the index's builds as it waits for merges; a fence
   stops them.
8. **Manifest history.** A group checkpoint whose seal a bare commit covers (the catalog's commit
   hook between its two items) writes no edit of its own: the bare commit's edit holds its state
   (rule 5). The manifest has one generation fewer than today's group writes there; the content
   is the same.

### What Xapiand changes

Nothing is required for the invariants. For A5's end-to-end row two Xapiand changes matter, both
outside strata and owned by Xapiand's quests: `ShardEndpoint::commit` holds the turn across the
checkpoint's wait (shard.cc:471-484), which now waits on a build that no longer occupies JC, so
the turn, not JC, serializes requests (indexing-restructure S5); and the transaction build
(shard_group.cc:338-427), 75% (C-logs) and 70% (C-wiki) of what is left on JC, decodes each
document twice (`Document::unserialize` into a hashed `StrataDocument`, then `append_write` into
owned strings and vectors). Building prospect's document from the entry once, without the hashed
document, is the next JC lever, recorded as Xapiand's follow-up (decode once); it changes neither
the log format nor strata's API. Part of what remains reads the index (`find_key`'s restamp,
`fields()`) and stays on JC; if JC still caps after the decode, an additive, state-independent
prepare hook on the application concept is the candidate, outside this quest.

## Proof plan

Each finding of the design review names the case that proves its fix (in brackets).

- **A2 identity**, `test/parallel_ingest_test.cc`:
  - `identity`: seeded random entry sequences over a small key set (add, replace and delete by key
    and by docid, metadata, field declarations, attributes, repeated keys inside one entry and
    across entries), commits at random entries, and a small buffer share so flush_owed fires
    mid-sequence. Each runs twice: inline builds (the serial path), and a group with a test
    executor that delays and reorders builds by seed and a catalog-style bare commit between a
    seal and its complete. At every commit both directories are equal byte for byte (manifest
    logs and segment files), and both equal main's at the same stream (`test/digest_vs_ref.py`'s
    method, T6). The serial run commits at a seal's entry; at a seal a bare commit covers, it
    flushes there instead (the seal's freeze, with no edit) and commits at the bare commit.
  - `post_seal_writes` [D1]: between a seal and its complete, a rotate deletes from a sealed
    installed segment and from a sealed unbuilt one, sets and removes metadata, declares a field,
    sets attributes; then a rollover forced inside the complete. The edit and the rolled state
    equal the serial run's at P_b; the next commit carries the post-seal changes exactly once.
  - `supersede_frozen` [D2]: B1's build held; B2 frozen by each trigger in turn (the docs cap,
    `map_bytes` at a quarter share, a byte rotate, a seal) and replacing or deleting B1's keys; a
    commit and a search between B1's install and B2's. The search sees exactly one copy of each
    key (rule 7), and the index equals the serial one.
  - Mutants: rule 1 off (the scan restored), the deferred delete applied at B2's freeze (fences)
    or dropped (two copies), rule 2 off (`needs_flush` counts frozen bytes), rule 3 off (install on
    completion), rule 5 off (a stale seal written after a later edit), ids allocated at the build,
    and one per sealed field of the seal table read live (bits, dead counts, metadata, field
    length, attributes, pins, `deleted_since_` cleared whole, `applied_since_commit_` reset,
    `unsynced` reset on every segment). Each FAILs.
- **A3 durability**, faultlab:
  - A crash at every step of the new path (each freeze, a build's writes, after a build, each
    install, the seal, each sync of the complete, the edit's write, the finish), and recovery
    crashed again at each point, in `group_crash_lone_voter`'s oracle; the directory after
    recovery equals the serial run's at the same head.
  - `crash_after_sealed_edit` [D1]: `post_seal_writes`' sequence crashed after the sealed edit;
    replay above P_b gives the serial run's versions, verdicts (conditional writes included) and
    documents.
  - `build_enospc` [D6]: ENOSPC on B1's build with B2 frozen behind it and a seal pending: the
    group stalls, nothing installs past B1, `resume()` retries with B1's id; after it, ids are in
    order and the index equals the failure-free serial run byte for byte. Crash points inside the
    removal and the retry. Mutant: the retry takes a new id (`commit_files` fences).
  - On the new commit path: `refound_mutants.py` (every mutant still killed), and
    `group_refound_test`'s `rule-table`, `checkpoint-cut`, `close-cut`, `running-cut`,
    `release-cut` and `held-cut`, one and two disks. Mutants: the complete without `commit_at`'s
    settle, the finish's release in item 2 (a release after an entry moves the head), the seal not
    copying the live figures.
- **A4 concurrency**:
  - TSan on `group_lifetime` and the identity test with builds on threads, and a stress case where
    reads (`read_applied`, `get`, docid lookups that build `docids`) hit a frozen buffer while its
    build runs (N3).
  - `memory_bound` [D3], by value: with one build held, the next byte-driven freeze proceeds and JC
    applies on; with two held, the next apply waits; the peak of frozen plus active stays below
    2L + T, and below L + T under pressure. Mutants: the stall at L (the one-held case waits), the
    stall off (the peak passes the bound).
  - `xapiand_binding` [D4]: `work_pool_executor(pool, 1)` with a counting `block_guard` shaped as
    Xapiand's, JC on a `task::blocking_scheduler` thread, and a long merge holding every
    background worker: a checkpoint completes within its serial build time plus a margin (JC
    claimed the queued build), and the guard's count stays 0. Then Xapiand's Debug suite with
    `blocking_violations()` at 0. Mutant: JC waits through `WorkGroup::wait` (the guard counts).
  - Mutants: the freeze not draining the last batch (TSan on the build's read), the install off
    the writer.
- **D5** is the lead's: the list above, sent to Detent's lead before phase 2 [D5].
- **A5 measurement**: `bench/group_ingest.cc`, a lone-voter group applying prepared transactions
  from C-logs and C-wiki (converted once from Xapiand's documents), committing every 1,000
  documents and once at the end, with 1, 2, 4 and 8 executor threads (pinned on Linux), reporting
  documents a second and JC's and the build lane's busy shares; Linux and macOS,
  `quiet exclusive`, A/A beside A/B. With `per_group` 1 a group uses at most JC and one build
  worker beside its merges, so the 4 and 8 rows show merges and other groups not slowing it, not
  more speed (N6); one C-wiki row with `per_group` 2 decides whether a second build lane pays.
  Then Xapiand's `load_index` rows on speed-floor's corpora with per-thread CPU. The table shows
  JC no longer the cap or names the next limit; the prediction is the turn, then Xapiand's
  transaction build.

## Phases

1. **The split, inline** (may land early: behavior-preserving). Freeze, build job and install as
   three steps of `flush`, run inline; rule 1 with deferred deletes and freeze numbers; rule 2's
   active-only counters; ids at the freeze; the identity test against main. No thread changes.
2. **Builds off the writer.** `open(work_kind)`, the build group, the claim and the two waits,
   `rotate`, the build notifier, installs as chore items, rule 4, the failed build's retry. TSan,
   `memory_bound`, `xapiand_binding`, the rule 2 and 3 mutants. D5's list goes to Detent first.
3. **The sealed commit.** `seal`, `complete`, `finish` (rules 5, 6 and 7, the seal table); the
   checkpoint's two items and the one-item form for pins and releases; A3's crash points,
   `post_seal_writes`, `crash_after_sealed_edit`, `build_enospc` and the refound cases.
4. **Measurement** (A5), then the Xapiand rows once its commit stops holding the turn across the
   checkpoint's wait.

The complete stays on the chore: its syncs and device flushes (D199) block JC for their latency.
If A5 shows that latency as JC's next limit, moving the complete to the executor is a follow-up
round with its own lifecycle table (it shares `m_` and the log with the finish).
