#!/usr/bin/env python3
"""Mutants for parallel ingest (docs/design/parallel-ingest.md, quest strata-parallel-ingest).

Each mutant breaks one rule; test/parallel_ingest_test.cc must fail with it. Usage:
  test/parallel_ingest_mutants.py BUILD_DIR NAME   one mutant: its test's status
  test/parallel_ingest_mutants.py BUILD_DIR --list
BUILD_DIR is a configured build of this checkout. The mutant is applied, the test rebuilt and run,
and every file restored. Exits 0 when the test passes (the mutant survives), the test's nonzero
status when it fails, and 127 when the mutant does not apply or does not build, so a
`campaign job submit --fails-without` job passes only on a killed mutant.
"""
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
APPLY = "include/strata/core/index_apply.hh"
FLUSH = "include/strata/core/index_flush.hh"
BUFFER = "include/strata/core/index_buffer.hh"
TEST = "parallel_ingest_test"

# name: [(file, text, replacement)]
MUTANTS = {
    # Rule 1 off: a delete naming a frozen buffer's copy is not recorded (two copies survive).
    "rule1-off": [(APPLY, "\tif (c.where == copy::frozen) {", "\tif (false) {")],
    # Rule 1: the deferred delete is dropped at the superseding buffer's freeze.
    "deferred-dropped": [(FLUSH, "(*f)->job->deferred.emplace_back(freeze_number, wbuf::ref_t(ord));", "(void)f;")],
    # Rule 1: the deferred delete applies at the superseding freeze, where no segment exists yet.
    "deferred-at-freeze": [(FLUSH, "(*f)->job->deferred.emplace_back(freeze_number, wbuf::ref_t(ord));", "fence(\"mutant: applied at the freeze\");")],
    # Rule 2 off: the freeze counts the frozen buffers' bytes (freeze points move).
    "rule2-off": [(BUFFER, "if (active_bytes() >= buffer_limit() || active_map_bytes() >= opts_.buffer_share / 4) { return true; }",
                   "if (buffered_bytes() >= buffer_limit() || map_bytes() >= opts_.buffer_share / 4) { return true; }")],
    # Rule 2: the rotate freezes the active buffer at every flush point, not where the serial path does.
    "freeze-always": [(FLUSH, "if (!all && (freeze_owed_ || holds_rejected())) {", "if (!all) {")],
    # Rule 4: the stall at L, so the writer waits with one buffer in flight.
    "stall-at-L": [(FLUSH, "\treturn held / 2 >= limit;", "\treturn held >= limit;")],
    # Rule 4 off: no stall; memory is unbounded.
    "stall-off": [(FLUSH, "\tif (frozen_.empty()) { return false; }\n\tconst std::uint64_t limit", "\tif (true) { return false; }\n\tconst std::uint64_t limit")],
    # A failed build's retry takes a new id (the serial run's segment ids differ).
    "retry-new-id": [(FLUSH, "\t\t\tb.job->reported = false;\n", "\t\t\tb.job->reported = false;\n\t\t\tb.job->ids.front() = cur_.next_segment++;\n")],
    # A failed build stalls nothing: it is installed as if built.
    "failure-ignored": [(FLUSH, "\t\tif (s == build_job::failed) { return true; }\n\t\tif (s != build_job::built) { return false; }",
                         "\t\tif (s == build_job::failed) { frozen_.front()->job->state.store(build_job::built); }\n\t\telse if (s != build_job::built) { return false; }")],
    # N4: a frozen buffer's storage reservation outlives its install (reservations only grow).
    "reservation-kept": [(FLUSH, "\treserved_ -= j.reserved;\n", "")],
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
    saved = {}
    try:
        for path, old, new in MUTANTS[name]:
            f = ROOT / path
            text = saved.setdefault(f, f.read_text())
            if text.count(old) != 1:
                print(f"mutant {name}: {path} does not hold its text once", file=sys.stderr)
                return 127
            f.write_text(text.replace(old, new))
        built = subprocess.run(["cmake", "--build", str(build), "--target", TEST, "-j", "4"], capture_output=True, text=True)
        if built.returncode != 0:
            print(built.stdout[-4000:] + built.stderr[-4000:], file=sys.stderr)
            return 127
        run = subprocess.run([str(build / TEST)])
        print(f"mutant {name}: the test {'fails (killed)' if run.returncode else 'passes (survives)'}")
        return run.returncode
    finally:
        for f, text in saved.items():
            f.write_text(text)
        subprocess.run(["cmake", "--build", str(build), "--target", TEST, "-j", "4"], capture_output=True)


if __name__ == "__main__":
    sys.exit(main())
