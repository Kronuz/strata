# Leave rows and a drop's membership at its index

Status: accepted as Xapiand's D191 (2026-12-07): D1-D8 stand; the path bound is the command's
(below), Q2, Q3 and Q5 ruled as recommended, Q1 as T2b. T2a builds the placement side; how it works
is docs/mechanisms/leave-rows.md. The
consumer is Xapiand's `docs/design/shard-group-host/reconcile.md` ("The split", "Lifecycle: a
pending leave row") and `shard-group-host.md` D7, D8 and Q2, on branch `quest/xapiand/cluster`.
Line references: strata:1d7265f6, consensus:deb12f7 (strata's pin).

A node that was down through an index's delete must learn, at its next start, which groups it has
to leave. The root keeps one row per (node, group) to leave; the node reads its rows in pages,
leaves, and acknowledges each. The rows name the members that held the data, so the drop that
precedes them must report the membership in force at its own log index (Q2).

## What the code allows

1. **The root accepts only its own keys.** `decode_command` refuses a put whose key no decoder
   accepts (`records.hh:459-461`, `valid_record` at `records.hh:383-404`) and an erase of anything
   but a node, load or namespace key (`records.hh:462-463`). A leave row is a new tag in
   `records.hh`, not an application record.
2. **Commands are prepared at the leader from a view** (`root.hh:87-169`): the index plus this
   leader's placed, unapplied commands, each write conditional on the version read. A prepare can
   answer without placing anything (`detail::refuse`, `root.hh:175-180`; `submit.hh:71`), which is
   how "already done" answers cost no log entry.
3. **`view::scan` is unbounded** (`root.hh:122-138`): it copies every base record of the range into
   a vector before merging the overlay. A per-command bound over a node's rows needs a bounded scan.
4. **A root command is one consensus entry**, so it is bounded by the root group's
   `Limits::command_bytes` (1 MiB by default, `consensus/types.h:57`; ceiling 64 MiB,
   `membership.h:37`). Nothing else in the root bounds a command: strata transactions above 1 MiB
   chunk (`docs/mechanisms/large-transactions.md`).
5. **A path is effectively unbounded**: `max_path = format::max_term_bytes - 1` (`records.hh:57`),
   and `max_term_bytes` is termdict's `fst::max_key_length`, 2^32 - 1. Today only `command_bytes`
   bounds a path, through `create_namespace`'s one put.
6. **The group sees every committed entry, Configuration entries included.** `apply_entry` hands
   each entry with its kind to the application (`group.hh:903-930`); the root ignores all but
   `Command` (`root.hh:41`). A Configuration entry's payload is an encoded `cs::Membership`
   (`consensus/types.h:68-69`, `membership.h:142-175`).
7. **Consensus's "in force at index i" is the newest Configuration entry at or below i**
   (`core.h:276-280`), and compaction forgets the history below the base: `note_base` keeps only
   `membership_at(through)` (`core.h:642-646`), so `membership_at(i)` for i below the base silently
   answers the base's membership. The Driver exposes only the newest membership
   (`driver.h:181`, `:294-299`), from the loop, while apply runs on the chore (`group.hh:1-6`).
8. **The bundle carries the application state at P_b and nothing about membership**
   (`bundle.hh:1-10`, capture at `group.hh:1118-1131`, adopt at `group.hh:1305-1340`).
9. **Membership members carry a per-group incarnation, never reused, and a node**
   (`consensus/types.h:70-79`). A node may hold two incarnations of one group while a replacement
   promotes beside a leaving member (`Membership::leaving`, `types.h:83`).
10. **Callers today.** Xapiand calls `delete_namespace(v, path)` at
    `src/cluster/membership_root.cc:572` (cluster branch); strata's tests call it in
    `test/placement/root_group_test.cc:132, 138, 293`, and `remove_node` in `root_group_test.cc:105,
    140`, `repair_group_test.cc:463`, `repair_plan_test.cc:509`.

## Decisions

### D1. The row's bytes

Key, 17 bytes: tag `V`, the node id (8 B big-endian), the group id (8 B big-endian). Keys sort by
node, then group, so a node's rows are one contiguous range in group order:
`[leaves_begin(n), leaves_end(n))` = `["V" n, "V" (n+1))`, with `leaves_end` = `"W"` for the largest
id. `leave_of(key)` answers (node, group) for a 17-byte `V` key with both ids nonzero, else none.

Value, the root's codec (`records.hh:14-16`):

| Field | Bytes | Rule |
|---|---|---|
| format | 1 | `record_format` (1) |
| kind | 1 | `dropped` = 0, `removed` = 1; anything else refused |
| member incarnation | LEB128, shortest form | at least 1 |
| path | LEB128 length, bytes | `valid_path` |

`decode_leave` throws `corrupt_record` on any other input (truncated, overlong, trailing, unknown
kind, incarnation 0, invalid path), like every root decoder. `valid_record` gains the `V` branch;
`decode_command` allows erasing a `V` key.

*Not chosen:* the node record's `attributes` (reconcile.md "What the code allows" 1: the 250 ms
membership refresh would carry every pending leave); a row without the path (the node has no
group-to-path index without a walk, reconcile.md item 3); a row keyed (group, node) (the reader is
one node, and its rows must be one range).

