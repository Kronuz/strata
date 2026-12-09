# Changelog

Notable changes to `strata`, newest first. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); the library has no releases, so
entries are dated.

## 2026-12-09

### Changed

- strata's no-loss ordering costs a barrier on one device and nothing in full mode (D199). `strata::group::loop::durability {one_device, full}` names the host's layout; each commit site's journal-before and index-after call is then a device flush on two devices in plain mode (as before), an ordering point (`F_BARRIERFSYNC` on macOS) on one device, and nothing in full mode, whose syncs already flushed. The default is two devices in plain mode, so a host that names nothing pays what it paid. A pin's release no longer moves strata's head: one made with strata applied past its durable head waits, and the next checkpoint releases it right after its commit; a close keeps such a pin in strata's manifest for the next open (docs/mechanisms/group-close.md, "The rule table"; `group_refound_test rule-table`, `release-cut`, `held-cut`).
- strata pins journal 811d0ce, completion 9289796 and faultlab 1704d84 (D198): each plain macOS turn is ordered and the turn log orders a reclaim's rename. With no release flush ahead of a cut, `held-cut` at the coin's end lost the group to the turn log's unordered writes at the earlier pins; `running-cut` now fails such a loss instead of counting it.

## 2026-12-08

### Fixed

- A plain-mode power cut after a checkpoint or a `strata::group::close()` on two devices (the journal's host on one, the group's directory on another) could leave the group refused at its reopen, "the index is older than the journal" or "the journal is older than the index": each drive orders only its own cache. Every strata commit that moves strata's head past its durable one (a checkpoint, a close's or an ordinary one; a pin's release; an install's activation) now flushes the journal's device first, and the directory's device is flushed after a checkpoint's commit and after a learner's complete stage, before it answers validated; a clean close flushes nothing (docs/mechanisms/group-close.md, `group_refound_test close-cut`, `checkpoint-cut`, `release-cut` and `running-cut`, in ctest). `group::flush_around_commits()` is gone: the re-found's close flushes as every close does. A learner's activation now orders strata's install ahead of the stage's removal, the staged manifest's removal ahead of its segments', and the stage marker's removal behind the renames and a damage marker (`IO::order_files_and_directory`): in plain mode a cut could keep the removals and lose the install, reopening the learner below the journal's base (`group_install_test plain`).
- A retired file of a group's set was unlinked as soon as a bundle that omits it published, with that bundle in the journal drive's cache only: a plain power cut that lost the journal's cache restored the earlier bundle, which names the removed file, and the replica reopened damaged. Retired files now go once a journal device flush covers a bundle past their retire (the flush every head-moving commit makes), one checkpoint later and with no flush added (docs/mechanisms/group-close.md, "Every removal and rename"; `group_refound_test retire-cut`). The crash tests now fail on any damaged reopen they do not expect and check the reopened records against a replay (`retire-cut`, `mid-cut`, `kill-cut`, `quarantine-cut` in ctest).
- A group's recovery removed the set files its restored bundle omits with that bundle, after a kill, in the journal drive's cache only: a later plain power cut restored an earlier bundle naming a removed file (damaged). `file_set::recover` takes a `before_first_removal` callback, and the group flushes the journal's device there, only when a removal is due (`group_refound_test kill-cut`, a kill before the retiring checkpoint).
- `mark_damaged` orders the damage marker's reason ahead of its rename and the rename ahead of the caller's next change: in plain mode a cut could keep a damaged index's set-aside renames and lose the marker, and the reopen was refused instead of reinstalling, or keep the marker without its reason (`group_refound_test quarantine-cut`, the reason checked by value).
- The restart of a killed damage marking or re-found skipped the point its first run places after the marker: `mark_damaged` over a marker a killed open left returned with the rename unordered, so a plain cut could keep the reopen's set-aside renames and lose the marker (refused); `refound_finish` left the old group with a killed re-found's marker possibly in the index drive's cache, so a cut could lose both the marker and the old group. `mark_damaged` now places its ordering point and directory sync whether or not the marker was already there, and `refound_finish` syncs the directory and flushes the index's device before it leaves the old group (docs/mechanisms/group-close.md, removals rows 6 and 24; `group_refound_test quarantine-kill-cut`, `refound-kill-cut`, and `held-cut` for a close's release that moves strata's head, in ctest).
- strata's reclaim truncated and removed the files a commit's edit dropped with the edit only synced: in plain mode a cut could keep a removal and lose the edit, and the index reopened damaged ("missing file"). `reclaim_files` now places an ordering point before the round's first truncation or removal, posted deletes included, unless a point since the head that dropped the queue's files (the next edit's or rollover's own) ordered it already, and retention's gate orders the open's inherited head instead of only syncing it (docs/mechanisms/group-close.md, removals rows 16-19; `group_refound_test mid-cut`, `kill-cut`, `release-cut`).

