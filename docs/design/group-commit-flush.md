# Group commit: concurrent checkpoints share one

Status: design, under review (quest group-commit-flush, T1). Callers of a group's `checkpoint()`
that queue while another checkpoint runs are answered by one next checkpoint, not one each. No
byte on disk changes: the checkpoint that runs is today's, flush for flush.

## Why

A Xapiand restore request ends in a commit, and an open group's commit is a checkpoint
(Xapiand:090f245e5 `src/server/search_views.cc:2344`, `src/database/shard.cc:637`, `:669`). Each
checkpoint pays two device flushes in `sync_and_commit`, `F_FULLFSYNC` on macOS. In the profile
behind indexing-restructure's "What the turn holds after T3" (job 261223-033350-0782d5,
`.scratch/xapiand/indexing-throughput/prof-t3/logs/sample.txt:22733-22740`, C-logs, 7,006 samples
of wall, 200 requests):

| Site | Call | Samples | Share of wall |
|---|---|---|---|
| `commit_at` -> `settle_journal` (group.hh:1542, :1558), before the commit | `flush_device` on the journal host's IO | 766 | 10.9% |
| `settle(files_.io())` (group.hh:1530), after the commit | `flush_device` on the group's directory | 219 | 3.1% |
| the commit's own ordering points (`commit_files`) | `F_BARRIERFSYNC`, `fsync` | 57 | 0.8% |

The two flushes are the 14.0% row, an upper bound of 1.16x. The rule table (group-close.md, D199)
issues them on two devices in plain mode, Xapiand's layout (it names no `loop::durability`).

The log's own sync already batches. The turn driver writes every record staged before a turn
with one data barrier, and records staged while a turn is in flight wait for the next turn
(journal:811d0cec `include/journal/turn_driver.h:23-28`, one turn at a time at `:511`, the loop at
`:363-380`). On macOS plain that barrier is `F_BARRIERFSYNC` (completion:92897966
`include/completion/posix_sync.h:74-78`): the perf doc's "log's `F_FULLFSYNC` (completion queue)"
row, 5.2%, is a barrier (`sample.txt:22894-22895`, `SyncCalls::barrier`). Nothing changes there;
this design gives checkpoints the turn's shape.

## D1. The unit shared is the whole checkpoint

A group's flushes are bound to its commit at P_b: the journal's device before it, so strata's
head never passes the flushed log (D197), and the index's device after it, before the publication
moves the journal's base (group-close.md, "Two devices"). One group never has two flushes in
flight: `checkpoints_` serializes checkpoints (group.hh:438-441) and the flushes run on its chore.
So the only way to share a flush inside a group is to share the checkpoint: one capture, one
`sync_and_commit`, one publication, answering every caller it covers.

Alternatives:

- **A flush combiner on the IO** (a `flush_device` that began after the call covers it): within
  one group it shares nothing, since no two of its flushes overlap. Across groups on one host IO it
  would share `settle_journal`; that is Q4, not this quest.
- **Naming one device** (D199's barrier for each flush, 6.4 against 21.8 ms per checkpoint in
  group-close.md's table): the host's layout call, and it weakens what a plain two-device
  checkpoint makes durable (ordered, not flushed). Not ours to make.
- **Others.** Lucene's `IndexWriter.commit` serializes on `commitLock`; Tantivy's
  `IndexWriter::commit` takes `&mut self`. Neither shares a commit among callers. PostgreSQL's
  `XLogFlush` does: after taking `WALWriteLock` it rechecks whether a flush that ran meanwhile
  covers it. D3 is that recheck.

## D2. Who is covered: a checkpoint that began after the call

**Rule.** A `checkpoint()` call is answered by the first checkpoint that began after the call. It
never takes the answer of one already running at the call. Everything applied before the call is
in that checkpoint's bundle (its capture, on the chore, comes after the call), and both its
flushes begin after its capture, so every acknowledgement follows a flush that began after its
writes. The caller's contract is today's: what was applied before the call is behind the bundle
it answers (Xapiand reads its counts before calling, shard_group.cc:873-876).

A caller arriving while n runs waits for n + 1 with every caller arriving before n + 1 begins;
the first to take the serializer runs it, the rest take its answer.

Alternative, **the position rule**: join the running checkpoint when its P_b already reaches the
caller's applied position (Xapiand's `CommitFlight` join, shard.cc:608-622). It satisfies the same
ordering rule and shares more, but it joins a running checkpoint, which this quest rules out, and
Xapiand already applies it above strata. Q3 asks whether strata takes it and Xapiand drops its own.

