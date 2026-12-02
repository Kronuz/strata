#!/usr/bin/env python3
"""Crash-order model of refound.md's identity switch (strata:645cbac7, D2, D3, Lifecycle).

The semantics are faultfs's (faultlab/faultfs/filesystem.h:180-186, 283-292, 441-460): on macOS
in plain mode a sync pushes its change into the drive's cache, where a power cut may drop it; a
full sync (F_FULLFSYNC) settles everything pushed on that device; devices are independent (the
group tests' world has host_disk for the journal and dir_disk for the index, world.hh:310-314).
No ordering point is modeled: the design names none between these steps. A kill keeps every
change, so its outcomes are the prefixes.

Each step is (device, fact, sync). Recovery classifies what survived:
  marker present  -> forward: refound_finish, then the target's open (needs strata's H = P_b);
  no marker       -> exactly one of the old group (openable: its journal holds H) or the new one.
Exit status: 0 when the variant named "expect pass" passes and each "expect fail" fails.
"""
from __future__ import annotations

import itertools
import sys
from dataclasses import dataclass


@dataclass(frozen=True)
class Step:
    device: str  # 'J' the journal host's device, 'I' the index directory's device
    fact: str  # what the step makes true once it survives
    sync: str  # 'plain' or 'full': how the step's own sync is issued


def plain_mode(steps: list[Step]) -> list[Step]:
    return steps


def full_mode(steps: list[Step]) -> list[Step]:
    return [Step(s.device, s.fact, "full") for s in steps]


# The design as written: D3's two full barriers, both on the index's device.
DESIGN = [
    Step("J", "old_log_through_Pb", "plain"),  # the old group's entries through P_b (a lone voter's commits)
    Step("I", "strata_at_Pb", "full"),  # D3: the close checkpoint's strata commit
    Step("J", "old_closed", "plain"),  # the close's checkpoint publication and table record
    Step("I", "marker", "full"),  # D2/D3: rf.tmp synced, renamed, directory synced
    Step("J", "old_deleted", "plain"),  # Marked -> Left: Host::delete_group
    Step("J", "new_founded", "plain"),  # Left -> Founded: create_from_capture
    Step("I", "marker_unlinked", "plain"),  # Opening -> Serving new
]

# The same order with a full barrier on the journal's device before strata's commit and before
# the marker's unlink (the fix this review asks for).
FIXED = [
    Step("J", "old_log_through_Pb", "full"),
    Step("I", "strata_at_Pb", "full"),
    Step("J", "old_closed", "plain"),
    Step("I", "marker", "full"),
    Step("J", "old_deleted", "plain"),
    Step("J", "new_founded", "full"),  # a full barrier on J once the found returns: covers the delete too
    Step("I", "marker_unlinked", "plain"),
]


def without_strata_barrier(steps: list[Step]) -> list[Step]:
    """C1's `plain-capture` mutant: D3's barrier on strata's commit dropped (plain fsync)."""
    return [Step(s.device, s.fact, "plain") if s.fact == "strata_at_Pb" else s for s in steps]


def survivors(steps: list[Step], done: int, same_device: bool) -> list[frozenset[str]]:
    """Every set of facts a power cut after `done` steps may leave."""
    dev = (lambda d: "D") if same_device else (lambda d: d)
    settled: set[str] = set()
    pending: list[str] = []
    pending_dev: dict[str, str] = {}
    for s in steps[:done]:
        pending.append(s.fact)
        pending_dev[s.fact] = dev(s.device)
        if s.sync == "full":  # device-wide flush: everything pushed on this device settles
            for f in list(pending):
                if pending_dev[f] == dev(s.device):
                    settled.add(f)
                    pending.remove(f)
    out = []
    for r in range(len(pending) + 1):
        for kept in itertools.combinations(pending, r):
            out.append(frozenset(settled | set(kept)))
    return out