## 2026-11-30

### Added

- The index records the term of the log entry at its applied position: `apply(const transaction&, files::position at, std::uint64_t term = 0)` and `applied_term()`. At a new position, a lower term, or another term at the applied log index, throws `std::invalid_argument`. Install adopts the source generation's term; a standalone or logged index records 0 and refuses another (docs/mechanisms/applied-term.md).
- The manifest log carries an `applied_term` scalar after `applied_count`; the files version is 0x8000'0009. A log of 0x8000'0008 opens with term 0 and rolls over to the new version at its first commit.

### Changed

- `strata::group::open()` refuses a journal that holds no group under an index with state before it creates one (docs/design/journal-binding.md D4): the host's table still holds no group after the refusal, so a retry refuses the same way. Before, the open created the group, and its election could append before the position check refused.
- `strata::group::open()` passes strata's head (P_H and the term of its entry) to consensus's gated `Driver::recover`, which refuses before Start, so a refused journal is never elected into or appended to (D3). Strata's head is H = (P_H, the applied term); the check after Start is gone. An index whose head has term 0 past position 0 (written before the applied term) is refused as predating it, a replacement snapshot owed (`group_journal_behind_test stable`, `leftover-stage`, `predates-term`). The consensus pin moves to deb12f7b.

### Fixed

- A `quorum` proposal placed at an index that still held an earlier term's unapplied placement on the same replica never answered, not even at a fence or close, and its task leaked; each index now keeps every waiter, and the applied entry answers them all (`group_sim_test faults 5` under LeakSanitizer).

## 2026-11-25

### Added

- `strata::group::open()` refuses a group whose recovered log ends before its index's durable head (P_H > E: the journal put back from an earlier copy, a copy of a running data root, a plain-mode power cut on macOS, or a journal that holds no group over an index with state). It throws `group_fenced` naming both positions ("the journal is older than the index") before anything on disk changes; before, the replay skipped every new entry at or below P_H as already applied. E is consensus's `Driver::GroupState::last`, so the consensus pin moves to 6d710cb. The open's three refusals and what each leaves on disk: [docs/mechanisms/group-open.md](docs/mechanisms/group-open.md) (`group_journal_behind_test`).

### Changed

- An install lands the learner's index on its bundle (docs/design/journal-binding.md D5). The leader pins strata's generation at the bundle itself, not at its head: a checkpoint captures, syncs and commits in one chore item and, while a peer awaits an install, that commit is the pin. A leader whose strata is past its latest bundle starts a pinning checkpoint at SnapshotNeeded, and a publication consensus refuses `Busy` during a flight retries after the flight's release. `make_pin` refuses a bundle strata is not at, and the learner's `check_stage` refuses a staged head past its bundle. A learner restarted right after an install no longer finds its index past its log's end (`group_install_bundle_test`, `group_install_test stage-head`).

### Fixed

- A replica repaired by a requested reinstall can checkpoint again: its checkpoints now name consensus's application epoch, which the repair advances (`Driver::reinstall`'s `RepairCompleted`). Before, every later checkpoint was refused `InvalidCheckpoint`, so the replica's log never compacted, and once it led, D5's pinning checkpoints never published (`simulation_group_corruption`, mutant `repair-epoch-dropped`).
