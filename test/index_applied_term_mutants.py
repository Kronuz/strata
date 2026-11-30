#!/usr/bin/env python3
"""Mutants for the applied term (docs/mechanisms/applied-term.md, quest strata-applied-term).

Each mutant breaks one claim; its test must fail with it. Usage:
  test/index_applied_term_mutants.py BUILD_DIR NAME   one mutant: its test's status
  test/index_applied_term_mutants.py BUILD_DIR --list
BUILD_DIR is a configured build of this checkout. The mutant is applied, its test rebuilt and run,
and every file restored. Exits 0 when the test passes (the mutant survives), the test's nonzero
status when it fails, and 127 when the mutant does not apply or does not build, so a
`campaign job submit --fails-without` job passes only on a killed mutant.
"""
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
LOG = "include/strata/core/manifest_log.hh"
OPEN = "include/strata/core/index_open.hh"
APPLY = "include/strata/core/index_apply.hh"
COMMIT = "include/strata/core/index_commit.hh"
INSTALL = "include/strata/core/index_checkpoint.hh"
INDEX_TEST = ("index_test", ["applied-term"])
LOG_TEST = ("manifest_log_test", [])

# name: (test, [(file, text, replacement)])
MUTANTS = {
    # A1: the reopen drops the term the log holds.
    "reopen-drops-term": (INDEX_TEST, [(OPEN, "{m_.applied_index, m_.applied_count}, m_.applied_term};", "{m_.applied_index, m_.applied_count}, 0};")]),
    # A1: the commit writes no term.
    "commit-drops-term": (INDEX_TEST, [(COMMIT, "\tv[sc::applied_term] = cur_.applied_term;\n", "")]),
    # A1 (crash): the edit carries the head's term, not the one applied with its position.
    "term-from-head": (INDEX_TEST, [(COMMIT, "v[sc::applied_term] = cur_.applied_term;", "v[sc::applied_term] = m_.applied_term;")]),
    # A1: an unchanged term is written anyway.
    "term-always-written": (INDEX_TEST, [(COMMIT, "\t\tif (target[i] != head[i]) {\n", "\t\tif (target[i] != head[i] || i == files::log_scalar::applied_term) {\n")]),
    # A1b: apply moves the position without its term (an empty transaction at a NoOp included).
    "apply-keeps-term": (INDEX_TEST, [(APPLY, "\t\tcur_.applied_term = term;  // with its position, so one commit's edit carries both\n", "")]),
    # A1: an install keeps the target's term.
    "install-keeps-term": (INDEX_TEST, [(INSTALL, "\t\tcur_.applied_term = theirs.applied_term;  // the source's, with its position\n", "")]),
    # A1: a lower term at a new position is accepted.
    "lower-term-accepted": (INDEX_TEST, [(APPLY, "if (term < cur_.applied_term) {", "if (false) {")]),
    # A1 (review N2): another term at the applied log index is accepted.
    "same-index-other-term": (INDEX_TEST, [(APPLY, "if (at.index == cur_.applied.index && term != cur_.applied_term) {", "if (false) {")]),
    # A1 (review N1): a logged index records a term given with a position.
    "logged-term-accepted": (INDEX_TEST, [(APPLY, "if (term && (at == files::position{} || logged_)) {", "if (term && at == files::position{}) {")]),
    # A1: an old manifest is refused.
    "pre-term-refused": (LOG_TEST, [(LOG, "if (v != version && v != pre_term_version) {", "if (v != version) {")]),
    # A1: an old manifest's edit masks read in this version's order.
    "pre-term-unwidened": (LOG_TEST, [(LOG, "\tif (v != pre_term_version) { return raw >> log_scalar::count", "\tif (true) { return raw >> log_scalar::count")]),
    # A1: an old manifest is appended to, not rolled over.
    "pre-term-appended": (INDEX_TEST, [(OPEN, "lr.dirty || lr.version != files::version || ", "lr.dirty || ")]),
}


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 127
    build, name = pathlib.Path(sys.argv[1]), sys.argv[2]
    if name == "--list":
        print("\n".join(MUTANTS))
        return 0
    if name not in MUTANTS:
        print(f"no mutant {name!r}", file=sys.stderr)
        return 127
    (target, args), edits = MUTANTS[name]
    saved = {}
    try:
        for path, old, new in edits:
            f = ROOT / path
            text = saved.setdefault(f, f.read_text())
            if text.count(old) != 1:
                print(f"mutant {name}: {path} does not hold its text once", file=sys.stderr)
                return 127
            f.write_text(text.replace(old, new))
        built = subprocess.run(["cmake", "--build", str(build), "--target", target, "-j", "4"], capture_output=True, text=True)
        if built.returncode != 0:
            print(built.stdout[-4000:] + built.stderr[-4000:], file=sys.stderr)
            return 127
        run = subprocess.run([str(build / target), *args])
        print(f"mutant {name}: the test {'fails (killed)' if run.returncode else 'passes (survives)'}")
        return run.returncode
    finally:
        for f, text in saved.items():
            f.write_text(text)
        subprocess.run(["cmake", "--build", str(build), "--target", target, "-j", "4"], capture_output=True)


if __name__ == "__main__":
    sys.exit(main())
