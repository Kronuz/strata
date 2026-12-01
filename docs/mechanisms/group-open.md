# A group's open and its refusals

`strata::group::open()` (`include/strata/group/group.hh`) joins a replica to its consensus group
and recovers it over the index its host lends (the recovery steps are in
[replication-group.md](replication-group.md), Recovery). Three positions decide whether the
replica on disk is one consistent pair of journal and index:

- **P_b**, the recovered bundle's position: the last checkpoint consensus published.
- **P_H**, strata's durable head (`index.applied()` once opened): the last entry strata committed,
  with **T_H**, the term of that entry (`index.applied_term()`, docs/mechanisms/applied-term.md).
- **E**, the recovered log's end: Core's last index inside consensus's gated `driver.recover`,
  after the log's tail is recovered and before Start (docs/design/journal-binding.md, D3 and the
  open's lifecycle). No election, vote or append runs on a refused journal, so every retry
  recovers the same log and refuses the same way.

A sound pair has **P_b <= P_H <= E**. A bundle publishes only after strata committed through it,
and consensus delivers an entry only once the durable commit index covers it, which is persisted
after the entry. Each break of that order refuses the open.

## The three refusals

| Refusal | Order broken | How it arises | Checked | Leaves on disk |
|---|---|---|---|---|
| **Journal older** | P_H > E | the journal put back from an earlier copy, a copy of a running data root, a plain-mode power cut on macOS that lost the log's tail | consensus's recover gate, before Start: the log does not hold H = (P_H, T_H) | every index and volume file byte-equal; the journal as an idle restart leaves it (a closed group's table entry reopens once, Q1) |
| **Journal missing** | no group, P_H > 0 | the journal holds no group (lost, replaced, or a bounded group the journal lost) over an index with state | before `driver.create` (journal-binding.md D4) | every index, volume and journal file byte-equal; no group created |
| **Index older** | P_b > P_H | the index's directory put back from an earlier copy, under a newer journal | consensus's recover gate, before Start: P_H below the log's base (a lost index is P_H = 0); `adopt` keeps P_b > P_H after `resume` as an invariant | every index and volume file byte-equal; the journal as for journal older |

The gate accepts H, and a complete install stage's bundle only above P_H (design check G1). Its
refusal, `recover_refused`, carries the log's base and last; the open names the case:

- P_H past `last`: journal older.
- P_H below the base: index older (put its index back, or reinstall it).
- T_H = 0 at P_H > 0: the index predates the applied term (a build before strata kept it); no log
  entry past base 0 has term 0, so H matches nothing, and a replacement snapshot is owed.
- Otherwise the log holds another term at P_H: another history; the member is replaced (D6).

A journal whose log is damaged is refused earlier still: journal's Store loses a bounded group
inside `driver.recover`, before `adopt` (replication-group.md, A damaged turn log).

The refusals throw `group_fenced`, naming both positions:

```
strata::group: strata's durable head P_H = 5 (term 1) is past the recovered log's end E = 3: the journal is older than the index; base (0, term 0), last 3; put its journal back, or replace this member
strata::group: strata's durable head P_H = 3 (term 0) predates the applied term (the index was written before strata kept it); base (3, term 1), last 3; a replacement snapshot is owed: reinstall it, or replace this member
strata::group: strata's durable head P_H = 0 (term 0) is below the recovered log's base (4, term 1), last 4: the index is older than the journal; put its index back, or reinstall it
```

The open's failure path then fences the group locally, closes its Driver row and leaves the
loop's table, so the same process can open the id again once the right journal or index is back.
Nothing is repaired: replaying from E would place new entries at positions strata already holds,
and strata would skip them as replay.

## What a sound open reads

| Path at open | P_b | P_H | E |
|---|---|---|---|
| clean stop (the close checkpoints through the commit index) | the close's bundle | P_b | at least P_b |
| crash with a tail | the last bundle | at least P_b (a commit whose publish was lost) | at least P_H |
| closed record (a reopen in process, or after a restart) | the close's bundle | at least P_b | the record's last |
| checkpoint plus a tail | the checkpoint's | at least P_b | at least P_H |
| a complete install stage that consensus persisted | the boundary B | the old index's: below B, or at or past it for a requested repair, which keeps its log suffix (core.h `asked_by`); B once activated | at least B |
| a damaged index (quarantined, opened deferred) | any | 0 | any |
| a restart after an install's activation, before the log passed B | B | B: the leader pins strata at the bundle itself (docs/design/journal-binding.md D5), and the learner's `check_stage` refuses a staged head past it | at least B |

An install's activation (`activate_image`) is not checked: the image replaces the index, so the
old P_H says nothing about the new pair; the new one is the bundle's boundary (D5,
`test/group/install_bundle_test.cc`). Tests: `test/group/journal_behind_test.cc` (clean-stop,
crash, missing, stable, leftover-stage, predates-term, sound) and `test/group/lifetime_test.cc` (failed-open, P_b > P_H).