## D3. The mechanism: two numbers and one answer

Three fields beside `checkpoints_`, under the group's `mu_`: `started_`, `ended_` (checkpoints
begun and ended by `checkpoint()`) and `answer_`, the last ended one's `CheckpointPublished` or
exception.

```
checkpoint(token):
    ticket = started_                      # under mu_; the caller's applies precede it
    serial = co_await checkpoints_.lock()
    if ended_ > ticket and answer_ is shared: return or rethrow answer_
    n = ++started_                         # under mu_, before the capture is queued
    answer_ = checkpoint_held(token)       # today's body, unchanged
    ended_ = n
```

`mu_` orders the ticket against the increment: a ticket read before the increment happens before
it, and the capture is queued after it, so an answer taken from n is one whose capture followed
the call. The serializer need not be fair: a late waiter finds a still later checkpoint ended,
which covers it too.

| Checkpoint n \ event | a call arrives | n's capture | n's flush fails | n publishes | n's runner cancelled | a close takes the serializer |
|---|---|---|---|---|---|---|
| not begun (idle) | ticket = ended_; runs it | - | - | - | - | the call waits behind the close |
| running | ticket = n; waits for n + 1 | after every ticket below n | fence, then n's error is the answer | the answer | not shared: the next waiter runs n + 1 | queued behind n |
| ended | a waiter with ticket < n takes n's answer; ticket = n runs n + 1 | - | - | - | - | after the teardown a waiter's own run answers `closed`, as today |

## D4. Failure and cancellation

A failed checkpoint fences the group and rethrows (group.hh:1462-1464). Its exception is the answer
for every caller it covered: each rethrows the same `exception_ptr`, with its text. Callers that
arrived during it run the next one and meet the fence (`group_fenced`), as each would today.
Every other outcome is shared too (not fresh, voided by an image (D209), `Busy`, `closed`,
`length_error`): each is what a covered caller would meet running after it. One is not: a cancel of the
runner's token ends only the runner's wait (the token reaches only the publication, group.hh:1455-1456),
so a cancelled answer is not shared and the next waiter runs its own checkpoint.

## D5. What stays as it is

- **The checkpoint's body.** `checkpoint_work`, `complete_work`, `sync_and_commit` and its
  `commit_at` are untouched: the same sequence of syncs, flushes and records, in both forms (the
  one-item form for a pin or a release, D199; the sealed two-item form, parallel-ingest.md "Item
  2's lifecycle"). One seal is pending at most, since the serializer still runs one at a time.
- **The index's edits.** `commit_sealed`'s rule 5 (a later bare edit covers the seal), the catalog
  hook's bare commits and `release_pins` commit outside `checkpoint()` and share nothing.
- **The close** holds `checkpoints_` and calls `checkpoint_held` directly (group.hh:478); its
  checkpoints are not counted, so no caller takes a close's answer.

## Crash points and their tests

Sharing changes who is acknowledged, not what is written: the cut points are the checkpoint's. `group_commit_flush_test` (test/group, faultlab's two-disk faultfs as `refound_test
checkpoint-cut` uses it), three callers with entries of their own, plain and full, one and two
disks, a cut at every mutation from checkpoint n's capture through n + 1's publication:

