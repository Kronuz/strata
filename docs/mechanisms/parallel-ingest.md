# Parallel ingest: segment builds off the writer

The writer (a group's journal-commit chore, or a bare host's thread) applies entries into the
active write buffer. At a freeze the buffer becomes a frozen buffer with a **build job**; the job
writes the buffer's segments on any thread; the writer **installs** them in freeze order. The
design and its rules are in [../design/parallel-ingest.md](../design/parallel-ingest.md); the code
is `include/strata/core/index_flush.hh` (freeze, build, install, `rotate`, `drain_builds`),
`include/strata/core/index_commit.hh` (the seal, the sealed edit and the finish) and the group's
chore in `include/strata/group/group.hh`.

## The three steps

- **Freeze** (`freeze()`, on the writer): applies or defers the buffer's pending deletes (rule 1),
  lists its newest records, takes the next freeze number, its segment ids and identities (in
  freeze order, as the serial flush took them), its bytes (`frozen_bytes_`, rule 4) and its
  storage reservation (`frozen_reserved_`). The buffer stays in `frozen_` and lookups read it.
  All or nothing: every allocation comes first, so a throw leaves the buffer active and every
  count as it was, and the retry applies the pending deletes again under the same freeze number.
- **Build** (`run_build()`, static, any thread once claimed): a function of the frozen buffer and
  its job. It writes the segment files unsynced and leaves the job `built`, or removes every name
  of its ids, best effort, and leaves it `failed` with the error. Its segment records are
  `build_owned`: only the build holds them, so a failing build drops them on its worker without the
  lease that every other segment record's drop requires.
- **Install** (`install_built()`, on the writer, oldest first): the segments join `segs_` in id
  order and become owner state (`build_owned` cleared), the ledger takes their files and the
  reservation ends, the deletes deferred to the buffer apply, and the active buffer's pending
  deletes naming it are renamed to its segments. An install publishes nothing.

Pending seals hold shares of live segments' deleted bits (owner state): `close()` and the
destructor drop them under the lease, before the segments.

## The build job's state word

| State \ event | claim (a worker or a waiter) | build ends | build throws | install | `resume()` / retry | close |
|---|---|---|---|---|---|---|
| queued | running, on the claimer's thread | - | - | - | - | claimed by `drop_builds()`, never run: failed, notified, so close's second drop (`clear_buffer`) finds it ended |
| running | refused | built, `notify_all`, the finished count bumps | failed, its names removed (best effort) | - | - | awaited on the word |
| built | refused | - | - | the job leaves with its buffer | - | its files removed |
| failed | refused | - | - | stalls (`rotation::stall`); ENOSPC only, else fence | the writer removes its names, syncs the directory, runs it again with the same ids | as built, no files |

Whoever wins the compare-and-swap from queued to running runs the build. A waiter never waits
through the executor: it claims queued builds itself and waits only for a build a worker runs, on
the job's word (`await_build`, a synchronous caller) or by parking the chore (`step::build_wait`,
the group).

A rerun reuses the freeze's ids, which no other job holds, so any file under those names is the
failed attempt's: a create that failed may leave its name, and a failure after the writes leaves
the files. The rerun removes them all (`clear_attempt()`; a missing name is a success) and makes
the removal durable before the build's exclusive creates.

## The writer's two calls

- `rotate()`, at a `flush_owed` answer: installs what is built, freezes the active buffer when it
  was the one due (rule 2), posts its build, and under the memory bound (frozen plus active at 2L,
  L under the budget's pressure) claims queued builds until under it. Answers `ready`, `wait` (a
  worker runs the oldest: park until the finished count moves) or `stall` (a failed build).
- `drain_builds()`, in a checkpoint's one-item form: every frozen buffer built and installed, with
  the same answers. Without an executor both run the serial flush (`refresh()`).

Neither publishes a view or schedules a merge, as the group's `refresh()` at `flush_owed` did:
views change at the checkpoint's finish (rule 7), merges are scheduled at its `commit()` and
publish there or at the chores (design, "The group's driver").

## The sealed commit

A group's checkpoint is two chore items. Item 1 captures P_b and calls `seal()`: a freeze with a
freeze number of its own (e_P, bumped even when the active buffer is empty) and a `seal_state`
taken from the live state (`seal_state_at()`): the scalars, `applied_since_commit_`, each installed
segment with a share of its deleted bits, its dead count and `deletes_dirty`, the metadata map
when a key changed, the field table's length (its prefix never changes), attributes and pins.
Entries apply above P_b. Item 2, queued once the seal's builds ended, settles them (`settle_builds(false, e_P)`:
the workers ran them, "Item 2's lifecycle") and calls `commit_sealed(e_P)` through `sync_and_commit`, which writes the edit from
the seal and finishes: the cut at P_b published (`build_cut_view`), merges finished meanwhile
published, views freed, files retained and reclaimed. A pin or a release waiting for a commit
keeps the one-item form: builds drained, `commit()`, the pin or releases, no apply between.

