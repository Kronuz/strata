# Compatibility: one version window per format, one refusal

Every strata format and replicated record is read by one rule for the whole major version
(Xapiand's `docs/design/compatibility.md` D1, D2 and F8; PLAN D202). This note is how strata's
code does it.

## The window

`include/strata/core/files.hh` holds the mechanism every format shares:

- `strata::unsupported`, the one error for bytes a build cannot read. `unsupported_index`,
  `unsupported_segment` and `placement::unsupported_record` derive from it; the bundle, the
  install pin and the re-found marker throw it directly.
- `version_window{family, min_read, max_read, write}`. `min_read` is what release 1 writes and
  never moves within the major; `max_read` the newest this build decodes; `write` what it writes.
- `window.check(v)` and `window.refuse(found)`, the one refusal path. The message names the
  family, the version or kind found, and the window, and ends "(nothing was changed)".
- `window.append_at(declared)`, rule W1 for streams (below).

A reader answers in this order, before it changes any byte:

| Bytes | Answer |
|---|---|
| Family wrong, or a check (CRC, length) fails | damage: the format's corrupt error and its existing path |
| Family right, version outside the window; or an unknown kind, structure bit, write kind, key family or record format | `unsupported`: never repaired, quarantined, truncated, skipped or applied as a no-op |
| Known version, checks pass, bytes malformed | the format's corrupt error |

`unsupported` is not caught where corrupt errors are: the group's `damage()` claims only corrupt
errors, so an unsupported entry fences the replica, and an unsupported file fails the open with
the file untouched.

## The formats

| Format | Family and version | Window (pre-freeze numbers) | Where |
|---|---|---|---|
| segment | `STRSEG01`, u32 at 8, CRC-32C of bytes 0-11 at 12 | `format::window` 0x8000000D..0x8000000D | `format.hh` `read_version`, `classify_structures` |
| files family (manifest-log snapshot) | LEB128 after the kind and generation | `files::window` 0x80000008..0x80000009, writes 0x80000009 | `manifest_log.hh` `decode_snapshot` |
| manifest-log edit | none: decoded under its snapshot's version | the snapshot's | `decode_edit(.., v)` |
| manifest-log block | `STRLOG` and two digits, bytes 0-7 of each 512-byte block | `log_block_window` 1..1 | `check_log_blocks` |
| group bundle | `STGBND`, big-endian u16 at 6 | `bundle_detail::window` 2..2 | `bundle.hh` `check_head` |
| install pin | `STGINS`, big-endian u16 at 6 | `install_detail::window` 1..1 | `install.hh` `decode_pin` |
| re-found marker | `STRF`, little-endian u32 at 4 | `refound_detail::window` 1..1 | `refound_marker.hh` `decode_marker` |
| placement records D G L N S V | format byte 0 | `record_window` 1..1 | `records.hh` `reader::format` |
| namespace record P | format byte 0; 2 is 1 with attributes | `namespace_window` 1..2 | `decode_namespace` |
| root command | format byte 0; write kinds 1, 2; key families D G L N P S V | `command_window` 1..1 | `decode_command` |
| root state | one byte | `record_window` | `root::decode` |

The group command (`core/command.hh`, kind and version 1) already refused unknown ones as
`unsupported_index`. Manifest-log record kinds and the records' roles, states and leave kinds are
closed within their version: a new value comes with a new version, so under a known version an
unknown one is corrupt.
So are the key shapes within a known key family: a new shape needs a new command format, or old
replicas would take it as corrupt, apply it as a no-op and diverge.

**The frozen envelopes.** What a reader uses to find the version stays put for the major: the
segment's bytes 0-15; each manifest-log block's 58-byte fixed header (with `count` 0xffff, no
manifest) and its CRC-32C at bytes 58-61; bytes 0-7 of the bundle, the pin and the marker; byte 0
of each placement record, root command and root state.

## Where each refusal sits

- **Manifest log.** `read_log` first walks the blocks: one whose first six bytes are `STRLOG`,
  whose version digits differ from `01`, and whose header verifies under its own magic (identity,
  segment, block number, CRC) is refused, wherever it sits in the log. A header that fails its
  CRC is left to journal's scan, which reads it as damage or a torn tail as before. Without this
  walk the scan compares the magic whole, so a newer block mid-log would read as a torn tail the
  open drops before its rollover. Then `decode_snapshot` checks the files version.
- **Segments.** The snapshot's segment versions and structure bits are checked against the build's
  `readable_by` before any segment opens (`check_readable`, through a window), so a log naming a
  newer segment version refuses the index whole. A segment whose own header disagrees with its
  vouching log is damage (`index_open.hh`'s `open_body`).
- **Install pin.** `staged()` turns a corrupt marker into "no stage"; an unsupported one is thrown
  on, so a newer stage is never discarded.
- **Root (F8).** `root::transaction` answers `invalid` only for `corrupt_record`. An
  `unsupported_record` is thrown on: the group's apply loop fences on it, `fence_local` keeps the
  entry, and a restart with a build that reads it applies it. The proposer's overlay
  (`placement::view`) skips a corrupt pending command, as before, and throws on an unsupported
  one, so a leader never prepares past a command it cannot read.
- **Group bundle and its application state (F2).** `group::decode_whole` decodes a bundle and
  then its state (`App::decode`), and every site that takes a bundle's bytes goes through it: the
  learner's `validate`, `activate`, recovery's restored image (once consensus recovered the group,
  so the failed open's teardown closes the row in the open's mode) and the re-found marker's base.
  So a state version the build cannot read is refused before anything is staged, activated, found
  or recovered: `validate` fences the learner naming it, `activate` fails the activation naming it,
  and the open fails with it, the directory as it was. `adopt` takes the decoded state from its
  caller. `App::decode` is a function of its bytes alone, called on the loop as well as the
  chore. `compat_group_state_test` (install, recovery, refound) shows it. A re-found killed
  after its marker: an older build's `refound_finish` deletes the old group's journal entry
  before the target's open refuses; that is safe, because the marker is the commit point and a
  newer build serves the target from it.
- **Staged log (N1).** A staged checkpoint whose manifest log is of a newer version is refused as
  `unsupported`, naming it (`group::stage_refusal()`), the staged bytes swept. It is a refusal,
  not a fence: the leader's retry meets it again, as a leader's newer state meets `validate`.
  `compat_group_state_test stage` shows it.

## The writer rules

- **W1, streams.** A manifest log declares its version in its snapshot; its edits decode under it.
  `append_at(declared)` gives the version to append at: the declared one when it is at least
  `write` and at most `max_read`, otherwise a rollover first at `write`. A newer log this build
  cannot encode is refused at the open, before anything is appended or rolled over. With
  `max_read == write` (every format today), `index_open.hh`'s `lr.version != files::version`
  is `append_at`'s answer; the release that raises `max_read` above `write` moves it to
  `append_at`.
- **W2, records.** A record is rewritten at the version it was read at, never lower. A decoder
  refuses any format above its window, so a writer never holds a newer record to rewrite: a root
  prepare that meets one throws `unsupported_record` and the stored bytes stay.
- **W3, new bytes.** Encoders write `window.write`: the snapshot's files version, the marker's
  version, and static asserts that the bundle's and pin's magic and the records' format bytes
  equal their windows' `write`.

## Tests

`test/compat/` (`compat_test`, `compat_root_fence_test`, `mutants.py`):

- T1: each format's fixture under `test/compat/fixtures/`, written by this build (`compat_test t1
  write` regenerates them), read back with its values checked, and written again byte for byte;
  the index fixture is a whole directory, its manifest log and three segments.
- T2: each format at its window's `max_read + 1`, or with an unknown kind, refused as unsupported
  and naming the window; the file-backed ones (the index, a staged pin, a marker) leave their
  directory byte-identical; a wrong family, or a block whose CRC fails, stays corrupt.
- W1-W3: the rule on the windows of D2's two steps; a log of the older files version rolls over
  and takes no append; a log of the next one takes nothing; a namespace record of format 3 is
  never rewritten.
- F8: three voters, a root command of format 2: every replica fences naming it, applies nothing
  past it, keeps its records, is not marked damaged, and fences again after a restart.
- F2, F3, N1: `compat_group_state_test` on a newer build's state (version 2) and an older one
  (reads 1): `install`, `recovery`, `refound` (the older build's restart on a newer re-found's
  marker is refused, the marker kept, the target unfounded, the directory byte-identical but for
  the turn log), and `stage` (a newer staged log).
- Mutants: `unsupported-as-noop` (F8), `newer-log-read` (W1), `block-version-unchecked` (U4),
  `fallback-newer-as-damage` (F1), `late-state-decode` (F2), `refound-base-decode-only` (F3),
  `stage-refusal-unnamed` (N1).
