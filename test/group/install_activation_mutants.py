#!/usr/bin/env python3
"""Mutants for an install's activation order (quest install-activation-reads;
docs/mechanisms/install-activation.md).

Each mutant breaks one guard; install_activation_test's case beside it must fail with it. Usage:
  test/group/install_activation_mutants.py BUILD_DIR NAME     the named case's status with the mutant
  test/group/install_activation_mutants.py BUILD_DIR --list
BUILD_DIR is a configured build of this checkout. The mutant is applied, the test rebuilt and run,
and every file restored. Exits 0 when the test passes (the mutant survives), the test's nonzero
status when it fails, and 127 when the mutant does not apply or does not build, so a
`campaign job submit --fails-without` job passes only on a killed mutant.
"""

import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
INSTALL = "include/strata/group/install.hh"
TARGET = "group_install_activation_test"

RENAMES = (
    "\tfor (const auto& f : p.files) {\n"
    "\t\tconst auto from = std::string(d::files_prefix) + f.name;\n"
    "\t\tif (d::open_if(dir, from)) { dir.replace(from, std::string(bundle_detail::prefix) + f.name); }\n"
    "\t}\n"
)

# name: (the case that kills it, [(file, old, new), ...])
MUTANTS = {
    # strata installs before the set's files replace the replica's own: a reader's view at the
    # bundle names bytes past the replica's volumes (the order this quest fixed).
    "index-first": (
        "reads",
        [
            (INSTALL, RENAMES, ""),
            (INSTALL, "\tclear_damaged(dir);  // the replica", RENAMES + "\tdir.sync_directory();\n\tclear_damaged(dir);  // the replica"),
        ],
    ),
    # The same order under a cut: the index on the device names bytes its volumes lack.
    "index-first-crash": (
        "crash",
        [
            (INSTALL, RENAMES, ""),
            (INSTALL, "\tclear_damaged(dir);  // the replica", RENAMES + "\tdir.sync_directory();\n\tclear_damaged(dir);  // the replica"),
        ],
    ),
}


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 127
    build, name = pathlib.Path(sys.argv[1]), sys.argv[2]
    if name == "--list":
        print("\n".join(f"{n} ({c})" for n, (c, _) in MUTANTS.items()))
        return 0
    if name not in MUTANTS:
        print(f"no mutant {name!r}", file=sys.stderr)
        return 127
    case, edits = MUTANTS[name]
    saved = {}
    try:
        for path, old, new in edits:
            f = ROOT / path
            saved.setdefault(f, f.read_text())
            text = f.read_text()
            if text.count(old) != 1:
                print(f"mutant {name}: {path} does not hold its text once", file=sys.stderr)
                return 127
            f.write_text(text.replace(old, new))
        built = subprocess.run(["cmake", "--build", str(build), "--target", TARGET, "-j", "4"], capture_output=True, text=True, check=False)
        if built.returncode != 0:
            print(built.stdout[-4000:] + built.stderr[-4000:], file=sys.stderr)
            return 127
        run = subprocess.run([str(build / TARGET), case], check=False)
        print(f"mutant {name}: {case} {'fails (killed)' if run.returncode else 'passes (survives)'}")
        return run.returncode
    finally:
        for f, text in saved.items():
            f.write_text(text)
        subprocess.run(["cmake", "--build", str(build), "--target", TARGET, "-j", "4"], capture_output=True, check=False)


if __name__ == "__main__":
    sys.exit(main())
