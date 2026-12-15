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
Entries apply above P_b. Item 2 settles the seal's builds (`settle_builds(false, e_P, false)`:
the workers run them, "Item 2's lifecycle") and calls `commit_sealed(e_P)` through `sync_and_commit`, which writes the edit from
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

Item 2 never runs a build while an executor exists (`settle_seal(ix, e_P, false)`): a seal's
queued or running build answers `wait`, the item answers `seal_wait` and keeps the chore's
front, and `drain()` runs the range behind it instead (`work::range`), until a build ends after
the count the item read (`sealing_seen_`); then the item runs again. Calls and notices behind it
(pins, releases, installs, reads) wait for it, as they did. Without an executor the item runs
the seal's builds itself, the serial path.

| Item 2 \ event | a build ends | a range behind applies | a call or notice behind | the next checkpoint | close | the seal's build fails | fence or damage | power cut |
|---|---|---|---|---|---|---|---|---|
| queued (behind the ranges ahead of it) | the count moves; nothing else | applies first, as any range ahead | waits its turn | cannot start: `checkpoints_` is held until publication | waits for `checkpoints_` | a range's `rotate()` stalls on it once it is the front | dropped with the queue: the checkpoint throws | durable: the last commit; the seal is memory only |
| running (front): installs the seal's built buffers in freeze order | read after the count (`note_builds`): no lost wakeup | - | - | - | - | `stall` (reported); `resume()` retries on the writer | the running item stays (`running_item_`) | as queued |
| seal_wait (front, `sealing_`) | the notifier bumps the count and kicks; `drain()` sees it moved and runs the item at the front | runs past it: changes tagged above e_P; `rotate()` installs in freeze order (the seal's first), freezes, posts; rule 4 at 2L claims queued builds oldest first, the seal's included | waits behind it | as queued | as queued; its checkpoints follow once this one publishes | as running, at the build's end | fence: `sealing_` cleared, the queue but the running item dropped; damage: the item is refused at the front, no range passes | as queued: recovery replays the journal above the last commit |
| committing (ready): `sync_and_commit(b, e_P)` | - | - | - | - | - | - | as running | the edit is durable or not (D1): before the seal, or at it |

What holds durability in each cell: the seal's state is cut at P_b (`seal_state`, deletes and
keys tagged at or below e_P); a frozen buffer's segments stay `build_owned` until their install;
freeze is all or nothing; the writer's lease covers every install and the commit; entries applied
past P_b are in the journal before they apply (rule-table row 1), so a cut before the sealed edit
replays them. The bounds: memory, rule 4 (frozen plus active under 2L, L under the budget's
pressure); the log, consensus's `LogFull` refusal until the checkpoint publishes; JC's wait,
none (it applies ranges or idles with nothing queued); the calls behind it, the seal's builds.

The other places the writer runs a build a worker was meant to take, each kept:

1. `rotate()` under rule 4: the memory bound.
2. `drain_builds()` in the one-item form (a pin or a release, D199): nothing may apply between
   its commit and the pin, so the chore waits anyway; running a queued build shortens the wait.
3. `flush()` (`commit()`, `refresh()`, a catalog's bare commit, the close's flush): a synchronous
   caller waits for every build; running a queued one shortens it.
4. `settle_builds`' retry after `resume()`: the failed build reruns with the freeze's ids, once.
5. `drop_builds()` at close claims queued builds to fail them; it runs none.
6. `freeze()` and `seal()` post builds and claim none.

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