### D2. Who gets a row: the drop's membership, as given

`delete_namespace` takes, per shard group of the record, the `cs::Membership` the group's drop
reported (D7). Per group, every member gets one `dropped` row, whatever its role: voters, learners
and witnesses (a witness holds the group's journal, which must go too). Three rules make the rows
exact and keep invariant I1 (every row's node has a node record that is not `retired`):

1. A node holding two incarnations in one membership (fact 9) gets one row, at the higher
   incarnation: a `dropped` row tells the node to leave the group whatever incarnation it holds.
2. A member whose node has no node record, or a `retired` one, gets no row: that node never starts
   in this cluster again, and its record's removal waited for no row (D5).
3. An existing row is overwritten (`removed` becomes `dropped`, conditional on its version); one
   equal to the row to write is left as it is.

The record's own members are not consulted: a learner the record never named still gets its row,
and a node the record names that never joined gets none (reconcile.md's T4 mutant, "leave rows from
the record, not the drop's membership"). A group's membership may be given empty: the explicit "no
member to tell" (an rf-1 shard whose drop could not commit is Xapiand's case to rule).

### D3. One bound for every leave command: the root's command size

Each command that writes rows takes `max_bytes`, the root group's `command_bytes`, and never
prepares a command whose encoding exceeds it. That is the only mechanism that can fail a root
command (fact 4), so it is the load-bearing bound; tests set it small to cross it. An erase write is
23 to 31 bytes (kind, key length, 17-byte key, flag, version), so the default 1 MiB holds about
33,800 erases; a `dropped` put is about 27 bytes plus the path.

`delete_namespace` is one command whenever it fits: the record's erase, the members' load writes
and every row. When it does not fit, the rows go first in leading commands of puts only, each up
to `max_bytes`, and the last command erases the record with the rows still unwritten. Rows before
the record's erase are sound, because D7 writes them only after every shard's drop committed: a
node that reads one leaves a group already dropped. The caller carries a cursor, the last row key
an accepted leading command wrote; each prepare writes only rows after it, so the sequence ends in
at most `ceil(bytes of rows / max_bytes) + 1` accepted commands and never rewrites a row a node
acked in between. A caller that loses its cursor (it crashed) starts again from the first row: rows
still there and equal are skipped, and a row already acked is written once more, which costs its
node one more ack of a group it no longer holds.

A single row larger than `max_bytes` cannot be written, so creation bounds the path by the
command: `create_namespace` refuses a path longer than `max_leave_path(command_bytes)`, the bound
less a row's fixed bytes at their widest (64), and a namespace that can be created can be deleted
(ruling D191). There is no separate path constant.

*Not chosen:* refusing a delete that does not fit (a namespace with many shards or a long path
could never be deleted); a count cap per command (no mechanism fails on a count; T2 measures the
root's apply time at the byte bound and adds a count only if that time is too long for the root's
keepalive, reported with the number); writing rows after the record's erase (a crash between leaves
a down member with neither record nor row: unclaimed, not deleted).

### D4. An ack names the incarnation it acted on

`ack_leave(node, group, incarnation)` erases the row only while it still names that incarnation.
Incarnations are never reused within a group (fact 9), so (node, group, incarnation) names one row
for its whole life and a retried ack can never erase a newer row. A strata version would not: an
erased and re-put key restarts at version 1 (`root.hh:105`), so an ack retried after its timeout
could erase a later row with the same version. The leader's erase is still conditional on the
version it read, which guards the race between prepare and apply.

This refines the contract's `ack_leave(node, group)` (Q2).

### D5. Retire erases a node's rows in bounded commands; a node with rows is never removed

`retire_leaves(node, max_bytes)` erases the node's first rows in group order, as many as fit, and
says whether more remain; the caller repeats it until it answers done. It requires the node's
record to be `retired` (M6 sets that first), so no row for it is written meanwhile (D2 rule 2).
`remove_node` additionally refuses (`version_conflict`) while the node has a row, which keeps I1
and makes every row reachable by a retire. M6's order is then: retire the node, retire its rows,
remove it.

### D6. The range read pages by group, strictly after a cursor

`leaves(index, node, after, max_rows, max_bytes)` reads the node's rows with group ids greater than
`after` (0 for the first page), in group order, and stops at `max_rows` rows or once the bytes read
reach `max_bytes`, always returning at least one row when one exists. It answers the rows (group,
strata version, decoded record), `next` (the last group returned, the next page's `after`) and
`complete` (no row past `next`). It reads the index directly with
`basic_index::scan(from, to, max_rows + 1, f)` (`index.hh:1230`), inside the caller's
`read_applied`, so each page is linearizable at its own read index.

What it guarantees across one pass of pages: a row present for the whole pass is returned exactly
once (keys are unique and the cursor only moves forward); a row added past the cursor is returned;
a row added at or before the cursor, or acked before its page, is not (the next pass, at the next
start or root epoch move, finds a new one); nothing of another node (the range is the node's key
prefix). A pass is not a snapshot, and the reconcile does not need one: each row is acted on alone.

`max_rows` of 0 is `invalid_argument`. The page bound protects the answer's transport frame: Xapiand
sets `max_bytes` below its RPC limit.

### D7. Q2: the group tracks the membership in force at its applied index

The group keeps `applied_membership_`, the membership in force at its applied index, on the chore,
with the rest of the applied state:

- applying a Configuration entry sets it to the entry's decoded membership before the application
  sees the entry, so an entry's membership includes itself, as `core.h:276-280` defines;
- every entry the application sees carries a pointer to it, `entry::membership` (null while
  unknown); a drop's application stores what it needs at its own index (Xapiand's drop records it
  in its state or index, so a retried drop answers the first drop's membership);
- the capture at P_b writes it into the bundle, and recovery and an install's activation restore it
  from the bundle (`adopt`, `group.hh:1305`), so a replay from P_b reproduces it entry by entry;
- a replica with no bundle seeds it from the founding membership, by the rule consensus's Core uses
  at create (`core.h:133-143`): the founding options' membership when given, else
  `fixed_membership(configuration)` when this node is a founding voter, else unknown (a joiner,
  whose first entries come from an install or begin with its own join's Configuration entry);
- a damaged adopt (`adopt_damaged`, `group.hh:1342`) makes it unknown until the reinstall's
  activation.

It is a function of the log prefix and the bundle, so every replica, replay and retry answers the
same membership for the same index. The bundle gains one field (Q1): a flag and, when set,
`encode_membership` bytes (36 + 24 per member, `membership.h:142-157`: 108 bytes for three
members), and its version byte moves to 2; version 1 is refused, formats being open until release.

*Not chosen:* a Driver accessor `membership_at(group, index)` read on the loop once the proposer
hears its answer (a consensus change, and a checkpoint between the apply and the read compacts the
history, after which consensus answers the base membership for an older index, fact 7: wrong
without a sign); `answer` carrying the membership at the proposer's placement (only the proposer
hears it, and a retried drop at a later index answers a later membership); each application
decoding Configuration entries itself (the same tracker in every application, and the founding
seed is consensus's knowledge, not the application's).

### D8. A `removed` row: `note_removal`

`note_removal(path, group, node, incarnation)` writes `(node, group, removed, incarnation, path)`
after a removal committed in the group (reconcile.md, "Lifecycle: a pending leave row", second
row). It requires the record at `path` to name `group` and the node's record to be present and not
`retired`. A row already there wins when it is `dropped` or names an incarnation at least as high:
the prepare answers done, nothing placed. Q3 asks whether it builds now.

## Commands

Each is a prepare at the root leader from a `view`; a refusal places nothing. "Done" is a prepare
that answers `accepted` with nothing placed.

| Command | Preconditions (else) | Effects: one root command | Bound |
|---|---|---|---|
| `delete_namespace(v, path, at_drop, max_bytes, cursor, next)` | `valid_path` (`invalid`); the record exists (`version_conflict`, 0: a retry after the last command is done); `at_drop`'s groups are exactly the record's shard groups, every member's node and incarnation nonzero (`invalid`) | fits: erase `P`+path at its version, the loads decremented (as today, `root.hh:300-308`), a `dropped` put per D2 row after `cursor`, each at its version (0: absent); else a leading command of puts only, `next` set to its last key | `max_bytes` (D3); a lone row above it is `invalid` |
| `ack_leave(v, node, group, incarnation)` | ids nonzero (`invalid`) | the row absent: done; it names `incarnation`: erase at its version; else `version_conflict` with its version (the node reads again) | one erase |
| `retire_leaves(v, node, max_bytes, more)` | the node's record is absent or `retired` (`invalid`) | no row: done; else erase the first rows in group order at their versions, as many as fit, `more` set when rows remain | `max_bytes` |
| `remove_node(v, id)` (changed) | as today, and no row of the node (`version_conflict`) | as today (`root.hh:246-256`) | three writes |
| `note_removal(v, path, group, node, incarnation)` | `valid_path`, ids nonzero (`invalid`); the record names `group`, the node record present and not `retired` (`version_conflict`) | a `dropped` row, or one at an incarnation at least as high: done; else put the `removed` row at its version | one put |

The view gains a bounded scan, `view::scan(from, to, n, f)`: it reads at most `n` plus the
overlay's entries in the range from the index, so `n` live records survive the overlay's erasures;
`retire_leaves`, `remove_node`'s probe and `delete_namespace`'s existing-row reads use it or `get`.

## Lifecycle: a leave row (root)

States of the row `V`(m, G): *absent*, *dropped(i)*, *removed(i)* (i: the incarnation it names).
Every command applies whole or not at all (one strata transaction, `records.hh:419-424`), so a
crash of any root replica, before or after its commit, leaves either the state before or the state
after the row in this table; a restart of the root replays the log from its checkpoint to the same
records.

| From | Event | Root does | To |
|---|---|---|---|
| absent | the delete's command (final or leading) names m in G's drop membership | put, expected absent | dropped(i) |
| removed(j) | the same | put at its version | dropped(i) |
| dropped(i) | the same row again (a retry, or a caller restarted without its cursor) | nothing for that row | dropped(i) |
| absent | the delete's command, a caller restarted without its cursor, m already acked | put again | dropped(i); m acks again |
| absent | `note_removal` (m, G, i) | put, expected absent | removed(i) |
| removed(j), j < i | `note_removal` (m, G, i) | put at its version | removed(i) |
| removed(j), j >= i, or dropped | `note_removal` | done, nothing placed | unchanged |
| dropped(i) or removed(i) | `ack_leave`(m, G, i) | erase at its version | absent |
| dropped(i) or removed(i) | `ack_leave`(m, G, k), k != i | `version_conflict`; m reads its rows again | unchanged |
| absent | `ack_leave` (a duplicate, or a row never written) | done, nothing placed | absent |
| any but absent | `retire_leaves`(m), m `retired` | erase, within the command's bound | absent |
| any | `remove_node`(m) while the row exists | refused | unchanged |

Crash points and what each restart finds:

| Crash | Restart finds | Then |
|---|---|---|
| root leader, before the command is placed | nothing written | the caller's submit is answered unavailable or superseded and prepares again |
| root leader, placed, not committed | the entry lost, or committed by the next leader | the caller prepares again from the new leader's view: the rows written are skipped (equal), an ack finds the row absent (done) |
| root leader, committed, before the answer | the command applied | the same retry, answered done or `version_conflict` (0) for a finished delete |
| the deleting caller, between leading commands | some rows, the record present | the intent restarts the delete from cursor 0 (D3) |
| the deleting caller, after the last command | no record, every row written | nothing: its retry is answered `version_conflict` (0), done |
| member m, after its leave steps, before its ack | the row | m's next scan returns it; its note finds the tombstone; it acks (reconcile.md, "a replica's note") |
| member m, ack placed, before its answer | the row absent or still there | m acks again: done, or the erase |
| the retiring caller, between `retire_leaves` commands | some of m's rows | it repeats until done |

## Lifecycle: the applied membership (Q2, the group)

| From | Event | The group does | To |
|---|---|---|---|
| none | open, no bundle, a founding voter | the founding membership | known(M0) |
| none | open, no bundle, a joiner | nothing | unknown |
| none | open or install, a bundle | the bundle's | the bundle's (known or unknown) |
| any | a Configuration entry at i applied | its decoded membership, before the application sees it | known(Mi) |
| known(M) or unknown | a Command or NoOp entry applied | `entry::membership` points to it | unchanged |
| known(M) or unknown | capture at P_b | writes it into the bundle | unchanged |
| any | a damaged adopt | forgets it | unknown, until the reinstall's activation |
| any | a crash | reopen: the newest bundle, then the replay from P_b repeats the same steps | the same membership at every index |

## Cost

| What | Per row | Per command |
|---|---|---|
| Storage | 17-byte key; value 4 bytes + LEB128 incarnation + path (a 30-byte path: about 34 bytes) | |
| `delete_namespace` | one put, about 27 bytes + path in the command | the rows of all shards (shards x members) plus today's erase and loads; prepare reads one key per row |
| `ack_leave` | one erase, 23 to 31 bytes | prepare reads one key |
| `retire_leaves` | one erase, 23 to 31 bytes | up to `max_bytes` / 31: about 33,800 at 1 MiB; prepare scans that many keys |
| `note_removal` | one put | prepare reads the record and two keys |
| The range read | one key and value read | O(log n + rows of the page), no allocation past the page |
| Q2 | nothing per Command entry (a pointer) | one decode per Configuration entry (at most 255 members, the ceiling); 36 + 24 x members bytes per bundle |

No number here is measured: they are encodings counted by hand. T2 measures the root's apply time
for a delete and a retire at the 1 MiB bound and reports them in `docs/mechanisms/leave-rows.md`.

## Files

This quest's file set:

- `include/strata/placement/records.hh`: `tag::leave`, `leave_key`, `leave_of`, `leaves_begin`,
  `leaves_end`, `leave_kind`, `leave_record`, its encode and `decode_leave`, the `valid_record`
  branch, the erase rule in `decode_command`.
- `include/strata/placement/root.hh`: `view::scan` bounded, `view::leave`, the changed
  `delete_namespace` and `remove_node`, `ack_leave`, `retire_leaves`, `note_removal`, the range
  read `leaves` with `leave_row` and `leaves_page`.
- `test/placement/leave_rows_test.cc` (new, ctest `placement_leave_rows`, in `root.cmake`),
  `leave_rows_model.py` (new: the executable model below), `root_records_test.cc` (bytes),
  `root_group_test.cc` (callers migrated, restarts), `root_mutants.py`, `root_fuzz.cc` and
  `root_corpus/` (the `V` decoder).
- `docs/mechanisms/leave-rows.md` (A6).

Outside it (Q1, Q5): `include/strata/group/group.hh` (`entry::membership`, the tracker, its seed
and restore), `include/strata/group/bundle.hh` (the field, version 2), `test/group/` (A4's test and
the bundle's fixed bytes), `docs/mechanisms/replication-group.md` and
`docs/mechanisms/placement-root.md` (the key and command tables). Xapiand migrates its one caller
(`membership_root.cc:572`) at its pin bump.

## Checks, one per criterion

- **A1**: this note, checked by the lead.
- **A2**: `placement_leave_rows`: after a delete with given memberships, the root's `V` rows read
  as values (one per member, learners and witnesses included, the two-incarnation node once at the
  higher, a retired node none); an ack; a retire past one command's bound in several commands; a
  duplicate ack and an ack of an absent row (done, the log's last index unmoved); an ack naming
  another incarnation refused; the root closed and reopened after each step, and at 3 voters with a
  leader cut at each command. Mutants in `root_mutants.py`: skip learners; erase one row past the
  bound; ack without the incarnation check; the split rewriting rows before the cursor.
- **A3**: the same ctest: pages of size 1, 2 and the bound over a node's rows interleaved with
  other nodes' rows, rows added past and before the cursor and acked between pages; every row
  present throughout returned exactly once, none of another node. Mutant: the cursor inclusive.
- **A4**: a group test (Q1 places it): an add committed just before a drop and a remove just after,
  the drop's application reads `entry::membership`; again after a checkpoint between them and a
  restart, and on a learner that installed past the add. Mutant: the newest membership instead of
  the applied one.
- **A5**: `campaign verify --for A5` and strata's CI.
- **A6**: `docs/mechanisms/leave-rows.md`.
- **The model** (`leave_rows_model.py`, run as a job): enumerates the delete's split with its
  cursor, acks, a caller crash and a root leader loss at every step over two to four members and
  bounds of one to three rows per command; checks I1, that every member of the given membership
  with a live node record has a row or acked it once the record is gone, that only a matching ack or
  a retire erases a row, and that the commands per caller life stay within D3's count.

## First buildable steps

1. `records.hh`'s keys, the row's codec and the command rule, with `root_records_test.cc`, the fuzz
   decoder and its corpus.
2. `view::scan` bounded; `ack_leave`, `retire_leaves`, `remove_node`'s refusal, `note_removal`.
3. `delete_namespace` with memberships and the split; callers migrated; the model.
4. The range read and A3's test.
5. Q2 in the group, once Q1 is ruled.

## Open questions

- **Q1 (lead). Where Q2's code goes.** It changes `group.hh` and `bundle.hh`, held by
  strata-refound-build and strata-close-mode. Options: (a) add `include/strata/group/group.hh`,
  `bundle.hh`, `test/group/**` and `docs/mechanisms/replication-group.md` to this quest's file set,
  after those two quests land; (b) a separate quest for the tracker, pinned with this one; (c) one
  of the holders carries it. Recommendation: (a), so one strata pin carries both, as the quest
  intends; steps 1 to 4 build meanwhile.
- **Q2 (lead). The contract's signatures.** `ack_leave(node, group, incarnation)` (D4);
  `delete_namespace(path, at_drop, max_bytes, cursor)` with the split (D3); `retire_leaves(node,
  max_bytes)` (D5); `note_removal` (D8). Recommendation: accept them into `strata:leave-rows`.
- **Q3 (lead). `removed` rows now or at step 5.** The kind is in the contract's bytes, but no
  command of the contract writes it. Options: (a) `note_removal` now (D8, one put, a few tests);
  (b) define the kind only and leave its writer to Xapiand's step 5 (a second strata pin then).
  Recommendation: (a).
- **Q4 (ruled, D191). A path's bound.** No constant: the longest path is what `command_bytes`
  leaves after a row's fixed bytes, refused at create (D3).
- **Q5 (lead). `docs/mechanisms/placement-root.md`.** Its key and command tables describe every
  root record; the leave rows belong there. Options: add it to the file set, or link from
  `leave-rows.md` only. Recommendation: add it.