def classify(facts: frozenset[str]) -> tuple[bool, str]:
    marker = "marker" in facts and "marker_unlinked" not in facts
    old_present = "old_deleted" not in facts  # the old group predates the switch
    # The old group opens only if its journal holds strata's head (journal-binding D2).
    old_openable = old_present and ("old_log_through_Pb" in facts or "strata_at_Pb" not in facts)
    new_present = "new_founded" in facts
    if marker:
        if "strata_at_Pb" not in facts:
            return False, "marker kept, strata's commit lost: the base is past H (D3's case)"
        return True, "marker: recovery goes forward to the new group"
    if "marker" not in facts:  # the marker never survived: before the commit point
        if new_present:
            return False, "no marker ever, yet a new group: impossible order"
        if old_openable:
            return True, "before the marker: the old group whole"
        return False, "before the marker: the old group refused (strata's commit kept, its journal's tail lost)"
    # the marker was written and unlinked
    if new_present and old_present:
        return False, "BOTH: the new group and the old one, no marker to refuse the old id's open"
    if new_present:
        return True, "after the unlink: the new group whole"
    if old_present:
        return (True, "after the unlink: the old group whole") if old_openable else (False, "after the unlink: the old group refused, no new group")
    return False, "NEITHER: the old group deleted, the new one lost, the marker (and the bundle's state) gone"


def run(name: str, steps: list[Step], same_device: bool) -> list[str]:
    bad: list[str] = []
    for done in range(len(steps) + 1):
        for facts in survivors(steps, done, same_device):
            ok, why = classify(facts)
            if not ok:
                last = steps[done - 1].fact if done else "-"
                bad.append(f"  cut after step {done} ({last}): kept {sorted(facts)} -> {why}")
    # A kill keeps every change: its outcomes are the prefixes.
    for done in range(len(steps) + 1):
        ok, why = classify(frozenset(s.fact for s in steps[:done]))
        if not ok:
            bad.append(f"  kill after step {done}: {why}")
    print(f"{name}: {'FAIL' if bad else 'pass'} ({len(bad)} bad outcomes)")
    seen = set()
    for line in bad:
        key = line.split("->", 1)[1]
        if key not in seen:  # one example per kind of failure
            seen.add(key)
            print(line)
    return bad


def main() -> int:
    results = {
        ("design, plain mode, two devices", "fail"): run("design, plain mode, two devices", plain_mode(DESIGN), False),
        ("design, plain mode, one device", "fail"): run("design, plain mode, one device", plain_mode(DESIGN), True),
        ("design, full mode, two devices", "pass"): run("design, full mode, two devices", full_mode(DESIGN), False),
        ("fixed, plain mode, two devices", "pass"): run("fixed, plain mode, two devices", plain_mode(FIXED), False),
        ("fixed, plain mode, one device", "pass"): run("fixed, plain mode, one device", plain_mode(FIXED), True),
    }
    # `plain-capture`: the marker's own full sync on the index's device settles strata's earlier
    # plain commit there (a device flush), so dropping D3's first barrier adds no failure: the
    # mutant survives every cut, in the design and in the fixed order alike.
    mutant = run("mutant plain-capture on the fixed order, plain mode, two devices", without_strata_barrier(FIXED), False)
    mutant_one = run("mutant plain-capture on the fixed order, plain mode, one device", without_strata_barrier(FIXED), True)
    reasons = lambda bad: {line.split("->", 1)[1] for line in bad}
    design_mutant = run("mutant plain-capture on the design, plain mode, two devices", without_strata_barrier(DESIGN), False)
    status = 0
    for (name, expect), bad in results.items():
        if (expect == "pass") != (not bad):
            print(f"UNEXPECTED: {name} expected to {expect}")
            status = 1
    if mutant or mutant_one:
        print("UNEXPECTED: the plain-capture mutant was killed on the fixed order")
        status = 1
    if reasons(design_mutant) != reasons(results[("design, plain mode, two devices", "fail")]):
        print("UNEXPECTED: the plain-capture mutant changed the design's failure kinds")
        status = 1
    print("plain-capture mutant: survives (D3's barrier on strata's commit is subsumed by the marker's full sync)" if status == 0 else "")
    return status


if __name__ == "__main__":
    sys.exit(main())