The change lists carry tags. A delete carries the freeze number of the buffer whose freeze
applied it (a deferred one, of the buffer that deferred it); a metadata key, the freeze to come
when it last changed (`freezes_ + 1`). An edit takes the deletes tagged at or below its seal's
number and every changed key, its sealed value against the head's (a key changed only after the
seal holds the head's value there); its durable step drops the deletes and the keys tagged at or
below the seal's number; `applied_since_commit_` loses the seal's count; pins and
attributes reset only when unchanged since the seal. A frozen buffer's install hands its segments
to every pending seal at or after its freeze, with the bits as they stand after the deferred
deletes tagged at or below that seal's number.

A bare `commit()` flushes, takes `snapshot(freezes_ + 1)` and writes its edit at once: the same
code, nothing between. Its edit covers every pending seal (rule 5): each seal records `edits_`,
the count of durable edits, and `commit_sealed()` of a seal with an older count writes nothing.

| Seal \ event | install of a buffer frozen at or before it | apply above P | bare commit's edit | `commit_sealed` | throw before the edit is durable | fence or close |
|---|---|---|---|---|---|---|
| pending | its segments join with their bits at the seal's tag | changes tag above e_P; no merge publishes (rule 6) | the seal goes stale | its edit, then the finish; the seal ends | the seal stays pending, first in line | stays with the index, which is gone |
| stale | as pending | as pending | - | nothing written; merges may publish; the seal ends | - | as pending |

## Item 2's lifecycle

