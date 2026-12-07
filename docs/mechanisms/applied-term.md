# The applied term

The index records, with its applied position, the term of the replicated log's entry at that
position (contract `strata:applied-term`, docs/design/journal-binding.md D1). In a Raft log,
(index, term) names one entry and, by log matching, its whole prefix, so a group's open can ask
whether the recovered journal holds the index's head, not only whether it reaches past it.

## API

- `apply(const transaction&, files::position at, std::uint64_t term = 0)`: `term` is the term of
  the log entry at `at`. When `at` moves the position, the term moves with it, whatever the
  verdict (a rejected or empty transaction moves both). A replay at or below the applied
  position is skipped and keeps both.
- `applied_term()`: the term recorded with `applied()`; the head's is `manifest().applied_term`.
- `std::invalid_argument`, thrown before anything changes, refuses at a new position a term below
  the applied one (a log's terms never decrease along its indexes) and another term at the applied
  log index (`{i, 1}` then `{i, 2}`: one entry has one term). The two-argument call is term 0, so
  it refuses above a termed head.
- A standalone index (no position) and a logged index (its own turn log) record term 0 and refuse
  any other, so a logged index's turn-log replay, which moves the position without a term, never
  meets a recorded one.

## Where it is written

One path writes the manifest log: `commit_files()` takes every scalar from the writer's
`cur_` (`target_scalars`), and `cur_.applied` and `cur_.applied_term` change together in each of
the three places that set the position:

| Path | Sets | Same edit? |
|---|---|---|
| `apply(t, at, term)` | `cur_.applied = at`, `cur_.applied_term = term` | the next commit's edit, or its rollover snapshot, carries both |
| `install(source, g)` | the source generation's `applied_index`, `applied_count`, `applied_term` | the install's own rollover snapshot |
| `open()` | the head's three scalars | nothing written |

A merge, flush, checkpoint or release commits through the same `commit_files()` and changes
neither. The edit carries a scalar only when it differs from the head, so a commit that moves the
position within one term writes `applied_index` (or `applied_count`) alone, and a term change
writes `applied_term` too, in the same record. The log's crash model is the record's: a crash
leaves the edit whole or absent (journal's framing), so no recovery reads one entry's position
with another's term.

A checkpoint at a NoOp (the group's capture, journal-binding.md W2) applies an empty transaction
at that position with the NoOp's term, so its pair names the NoOp.

## The record

`applied_term` is the manifest log's scalar after `applied_count` (bit 5 of an edit's scalar mask),
so the files version moves: `files::pre_freeze` 0x8000'0009. A log of 0x8000'0008
(`files::pre_term_version`) still reads: its snapshot has fourteen scalars and its edits' masks
widen past `applied_count` (`log_detail::scalar_mask`), so its index opens with term 0. Its open
owes a rollover (`log_read::version`), so the first commit writes a snapshot of this version
instead of appending an edit the old log's readers would misplace. Any other version is
`unsupported_index`, as before.

## Proof

- `test/manifest_log_test.cc`: the layout (bit 5, the scalar's place); fixtures regenerated with a
  term in the snapshot and a term change in the scalars edit; `pre-term`, the previous fixtures
  under `test/fixtures/manifest_log/pre-term`, read as 0x8000'0008 with term 0 and every other
  scalar in place, a 15th mask bit refused there, 0x8000'0007 refused.
- `test/index_test.cc` (`applied_term_cases`): commit and reopen; one scalar per term change and
  none for an unchanged term; an empty transaction at a NoOp's position; a skipped replay; a lower
  term and another term at one log index refused; a standalone and a logged index at 0, a term
  refused on each; a crash at each commit step (sync, directory sync, rename, create, write; append
  and rollover, each asserted to reach both pairs) opens one of the two pairs whole; a merge keeps the
  term; an install adopts the source's, lower or 0 included; a pre-term log opens at 0 and rolls
  over at its first commit. `test/index_applied_term_mutants.py` breaks each claim; each is killed.