| Point | On disk | Oracle |
|---|---|---|
| C1 after n's capture, before the files' syncs | nothing new | no caller acknowledged by n + 1 |
| C2 after the syncs, before the journal flush | the bundle's files | as C1 |
| C3 after the journal flush, before the edit | the log through P_b(n) | as C1 |
| C4 after the edit, before the index flush | strata at P_b(n) | as C1 |
| C5 after the index flush, before the publication | as C4, flushed | as C1 |
| C6 after the publication, before the callers resume | the journal's base at P_b(n) | n's callers have their documents at reopen |
| C1-C6 of n + 1 | as above | every caller acknowledged before the cut has its documents at reopen |

Mutant `join-running` (`ended_ >= ticket`): a caller whose entry applies after n's journal flush
and who calls during n takes n's answer; a cut losing the journal drive's cache loses an
acknowledged entry. It is A2's `--fails-without`. Value tests beside it:

- `share`: three callers queued during n, each with its own entries, make one more checkpoint:
  2 device flushes on two plain disks, not 6 (counted as `rule-table` counts them).
- `fanout` (A3): faultfs fails n + 1's journal flush; every covered caller rethrows its text, and
  a caller arriving during n + 1 gets `group_fenced`. Mutant `fanout-first`: only the runner fails.
- `cancel`: n + 1's runner cancelled at its publication; the next waiter runs n + 2 and publishes.
- `threads` (TSan): callers on four threads against an `inline_scheduler` loop.

## Expected gain and how A4 measures it

Per request the flushes drop from 2 to 2/k, k the callers one checkpoint answers. Two things bound
k on C-logs today:

1. Xapiand's commit holds the shard's turn across the checkpoint (shard.cc:624, :637), and writes
   take the turn: no second commit of the shard reaches strata while one runs, so k = 1 and this
   quest alone moves nothing there (Q1).
2. The flushes run on the group's chore (`call_work::run` on JC02, `sample.txt:22733`), so applies
   wait for the one that runs; sharing removes flushes, not that wait (Q2).

The flushes are waits, not CPU, so CPU per document should not move; the gain is docs/s and
latency. A4:

- **strata.** `test/group/ingest_bench.sh` measures CPU on in-memory faultfs (ingest_bench.cc:6),
  which hides every flush. T2 adds K concurrent committers (each calls `checkpoint()` after its own
  acknowledged documents) and a run on a real directory, and prints device flushes per call
  (`counted_io`, counted_io.hh:203). Rows: K = 1, 2, 4, main against the branch head and A/A,
  exclusive, on APFS; flushes per call by value (2.0 before; about 2/K after), docs/s, CPU per
  document, checkpoint p50 and p99.
- **Xapiand.** C-logs and C-wiki restore at the pinned strata with `prof.sh`'s load method (T3's),
  before and after at named commits, exclusive, with an A/A. With Q1 unresolved the expected
  result is the A/A's spread; it is reported as measured.

## Open questions

- **Q1 (lead).** The Xapiand half of A4 shows a gain only once Xapiand's commit releases the turn
  before `checkpoint()` (its `CommitFlight` join, shard.cc:608-622, still covers the running one).
  Options: (a) a Xapiand step after T2 lands, in indexing-throughput or a pin quest, A4's Xapiand
  rows measured there; (b) A4 measures Xapiand as is and records no change; (c) widen this quest
  to Xapiand. Recommended: (a), with (b)'s rows kept as the before.
- **Q2 (owner).** Move the two flushes off the chore (a device-flush primitive in completion, or a
  worker), so applies run during them. It removes the wait D2 cannot. A follow-up quest.
- **Q3 (owner).** Strata takes the position rule (D2's alternative) and Xapiand deletes
  `CommitFlight`, one join in one place. Recommended once T2's rule is proven.
- **Q4 (owner).** A host-level combiner for `settle_journal` across a loop's groups (the
  many-indexes workload pays one journal flush per group per checkpoint). A follow-up quest.

## First steps (T2)

1. `docs/mechanisms/group-commit-flush.md` with D3's table as the lifecycle table.
2. D3 in `checkpoint()` (group.hh:438), the fields beside `checkpoints_` (group.hh:2311).
3. The tests above with both mutants, and A2/A3 jobs.
4. The bench's committers, real-directory mode and flush counts; then A4 and
   `docs/perf/group-commit-flush.md`.
