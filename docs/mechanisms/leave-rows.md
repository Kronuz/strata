> Status: built (quest strata-leave-rows, tasks T2a and T2b); design `docs/design/leave-rows.md`,
> accepted as Xapiand's D191. Contract `strata:leave-rows`; bytes open until the first release
> (D30).

# Leave rows

A node down through an index's delete learns at its next start which groups it must leave. The
placement root keeps one row per (node, group) to leave; the node reads its rows in pages, leaves
each group, and acknowledges each row. The commands are prepared at the root leader from its view
(`include/strata/placement/root.hh`), like every root command (placement-root.md, "Commands").

## The row

Key, 17 bytes: `V`, the node id, the group id, each 8 bytes big-endian. A node's rows are one range
in group order: `[leaves_begin(n), leaves_end(n))`; `leaves_after(n, g)` is the first key past row
g. Value: the root's codec (format 1), then

| Field | Bytes | Rule |
|---|---|---|
| kind | 1 | `dropped` 0 (the group's index was deleted), `removed` 1 (the member left the group) |
| member incarnation | LEB128 | at least 1 |
| path | length, bytes | the index's path, `valid_path` |

`decode_leave` refuses anything else with `corrupt_record`. A command may put a `V` row its decoder
accepts and erase any `V` key (`decode_command`).

Two invariants hold:

1. **Every row's node has a node record that is not `retired`.** A delete writes no row for an
   absent or retired node, `note_removal` refuses one, and `remove_node` refuses a node a row names.
2. **A row is erased only by an ack naming its incarnation, or by a retire.** Incarnations are never
   reused within a group, so (node, group, incarnation) names one row for its whole life, and a
   retried ack never erases a newer row; a strata version would not, since an erased key put again
   restarts at version 1.

## Commands

Every command that writes rows takes the root's command bound (`command_bound`, the root group's
consensus `command_bytes`) and never prepares a command above it. A prepare that finds the work done
answers `accepted` with nothing placed.

| Command | Refused | Writes |
|---|---|---|
| `create_namespace(v, path, shards, rf, bound, ...)` | as before, and `invalid` for a path longer than `max_leave_path(bound)` (the bound less a row's 64 fixed bytes at their widest) | as before: what is created can be deleted |
| `delete_namespace(v, path, at_drop, bound, after, next)` | `version_conflict` (0) when the record is absent (a retry after the last command); `invalid` when `at_drop` names other groups than the record's, or a member on node 0 or incarnation 0, or one row exceeds the bound | the record erased, its members' loads decremented, and a `dropped` row per member of each group's membership at its drop (learners and witnesses included; one per node, at its highest incarnation; none for an absent or retired node). Past the bound, leading commands write rows only, in key order; `next` hears the last key one wrote and the caller passes it back as `after`; the record's erase comes last. A row already holding its value is skipped |
| `ack_leave(v, node, group, incarnation)` | `version_conflict` with the row's version when it names another incarnation | erases the row; done when none is there |
| `retire_leaves(v, node, bound, more)` | `invalid` while the node's record is present and not `retired` | erases the node's first rows in group order, as many as the bound holds; `more` says whether rows remain; done when none is there |
| `note_removal(v, path, group, node, incarnation)` | `version_conflict` unless the record names the group and the node is present and not retired | a `removed` row; done when a `dropped` row or one at an incarnation at least as high is there |
| `remove_node(v, id)` | also `version_conflict` while a row names the node | as before |

A delete's rows may land before its record's erase because the caller writes them only after
every shard's drop committed (Xapiand's D7): a node that reads one leaves a group already dropped.
A caller that lost its cursor starts from the first row: rows still there are skipped, and a row
already acked is written once more, which costs that node one more ack.

The view the leader prepares from gained a bounded scan, `view::scan(from, to, n, f)`: it reads `n`
plus the overlay's keys in the range from the index, since each overlay key hides at most one
record, so a retire prepared while the previous one is pending erases the next rows.

## The range read

`leaves(index, node, after, max_rows, max_bytes)` answers the node's rows with groups past `after`
(0 for the first page), in group order: at most `max_rows`, ending at the row whose key and value
bytes reach `max_bytes`, at least one when one is there. It answers the rows (group, version,
record), `next` (the next page's `after`) and `complete`. Run inside `read_applied`, each page is
linearizable at its own index. Across a pass, a row present throughout is returned exactly once, a
row added past the cursor is returned, and a row added behind it or acked before its page is not
(the next pass finds it); a pass is not a snapshot, and the reconcile acts on each row alone.

## The membership at a drop

`delete_namespace` takes each group's membership at its drop. The group gives it (D7,
`include/strata/group/group.hh`): every entry the application applies carries `entry::membership`,
the membership in force at the entry's index (the newest Configuration entry at or below it, the
entry itself included), null while unknown. A drop's application keeps what it needs at its own
index, so a retried drop answers the first drop's membership.

The group tracks it on the chore with the rest of the applied state:

| Event | The tracked membership |
|---|---|
| a Configuration entry applied | the entry's, decoded, before the application sees the entry |
| a checkpoint's capture at P_b | written into the bundle (version 2's membership field) |
| recovery or an install's activation from a bundle | the bundle's |
| recovery with no bundle | the founding one, by consensus's rule: the options' founders, else the fixed voters' when this node is one, else unknown (a joiner) |
| a re-found's open | the target's founding membership; its base bundle is the marker's re-encoded with it |
| a damaged adopt | unknown, until the reinstall's activation |

