#!/usr/bin/env python3
"""Mutants for strata::group's re-found (docs/design/refound.md, C4).

Each mutant removes one of R's checks; refound_test's case beside it must fail with it. Usage:
  test/group/refound_mutants.py BUILD_DIR NAME     the named case's status with the mutant
  test/group/refound_mutants.py BUILD_DIR --list
BUILD_DIR is configured here (Ninja, Release) when it holds no build. group_refound_test is built
whole first, then the mutant applied, rebuilt and run, and every file restored. Exits 0 when the
case passes (the mutant survives), the case's nonzero status when it fails, and 127 when the
build, the mutant or its rebuild fails, so a `campaign job submit --fails-without` job passes
only on a killed mutant.
"""
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
REFOUND = "include/strata/group/refound.hh"
TARGET = "group_refound_test"

# name: (the case that kills it, [(file, old, new), ...])
MUTANTS = {
    # The old group's membership goes unchecked: a group of two voters closes and is marked.
    "voters-unchecked": ("two-voters", [(REFOUND,
        '\tif (!lone) { return "the group is not a lone voter of this node"; }\n',
        "")]),
    # D4's check goes: a target id another group holds is taken, so two shards can swap ids.
    "target-unchecked": ("held", [(REFOUND,
        "\tif (target.id != old.id() && (l.host().status(target.id) != jn::GroupStatus::none || l.find(target.id))) {\n",
        "\tif (false) {\n")]),
}


def build(path):
    return subprocess.run(["cmake", "--build", str(path), "--target", TARGET, "-j", "4"], capture_output=True, text=True, check=False)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 127
    out, name = pathlib.Path(sys.argv[1]), sys.argv[2]
    if name == "--list":
        print("\n".join(f"{n} ({c})" for n, (c, _) in MUTANTS.items()))
        return 0
    if name not in MUTANTS:
        print(f"no mutant {name!r}", file=sys.stderr)
        return 127
    if not (out / "build.ninja").exists():
        cmd = ["cmake", "-G", "Ninja", "-S", str(ROOT), "-B", str(out), "-DCMAKE_BUILD_TYPE=Release"]
        if subprocess.run(cmd, capture_output=True, check=False).returncode != 0:
            return 127
    whole = build(out)
    if whole.returncode != 0:
        print(whole.stdout[-4000:] + whole.stderr[-4000:], file=sys.stderr)
        return 127
    case, edits = MUTANTS[name]
    saved = {}
    try:
        for file, old, new in edits:
            f = ROOT / file
            saved.setdefault(f, f.read_text())
            text = f.read_text()
            if text.count(old) != 1:
                print(f"mutant {name}: {file} does not hold its text once", file=sys.stderr)
                return 127
            f.write_text(text.replace(old, new))
        built = build(out)
        if built.returncode != 0:
            print(built.stdout[-4000:] + built.stderr[-4000:], file=sys.stderr)
            return 127
        run = subprocess.run([str(out / TARGET), case], check=False)
        print(f"mutant {name}: {case} {'fails (killed)' if run.returncode else 'passes (survives)'}")
        return run.returncode
    finally:
        for f, text in saved.items():
            f.write_text(text)
        build(out)


if __name__ == "__main__":
    sys.exit(main())
