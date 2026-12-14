# Parallel ingest: segment builds off the writer

The writer (a group's journal-commit chore, or a bare host's thread) applies entries into the
active write buffer. At a freeze the buffer becomes a frozen buffer with a **build job**; the job
writes the buffer's segments on any thread; the writer **installs** them in freeze order. The
design and its rules are in [../design/parallel-ingest.md](../design/parallel-ingest.md); the code
is `include/strata/core/index_flush.hh` (freeze, build, install, `rotate`, `drain_builds`) and
the group's chore in `include/strata/group/group.hh`.

## The three steps

- **Freeze** (`freeze()`, on the writer): applies or defers the buffer's pending deletes (rule 1),
  lists its newest records, takes the next freeze number, its segment ids and identities (in
  freeze order, as the serial flush took them), its bytes (`frozen_bytes_`, rule 4) and its
  storage reservation (`frozen_reserved_`). The buffer stays in `frozen_` and lookups read it.
- **Build** (`run_build()`, static, any thread once claimed): a function of the frozen buffer and
  its job. It writes the segment files unsynced and leaves the job `built`, or removes the partial
  files and leaves it `failed` with the error.
- **Install** (`install_built()`, on the writer, oldest first): the segments join `segs_` in id
  order, the ledger takes their files and the reservation ends, the deletes deferred to the buffer
  apply, and the active buffer's pending deletes naming it are renamed to its segments. An install
  publishes nothing.

## The build job's state word

| State \ event | claim (a worker or a waiter) | build ends | build throws | install | `resume()` / retry | close |
|---|---|---|---|---|---|---|
| queued | running, on the claimer's thread | - | - | - | - | claimed by `drop_builds()`, never run |
| running | refused | built, `notify_all`, the finished count bumps | failed, files removed | - | - | awaited on the word |
| built | refused | - | - | the job leaves with its buffer | - | its files removed |
| failed | refused | - | - | stalls (`rotation::stall`); ENOSPC only, else fence | the writer runs it again with the same ids | as built, no files |

Whoever wins the compare-and-swap from queued to running runs the build. A waiter never waits
through the executor: it claims queued builds itself and waits only for a build a worker runs, on
the job's word (`await_build`, a synchronous caller) or by parking the chore (`step::build_wait`,
the group).

## The writer's two calls

- `rotate()`, at a `flush_owed` answer: installs what is built, freezes the active buffer when it
  was the one due (rule 2), posts its build, and under the memory bound (frozen plus active at 2L,
  L under the budget's pressure) claims queued builds until under it. Answers `ready`, `wait` (a
  worker runs the oldest: park until the finished count moves) or `stall` (a failed build).
- `drain_builds()`, before a checkpoint's capture: every frozen buffer built and installed, with
  the same answers. Without an executor both run the serial flush (`refresh()`).

Neither publishes a view or schedules a merge, as the group's `refresh()` at `flush_owed` did:
views change at the checkpoint's finish (rule 7), merges are scheduled at its `commit()` and
publish there or at the chores (design, "The group's driver").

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
park and kicks the chore. The notifier's handle outlives the index, and the group clears it in its
destructor, so no notify reaches a destroyed group.
