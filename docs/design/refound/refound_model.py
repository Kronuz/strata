#!/usr/bin/env python3
"""Model of refound.md's switch, revision 2 (after review F1-F11).

Extends the reviewer's switch_crash_model.py (faultfs semantics: a plain sync on macOS pushes
into the drive's cache, where a power cut may drop it; a full sync settles everything pushed on
its device; devices are independent; a kill keeps every change) with three parts:

1. Crash order: the revised step order, plain and full modes, one and two devices, every power
   cut and kill. Mutants: unlink-unbarriered, unlink-before-found, close-unbarriered,
   marker-unsynced, marker-after-delete, close-flush-early.
2. The close (F3): the old group closes at the bundle, or leaves an acknowledged entry past it.
   Mutant: marker-on-released.
3. Ids (F4): several shards on one host, every interleaving of their steps and every kill (kills only, no power cuts),
   then recovery. Scenarios: distinct, equal, chained (C takes A's freed id), swapped, and a
   target held by another shard's group. Mutants: target-unchecked, id-only.

Exit 0 when the design passes every case and every mutant dies.
"""
from __future__ import annotations

import itertools
import sys
from dataclasses import dataclass

# ---------------------------------------------------------------- part 1: crash order


@dataclass(frozen=True)
class Step:
    device: str  # 'J' the journal host's device, 'I' the index directory's device
    fact: str
    sync: str  # 'plain', 'full', or 'late' (issued after the next step: an early return)


DESIGN = [
    Step("J", "old_log_through_Pb", "plain"),  # the lone voter's entries through P_b
    Step("J", "barrier_close", "full"),  # D3: flush_device on J before the close's strata commit
    Step("I", "strata_at_Pb", "plain"),  # the close checkpoint's strata commit
    Step("J", "old_closed", "plain"),  # the close's table record
    Step("I", "marker", "full"),  # rf: synced with a full flush on I (settles strata's commit)
    Step("J", "old_deleted", "plain"),  # Driver::leave
    Step("J", "new_founded", "plain"),  # create_from_capture: returns once durable (F2)
    Step("J", "barrier_unlink", "full"),  # D3: flush_device on J before the unlink
    Step("I", "marker_unlinked", "plain"),
]


def full_mode(steps):
    return [Step(s.device, s.fact, "full" if s.sync == "plain" else s.sync) for s in steps]


def drop(fact):
    return lambda steps: [s for s in steps if s.fact != fact]


def plain(fact):
    return lambda steps: [Step(s.device, s.fact, "plain") if s.fact == fact else s for s in steps]


def unlink_before_found(steps):
    # The call returns before its group is durable: its records reach the device after the unlink.
    out = [s for s in steps if s.fact != "new_founded"]
    out.append(Step("J", "new_founded", "plain"))
    return out


def close_flush_early(steps):
    # The journal flush before the checkpoint loop: the log's last entries through P_b follow it.
    out = [s for s in steps if s.fact != "barrier_close"]
    out.insert(0, Step("J", "barrier_close", "full"))
    return out


def marker_after_delete(steps):
    out = [s for s in steps if s.fact != "marker"]
    i = [s.fact for s in out].index("old_deleted")
    out.insert(i + 1, Step("I", "marker", "full"))
    return out


def survivors(steps, done, same_device):
    dev = (lambda d: "D") if same_device else (lambda d: d)
    settled, pending, where = set(), [], {}
    for s in steps[:done]:
        pending.append(s.fact)
        where[s.fact] = dev(s.device)
        if s.sync == "full":
            for f in list(pending):
                if where[f] == dev(s.device):
                    settled.add(f)
                    pending.remove(f)
    for r in range(len(pending) + 1):
        for kept in itertools.combinations(pending, r):
            yield frozenset(settled | set(kept))


def classify(facts):
    marker = "marker" in facts and "marker_unlinked" not in facts
    old_present = "old_deleted" not in facts
    old_openable = old_present and ("old_log_through_Pb" in facts or "strata_at_Pb" not in facts)
    new_present = "new_founded" in facts
    if marker:
        if "strata_at_Pb" not in facts:
            return "marker kept, strata's commit lost: H below the base"
        return None  # forward: finish, then the target's open
    if "marker" not in facts:
        if not old_present:
            return "the old group deleted with no marker: the records lost"
        if new_present:
            return "a new group with no marker ever"
        return None if old_openable else "before the marker: the old group refused (journal older)"
    if new_present and old_present:
        return "BOTH groups, no marker"
    if new_present:
        return None
    if old_present:
        return None if old_openable else "the old group refused, no new group"
    return "NEITHER group, no marker: the records lost"


def crash_order(steps, same_device):
    bad = []
    for done in range(len(steps) + 1):
        for facts in survivors(steps, done, same_device):
            if why := classify(facts):
                bad.append(f"cut after {done}: {why}")
        if why := classify(frozenset(s.fact for s in steps[:done])):
            bad.append(f"kill after {done}: {why}")
    return bad


# ---------------------------------------------------------------- part 2: the close (F3)


def close_case(tail_past_bundle, check):
    """The old group closed; an acknowledged `none` write may be durable past the bundle only."""
    acknowledged = {"w1"} | ({"w2"} if tail_past_bundle else set())
    bundle = {"w1"}
    closed_at_bundle = not tail_past_bundle
    if check and not closed_at_bundle:
        return None  # refound fails, nothing written; the old group's reopen replays w2
    final = bundle  # the target holds the bundle; the old journal (and w2) is deleted
    return None if acknowledged <= final else "an acknowledged write lost"


