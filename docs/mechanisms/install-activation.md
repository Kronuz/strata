> Status: built (quest install-activation-reads). The activation's order in
> `include/strata/group/install.hh` `activate()`; its install path is group-install.md's
> "Activation and recovery" and group-close.md's "The install path on the index's device".

# Install activation: volumes before the index

## The invariant

An index entry a reader can see names bytes the replica's volumes hold. Readers run off the
chore: a host acquires a strata view (`reader()`, any thread), finds an entry's locator, then
reads the set file it names by name. `readable()` gates only a replay (strata's head P_H past
`applied`); it is a check before the read, not a hold.

The live path keeps the invariant by order: apply runs an entry's file effects before strata's
write (group.hh `apply_entry`, steps 1 and 2), and a checkpoint syncs the set's files before
strata's commit. A reader sees the old view over volumes that already hold more bytes, never a
view past its volumes.

An install's activation broke it. `activate()` ran `ix.install` first, which publishes strata's
view at P_b, and renamed each staged `ia.*` file into place after it. Between the two a reader
found an entry of the image in a volume still at the replica's own length, with `readable()`
true. Xapiand saw it live: gate_faults kill9 job 261230-185513-ea9492 logged 6 short reads, and
probe 261230-210139-5b60e5 put both reads it caught inside an activation.

## Candidates

1. **Volumes first** (chosen). The set's staged files replace the replica's own, then strata
   installs. A reader sees the old view over
   volumes that already hold the pin's bytes, then the new view over the same volumes.
2. **Unreadable for the whole activation**: `readable_at_` at its top from the activation's
   start until `adopt` ends. It loses on two counts. `readable()` is checked before a read, so a
   reader that checked it true and acquires its view after `ix.install` still reads past its
   volume; closing that needs every read to hold a guard the activation waits for, a new
   mechanism on the read path. And it refuses reads that option 1 serves.
3. **strata installs without publishing**, and publishes after the renames: a two-step install
   in strata's core API, for an order the group can fix by itself.

Option 1 deletes the hazard instead of adding a mechanism: the activation takes the live path's
order, and readers see only the states a live apply shows them.

## Why the old view over the pin's volumes is sound

The replica is behind the image (consensus installs only below its leader's base), so its set
files hold the effects of a prefix of the same committed log. Effects are deterministic and
positional (`file_set::write` never appends; a retry rewrites the same bytes), so each pinned
file extends the replica's own byte for byte, and the stage kept the replica's own bytes only
under the pin's CRC32C. An old entry's bytes are where it names them, as after a live apply's
effects. A damaged replica's activation is no exception: its reads are already refused
(`enter_damaged`) until `adopt` ends.

Names the bundle omits stay through the activation and go in `adopt`'s `files_.recover`, after
it. A view acquired before the install could name one only if the application retires a file
an index entry names; the live path's `unlink_retired` relies on the same contract, and neither
the blob test application nor Xapiand retires a named volume (stagings and aborted uploads
only).

## The order and its crash cases

`activate(dir, p, ix)`, each step repeated by `resume` at the next open after a crash (consensus
persisted the install, so the restored bundle is the pin's):

| Step | What it does | A cut here: what the repeat finds | What readers see |
|---|---|---|---|
| 1 | each staged file read back against its CRC32C (`staged_damage`); a failure marks the replica damaged and sweeps | the whole stage, the replica's own files | old view, old volumes |
| 2 | each `ia.X` renamed over `app.X` | the stage with k of n set files moved; `staged_damage` skips a moved one (`required = false`), the rest are renamed | old view over volumes partly the pin's: each extends its old bytes |
| 3 | `ix.install(is.*, G)` (strata: the old content or the new across a crash); its commit's ordering point puts the renames on the device ahead of its manifest | the whole staged checkpoint, installed again; or strata at G | old view, then the new view at P_b over the pin's volumes |
| 4 | an ordering point, the staged manifest log removed | strata holding G (its install ordered ahead) | new view, pin's volumes |
| 5 | an ordering point, the staged segments removed | strata holding G; no staged manifest, so no second install | as 4 |
| 6 | `clear_damaged` | as 5; cleared again | as 4 |
| 7 | `sweep`: an ordering point, the marker removed, then every staging name | no marker: `resume` sweeps leftovers | as 4 |

A staged checkpoint strata refuses at step 3 leaves the set at the pin's bytes under the old
index: the replica is marked damaged, its reads refused, and it reinstalls. An error that is not
damage (ENOSPC) fails the activation, and the next open's `resume` repeats it from step 2.

At every cut the index on the device names bytes its volumes hold: before step 3 the old index
over extended volumes, from it on the new index over the pin's. strata's commit is an ordering
point (`IO::order_files_and_directory`: the files' bytes and the directory's entries so far,
ahead of every later write), so no cut, plain mode's included, keeps the new manifest without
the renames before it; the activation adds no barrier of its own. The old order needed one and
lacked it: the renames came after strata's commit, so a reopen could find the new index over
the old volumes until `resume` renamed them.

## Waiters the image covers

`adopt` moves applied from the replica's own index to P_b without applying the entries between,
and apply answers a waiter only at an entry it applies: a quorum waiter by its placement's exact
index (`answer_waiter`), a reader by any index at or above its own (`wake_readers`). Without more,
a proposal this replica placed at an index the image covers waits forever: a deposed leader's
write holds its turn with nothing to end it, since a step-down refuses consensus's own waiters,
not the group's (cluster-gate's F5, seed 150: placed at 650, applied 649 -> 717 by an install).

So `adopt` and `adopt_damaged` end with `answer_covered(P_b)`, under `mu_`:

| Waiter at index i <= P_b | Answer |
|---|---|
| a quorum waiter in `waiters_` | `kronuz::consensus::compacted`, erased |
| a reader in `readers_` | resumed, applied at P_b |
| a proposal placed, not yet registered (`outstanding_`) | at its registration: its outcome in `recent_` if an apply recorded one, else `compacted` (i <= `covered_`) |

`covered_` is the highest P_b passed this way; it only grows, and a placement above it is
answered by apply as before. `compacted` is consensus's own answer for a placement below its
retained log: the image holds index i's entry, which may be the proposal's own or another term's,
and this replica cannot tell which. `superseded` would be false when the entry committed in its
term, and a client's retry would apply a non-idempotent write twice; the host reports the write
indeterminate. `adopt_damaged` answers the same way before the damage refuses the rest, so a
registration after the reinstall clears the damage's refusal still finds `covered_`.

## Tests

`test/group/install_activation_test.cc`:

- `reads`: a reader thread reads every key through a strata view and the volume it names at
  each directory operation of the activation and of `adopt`'s recovery (the activating thread
  waits for it), and once more through every view it acquired earlier; each read is the old
  content, the new content, or none, never a locator past its volume.
- `crash`, `plain`: the activation cut at each of its operations (a process crash, a power
  loss, plain mode's cache kept by the coin); before the repeat, the reopened index names only
  bytes the volumes hold and the directory holds the whole staged checkpoint or strata at G;
  after it, each set file equals the pin's and the catch-up's digest a replay's.

`test/group/adopt_waiters_test.cc` (three voters, world.hh): the leader cut off holding a waiter
at its own placement; the others lead, commit, and checkpoint past it; healed, it installs their
image. At the activation's step, before any later entry applies: `quorum`, a registered quorum
waiter answers `compacted`; `reader`, an apply wait at the placement's index resumes; and
`unregistered`, a proposal held between placement and registration (the `before_register` test
hook) answers `compacted` when it registers.
