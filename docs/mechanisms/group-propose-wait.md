# A proposal's quorum wait and its token

`strata::group::propose(command, ack::quorum, token)` (`include/strata/group/group.hh`) waits in
two steps: `place`, consensus's `Driver::propose`, until this replica's log holds the entry
(`ProposalPlaced`), then the group's own quorum waiter (`pending`), until this replica applies
the entry at its placement. `token` bounds both. Consensus honors it in the first step; the
group honors it in the second, so a leader whose placement gets no quorum, and that no new
leader reaches, still answers at the caller's deadline. Without the token, such a wait ends
only at truncation (`superseded`), an install (`compacted`,
[install-activation.md](install-activation.md)) or a close, and a step-down is none of them:
with both followers down, a Xapiand write holds its index's turn forever and the node cannot
stop (Xapiand's deposed-turn-held review, F2).

## The answer: task::cancelled

A placed wait that ends at its token answers `task::cancelled`, consensus's own answer for the
same event (docs/DRIVER.md's call table): a `propose` cancelled after its entry was accepted
"is still written and may commit (unknown outcome)", and a `committed` wait cancelled leaves
"the entry unaffected". The group's quorum wait is those two calls in one, so it keeps their
verdict; a cancel in either step answers the same, and the caller cannot tell which step it
was, nor needs to: the entry may be in the log and may commit later, in its own term.

Every other verdict would claim something the replica does not know:

| Verdict | What it claims | Why not here |
|---|---|---|
| `superseded` | another term's entry holds the index: nothing applied | the entry may still commit in its term; a client's retry would apply it twice |
| `compacted` | an install's image covers the index | no image came |
| `closed` | the group closed with the entry unapplied here | the group stays open and may apply it |

A host answers `task::cancelled` from a write as its unknown outcome, never as a retry-safe
refusal. Xapiand's contract for it is `unknown_outcome` (504, "proposed, then cancelled or timed
out", never sent again; its docs/mechanisms/shard-rpc.md), and its turn's holder marks the index
unapplied so the next holder catches up first (`ShardEndpoint::placed_in_turn`).

## The waiter's lifecycle

A `pending` is in `waiters_` (keyed by its placement's index) from its registration until one
event takes it out, under `mu_`. Whoever takes it out writes its answer and posts its one resume;
every later event finds it unlinked and does nothing.

| State | apply at its index | an install covers it | refused (fence, close, damage) | the token fires |
|---|---|---|---|---|
| placed, not yet registered (in `outstanding_`) | the outcome waits in `recent_` | `covered_` grows | `refused_` is set | the callback is not yet registered |
| registering (`await_ready`, `await_suspend`) | its `recent_` outcome, first | `compacted` | the refusal | `task::cancelled`, last: a known answer wins |
| linked in `waiters_` | the verdict, or `superseded` for another term's entry | `compacted` | the refusal | `task::cancelled` |
| answered (unlinked, resume posted) | nothing: apply finds no waiter | nothing | nothing | nothing: `cancelled()` sees it unlinked |

The cancel callback registers in `await_suspend` before the waiter links, as `applied_waiter`'s
does: a request that runs it early finds the waiter unlinked, and the check under `mu_` that
follows sees `token.requested()`. `await_resume` and the destructor reset the callback outside
`mu_`, which waits for a cancel running on another thread, so the frame is never freed under it.

An abandoned entry that commits later applies like any other: `answer_waiter` finds no waiter at
its index, and records an outcome in `recent_` only for a proposal still registering, so it
neither answers anyone nor keeps state for the abandoned one.

## read_applied

`read_applied(fn, token)` has the same two steps and already passes its token to both: the
Driver's `read` (the quorum probe for the read index) and the group's apply wait
(`applied_waiter`, in `readers_`, with the same claim rule as `pending`). The apply wait ends at
the token with `task::cancelled`. The probe ends at the token the same way, or earlier: consensus
refuses it `rejected(NotLeader)` when a leader that lost its quorum steps down. A read applies
nothing, so an unknown outcome is moot for it: the caller may read again.

## Tests

`test/group/propose_token_test.cc` (`group_propose_token_{deadline,early,suspend,late,read,race}`).
The first five run three voters with the leader's followers cut off:

- `deadline`: a registered quorum waiter answers `task::cancelled` at its `task::deadline`, within
  one world step, and leaves `waiters_`.
- `early`: the token fires between placement and registration (`before_register`): the
  registration answers `task::cancelled`, never linked.
- `suspend`: the token fires inside `await_suspend`, past `await_ready`'s check and before the
  cancel callback registers (`before_cancel_callback`): the callback finds nothing linked, and
  `await_suspend`'s own check answers `task::cancelled`, never linked.
- `late`: the token fires, the followers return, and the entry commits in its own term; the
  apply answers no one, every replica applies it, and a later write answers its verdict.
- `read`: `read_applied`'s apply wait answers `task::cancelled` at its deadline, and its quorum
  probe `task::cancelled` or `NotLeader` by then.
- `race [rounds]`: a lone voter with its loop and chore on real threads, each round's apply held
  inside its entry. The cancel runs on another thread before the apply, after it, at the same
  time (either may win), or the moment the entry is placed, racing the registration. The write
  answers once, `task::cancelled` whenever the cancel came first, no waiter is left, and the
  entry applies. Under TSan it checks that every waiter is claimed once under `mu_` across
  threads (A3's TSan set runs it).
