# Merges settle at the stop

A close or an open of a strata index leaves no merge's output unpublished and no file that no kept
generation names. Before this, a merge that finished just before a host's shutdown left its output on
disk, named by no generation, and the head kept the merge's sources; a reopen scheduled the same merge
again, and a process that only reads never freed either file (Xapiand's
`docs/perf/retired-segments-linger.md`).

## What a close publishes

The catalog's shutdown close settles merges as the sweep's close does (`catalog_transitions.hh`,
`run_close`):

1. `check_in()` publishes the merges that finished, before the close takes the lease.
2. Writes not yet committed commit, as before.
3. `commit_merge_output` commits a published merge's output that no commit has synced yet: a
   commit with no new revision (C25).
4. `close()` ends the rest (`end_merges`, `index_merge.hh`). Queued merges are dropped. A running
   merge stops at its next checkpoint and removes its partial file. A merge that finished after the
   check-in is never published: its output is removed, as a cancelled merge's file is. The
   destructor does the same.

The stop never waits for a merge: a merge still running at the shutdown leaves its sources as the
head and no file.

## What an open removes

After recovery, the open checks whether every strata file on record is one the head names: the
head's segments and the log holding it. When that holds, the open does nothing more: no log read, no
sync. Otherwise it runs a retention round (`retain()`: the head, its pins and the
`retained_predecessors` generations before it) and reclaims everything the round queues
(`index_open.hh`, `recover`). It does not wait for a commit, `reclaim()` or a drain. A retention
round blocked by a kept generation it cannot read removes nothing and stays owed.

## Why it is safe

- A merge output that a close removes was never in any manifest: no generation names it.
- The open removes only what no kept generation names. A file that only an earlier generation names
  leaves after the head's ordering point (`sync_inherited`, D4), so a power loss cannot bring back a
  generation that names a removed file. An open over a directory the head names whole still issues
  no sync (D60c); an open that has a file to remove pays one ordering point. A failed ordering point
  fences the open, which removes nothing; the next open pays it again.

## Tests

`test/merges_settle_test.cc`: the shutdown publishes and commits a finished merge; `close()` and the
destructor remove a finished merge's output; an open, reads and a close remove what a killed process
left; files that the head, a pin or a retained predecessor names survive; a running merge is
cancelled (stepping executor, and WorkPool threads under TSan); power cuts at each mutation of the
shutdown, and of the open's reclaim after a kill at each mutation of the merge's commit, reopen to a
head whose files all exist and read every document. `test/index_test.cc` and
`test/defer_io_test.cc` place the inherited sync, its power cuts and its fault, a pinned log's read
error, and a failed removal in the open, and check that an open whose head names the whole directory
issues no sync and opens the head's log no more often with retained predecessors than without.