It is a function of the log and the bundle, so every replica, replay and retry answers the same
membership for the same index. Consensus's own `membership_at` is not used: compaction makes it
answer the base's membership for an older index, without a sign. A group holds one heap copy
while it is known; a bundle grows by 1 byte, plus 40 + 24 per member (80 more with limits) when
known.

## Lifecycle

A row (m, G) is absent, `dropped(i)` or `removed(i)`. Each command is one strata transaction, so a
crash of a root replica leaves the state before or after it, and a restart replays the log to the
same rows; the design's lifecycle table lists every crash point
(`docs/design/leave-rows.md`, "Lifecycle: a leave row").

| From | Event | To |
|---|---|---|
| absent or `removed(j)` | a delete command names m in G's drop membership | `dropped(i)` |
| `dropped(i)` | the same row again (a retry) | unchanged, nothing written |
| absent | `note_removal(i)` | `removed(i)` |
| `removed(j)`, j < i | `note_removal(i)` | `removed(i)` |
| `removed(j)`, j >= i, or `dropped` | `note_removal(i)` | unchanged, done |
| any row naming i | `ack_leave(i)` | absent |
| any row naming another incarnation | `ack_leave(i)` | unchanged, `version_conflict` |
| absent | `ack_leave` | absent, done |
| any row of a retired node | `retire_leaves` | absent |

## Cost

Measured by `test/placement/leave_rows_bench.cc` at strata:5429984e, strict job
261207-020828-ddb27e on the development Mac: bytes are what `encode` writes (the same on every
host); disk bytes are faultfs's used bytes after a refresh and commit; times are CPU time on an
index over faultfs (memory, no device time), medians of five runs (acks: of 10,000).

| What | Per row | Per command |
|---|---|---|
| Storage | 17-byte key + 20-byte value at a 16-byte path (4 + path); 13.0 bytes on disk once committed (100,000 rows, keys and values compressed in the segment) | |
| `delete_namespace` | a 42-byte put at a 16-byte path (26 + path); apply 1.01 us | today's erase and loads plus the rows: 21,000 rows in a 923,245-byte command, prepare 19.6 ms, apply 21.2 ms; about 24,900 rows at a 16-byte path fit the 1 MiB default |
| `ack_leave` | one erase | 23 bytes; prepare 0.40 us, apply 0.74 us |
| `retire_leaves` | a 21-byte erase while its version is below 128; apply 1.23 us | 49,932 erases in a 1 MiB command, prepare 16.3 ms, apply 61.4 ms |
| `note_removal` | one put | 44 bytes at a 16-byte path |
| The range read | 0.17 us | 173 us per page of 1,000 rows (60,000 rows) |
| The longest path at the 1 MiB bound | | 1,048,512 bytes (the bound less 64) |

## Proof

- `test/placement/leave_rows_test.cc` (ctest `placement_leave_rows`): rows read as values after a
  delete with given memberships (learner and witness rows, one row at a node's higher incarnation,
  none for a retired or unknown node, the refusals placing nothing); acks (matching, duplicate,
  absent, another incarnation) and `remove_node` refused while a row names the node; a retire of 40
  rows at a 200-byte bound in 5 commands, each within it; a delete split at a 150-byte bound, with
  an ack between commands (not rewritten) and a lost cursor (rewritten once); a leading command
  prepared twice; a retire prepared while the previous one is pending; `removed` rows; the longest
  path created and deleted at its bound and one byte more refused; the range read over pages of 1,
  2, 1,000 rows, of one byte and of 120 bytes, with rows added and acked ahead of and behind the
  cursor between pages; and at one voter through the writer, the lifecycle with the root restarted
  after every step, clean and power cut in turn.
- `test/placement/root_records_test.cc`: the row's key and value against fixed bytes both ways,
  each decoder rule refused alone, `encoded_size` equal to `encode`'s bytes, and a row of the
  longest path fitting its bound. `root_fuzz.cc` decodes leave records (selector 7; corpus `leave`,
  `command-erase-leave`).
- `test/placement/root_mutants.py`: one mutant per guard (learners skipped, a retire or delete past
  its bound, the cursor ignored, the last incarnation, a retired node's row, an ack of any
  incarnation, a node removed with rows, a removal over a dropped row, a path too long at create, an
  inclusive page cursor, the bounded scan blind to the overlay, incarnation 0), each killed.
- `test/placement/leave_rows_bench.cc` (smoke as ctest `placement_leave_rows_bench_smoke`): the costs
  above.
- `test/group/voters_test.cc` (`group_voters_test membership`; also in ctest `group_voters`): a
  learner added just before a drop and removed just after; the drop reads the membership with the
  learner live at every node, at the learner, and in every data voter's replay after a restart,
  from no bundle, a bundle before the add and one between the add and the drop, at 3 and 5
  voters; with a witness founder, the founders' roles. `test/group/refound_test.cc` (`codec`,
  `membership`): the bundle's version 2 bytes and refusals, and a re-found target's base naming its
  own founding membership across a restart. `test/group/mutants.py`: the Driver's newest
  membership read instead, a Configuration entry not tracked, the capture leaving it out, no seed,
  the fixed voters' seed over the founders', a re-found keeping the old membership or publishing
  the marker's bytes, each killed.