# ---------------------------------------------------------------- part 3: ids (F4)


def shard_steps(name):
    return [(name, s) for s in ("check", "close", "marker", "delete", "found", "open")]


def ids_run(shards, order, kill_at, target_checked=True, by_identity=True):
    """shards: name -> (old id, target id). Returns a failure or None."""
    host = {}  # id -> (incarnation, owner, kind)
    inc = itertools.count(1)
    for n, (old, _) in shards.items():
        host[old] = (next(inc), n, "old")
    marker, refused, deleted_by_other = {}, set(), []
    serial = {}  # what each shard's marker records as the old incarnation

    def step(n, s):
        old, tgt = shards[n]
        if n in refused:
            return
        if s == "check":
            if target_checked and tgt in host and tgt != old:
                refused.add(n)
        elif s == "close":
            pass
        elif s == "marker":
            marker[n] = host[old][0]
        elif s == "delete":
            delete(n)
        elif s == "found":
            return found(n)
        elif s == "open":
            return open_(n)

    def delete(n):
        old, _ = shards[n]
        e = host.get(old)
        if e is None:
            return
        if by_identity and e[0] != marker[n]:
            return
        if e[1] != n:
            deleted_by_other.append((n, e[1]))
        del host[old]

    def found(n):
        _, tgt = shards[n]
        if tgt in host:
            return "wedged"  # create refuses a held id
        host[tgt] = (next(inc), n, "new")

    def open_(n):
        _, tgt = shards[n]
        e = host.get(tgt)
        if e is None:
            if found(n) == "wedged":
                return "wedged"
            e = host[tgt]
        if e[1] != n or e[2] != "new":
            return "wedged"  # Recovery refuses another configuration
        marker.pop(n, None)

    for i, (n, s) in enumerate(order):
        if i == kill_at:
            break
        if step(n, s) == "wedged":
            return f"{n} wedged at {s}"
    # Recovery: finish every marker, then open every shard.
    for n in sorted(marker):
        delete(n)
    for n in sorted(shards):
        old, tgt = shards[n]
        if n in marker:
            if open_(n) == "wedged":
                return f"{n} wedged at recovery"
    if deleted_by_other:
        return f"{deleted_by_other[0][0]} deleted {deleted_by_other[0][1]}'s group"
    for n in shards:
        held = [e for e in host.values() if e[1] == n]
        if len(held) != 1 and n not in marker:
            return f"{n} holds {len(held)} groups"
    return None


IDS = {
    "distinct": {"A": (1, 2)},
    "equal": {"A": (1, 1)},
    "chained": {"A": (1, 9), "C": (3, 1)},
    "swapped": {"A": (1, 2), "B": (2, 1)},
    "held by another": {"A": (1, 2), "B": (2, 7)},
}


def ids_case(shards, **mutant):
    names = sorted(shards)
    seqs = {n: shard_steps(n) for n in names}
    total = sum(len(s) for s in seqs.values())
    for slots in itertools.combinations(range(total), len(seqs[names[0]])) if len(names) == 2 else [tuple(range(total))]:
        if len(names) == 2:
            a, b = iter(seqs[names[0]]), iter(seqs[names[1]])
            order = [next(a) if i in slots else next(b) for i in range(total)]
        else:
            order = seqs[names[0]]
        for kill in range(total + 1):
            if why := ids_run(shards, order, kill, **mutant):
                return why
    return None


# ---------------------------------------------------------------- run


def main():
    failures = []

    def expect(name, bad, die):
        ok = bool(bad) == die
        print(f"{'ok ' if ok else 'BAD'} {name}: {'dies' if bad else 'passes'}" + (f" ({bad[0] if isinstance(bad, list) else bad})" if bad else ""))
        if not ok:
            failures.append(name)

    for mode, f in (("plain", lambda s: s), ("full", full_mode)):
        for same in (False, True):
            expect(f"design, {mode} mode, {'one device' if same else 'two devices'}", crash_order(f(DESIGN), same), False)
    mutants = {
        "unlink-unbarriered": drop("barrier_unlink"),
        "unlink-before-found": unlink_before_found,
        "close-unbarriered": drop("barrier_close"),
        "marker-unsynced": plain("marker"),
        "marker-after-delete": marker_after_delete,
        "close-flush-early": close_flush_early,
    }
    for name, m in mutants.items():
        killed = crash_order(m(DESIGN), False) or crash_order(m(DESIGN), True)
        if name == "unlink-before-found":  # dies in full mode too
            expect(f"mutant {name}, full mode", crash_order(full_mode(m(DESIGN)), False), True)
        expect(f"mutant {name}, plain mode", killed, True)
    expect("close: at the bundle, checked", [x for x in [close_case(False, True)] if x], False)
    expect("close: tail past the bundle, checked", [x for x in [close_case(True, True)] if x], False)
    expect("mutant marker-on-released", [x for x in [close_case(True, False)] if x], True)
    for name, shards in IDS.items():
        expect(f"ids {name}", ids_case(shards), False)
    expect("mutant target-unchecked (held by another)", ids_case(IDS["held by another"], target_checked=False), True)
    expect("mutant id-only (chained)", ids_case(IDS["chained"], by_identity=False), True)
    print("FAIL: " + ", ".join(failures) if failures else "all cases pass, every mutant dies")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