Item 1 seals and takes the seal's `build_job` handles (`seal_builds(ix, e_P)`, on the chore).
Off the chore, `checkpoint_held` waits in `seal_built`: it reads the handles' states under the
group's `mu_` and suspends (`seal_waiter_`); `build_done`, the build notifier, takes `mu_` after
the build stored its state, so no end is lost. The notifier fires at every build's end:
`run_build`'s end, wherever it runs (a worker, or the writer at rule 4, the one-item form,
resume's retry or a synchronous caller), and `drop_builds` for each queued build it fails. A
woken wait reads the handles again and waits again until every one ended, built or failed. The
notifier runs on the thread that ended the build, so it reaches the checkpoint's scheduler and
the chore only through task's cross-thread entry, `post_call` (`strata::wake`, and `kick()`'s
`strata::spawn_from_any`): an `inline_scheduler`'s `post` belongs to the thread that drives it. A
scheduler with no `post_call` takes `post` from any thread; a heavy reference posts to its heavy
lane. Both reach the scheduler in one hop, so on its own thread they take a `post`'s place in its
order and the chore's schedule is a spawn's (a second hop shifts every chore's drain by a turn;
`spawn_from_any_test`, mutants kick-two-hops and spawn-two-hops). Then
it queues item 2 at the chore's back, behind the ranges queued meanwhile. Item 2 calls
`settle_seal(ix, e_P)`: it installs what is built in freeze order (a no-op for buffers a range's
`rotate()` or a synchronous `flush()` installed first), and its claim loop finds nothing queued.
The wait takes no cancel token: the serializer (`checkpoints_`) stays held until the seal
commits, so one seal is pending at most; a cancel reaches only the publication.
An image install (`activate_image` -> `adopt` -> `install()`) ends every pending seal (D209):
`install()` erases them, their share of the replaced segments dropped, and its `clear_buffer()`
drops the seals' builds, which fires the notifier. Item 2 checks first: with no seal pending at
e_P (`seal_void`) it commits nothing, and the checkpoint answers the image's position, publishing
no bundle. That one rule also ends a seal whose item 2 never runs: a damaged replica refuses item
2 (`refuse_damaged`: `replica_damaged`) and leaves its seal pending, and the repair's install
erases it, so rule 6 holds back merge publication only until the repair. The install runs on the
chore and never takes `checkpoints_`; item 2 already at the chore ahead of it commits, and the
install then finds no seal. Every seal the group holds is at or below the image (consensus
installs only past the replica's applied index), so `install()` ends all.
Without an executor item 1 takes no handles: nothing else runs a queued build, so item 2 queues
at once and runs the seal's builds itself, the serial path.

| Item 2 \ event | a later buffer's build ends first | the seal's build ends on a worker | the seal's build ends on JC | the seal's build fails | entry applied, freeze above e_P | cancel | fence | damage | close | `drop_builds` | image install (D209) | power cut |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| waiting (handles queued or running; item 2 not queued) | woken, seal not ended: reads, waits again (later-first) | ended: item 2 queued (checkpoint) | rule 4 or a synchronous caller ran it; `run_build`'s end wakes the wait (seal-on-jc) | ended: item 2 queued | applies; changes tag above e_P; rotate freezes, posts, installs the seal's built buffers first; rule 4 at 2L claims queued builds oldest first | ignored: waits on (cancel) | the workers keep building; the wait ends within one build (fence) | the workers keep building; the wait ends within one build, item 2 queues and is refused (as queued) | waits for `checkpoints_` behind this checkpoint (close) | under close or an install's `clear_buffer`: fails queued builds and fires the notifier: the wait ends | erases the seal; its `drop_builds` fails the queued builds, awaits a running one and fires the notifier: item 2 queued, finds no seal, no edit, no publication (install-seal waiting) | durable: the last commit; the seal is memory only (crash past-seal) |
| woken, seal not ended | - | as waiting | as waiting | as waiting | as waiting | as waiting | as waiting | as waiting | as waiting | as waiting | as waiting | as waiting |
| queued (at the back) | the count moves; nothing else | - | - | - | runs ahead of it | the publication answers it | dropped by `push` or the queue: `group_fenced` (fence) | `refuse_damaged`: `replica_damaged`, the seal left pending; the repair's install erases it, and merges publish from the next commit (seal-damage, install-orphan) | as waiting | as waiting | ahead of item 2 (it queued while item 2 waited): erases the seal, drops the built buffers; item 2 as waiting (install-seal built); behind it: as running | as waiting |
| running: `settle_seal` installs, `sync_and_commit(b, e_P)` | - | - | - | `stall` (reported); `resume()` retries on the writer, the item repeats | - | - | the running item stays and finishes | a throw on damaged bytes marks it | as waiting | - | queued behind it on the chore: item 2 commits, the install finds no seal | the edit is durable or not (D1): before the seal, or at it (crash past-seal) |
| done (committed, or covered by a bare commit: rule 5) | - | - | - | - | - | publication honors the token | - | - | - | - | no seal pending: the install as before | at the seal |

Each cell names its test: `group_build_wait_test MODE` (checkpoint, close, later-first,
seal-on-jc, cancel, fence; `inline checkpoint` and `inline after-park` with loop and chore on
`inline_scheduler`s, under TSan), `group_install_bundle_test seal` (the image-install column),
`seal-damage` (the damage column: the wait, item 2 refused, the repair, a merge published at the
next checkpoint), `parallel_ingest_crash_test install-orphan` (the same at the index) or
`parallel_ingest_crash_test past-seal` and `install-seal` (waiting, built: a cut at each mutation
from the install through the next commit reads the state before the seal, the image, or the image
and the next commit); installs in either order
are `parallel_ingest_crash_test past-seal` (a range's rotate installs the seal's buffers before
item 2) and checkpoint (item 2 installs them). Mutants: item2-claims (no wait: item 2 runs the
seal's queued build on JC), item2-commits-void (item 2 commits a void seal and publishes its
bundle, older than the image), wait-any-build (the wait ends at any build's end, as
`builds_finished` moving), wait-cancels, notifier-in-task (the notifier fires only from the
worker's task), wake-posts and kick-spawns (a build's end posts to an `inline_scheduler` from the
builder's thread, TSan), install-leaves-seal (the install keeps a seal whose item 2 never runs),
drop-no-notify (`drop_builds` fails the seal's builds without firing the notifier).

What holds durability in each cell: the seal's state is cut at P_b (`seal_state`, deletes and
keys tagged at or below e_P); a frozen buffer's segments stay `build_owned` until their install;
freeze is all or nothing; the writer's lease covers every install and the commit; entries applied
past P_b are in the journal before they apply (rule-table row 1), so a cut before the sealed edit
replays them. The bounds: memory, rule 4 (frozen plus active under 2L, L under the budget's
pressure), plus one window's copy-on-write bits of the sealed segments and merges rule 6 holds;
the log, one seal build of applies more than before (consensus answers `LogFull` until the
checkpoint publishes); JC's wait at item 2, none.

The places the writer runs a build a worker was meant to take, each kept:

1. `rotate()` under rule 4: the memory bound.
2. `drain_builds()` in the one-item form (a pin or a release, D199): nothing may apply between
   its commit and the pin, so the chore waits anyway; running a queued build shortens the wait.
3. `flush()` (`commit()`, `refresh()`, a catalog's bare commit, the close's flush): a synchronous
   caller waits for every build; running a queued one shortens it.
4. `settle_builds`' retry after `resume()`: the failed build reruns with the freeze's ids, once.

Not sites: item 2 (its builds ended before it queues), `drop_builds()` (claims to fail, runs
none), `freeze()` and `seal()` (post only).

## Calls from inside a build

A build marks its thread, and each of its runs' threads, with the index's build signal
(`build_mark`, a thread-local the index's moves keep valid). From a marked thread, `close()`,
`clear_buffer()`, `flush()` (so `refresh()` and `commit()`), `rotate()`, `drain_builds()` and
`install_built()` throw `std::logic_error` before they change or wait for anything: each would
wait for the build it runs in. From the writer, `close()` waits for a worker's running build
(`drop_builds()`), then removes its files.

## The group's park

The chore item that got `wait` returns `step::build_wait` after reading the finished count
(`note_builds()`); `drain()` parks the chore only if the count has not moved since. A build's
posted work bumps the count, then calls the notifier under its mutex; the notifier clears the
park and kicks the chore. The notifier's handle outlives the index; the group clears it and drops
the handle at its tear-down, once its chore is idle (and again in its destructor, for a group never
opened), so no notify reaches a closed group and a closed group holds no build state.
