#!/usr/bin/env python3
"""Mutants for compatibility within one major (docs/mechanisms/compatibility.md).

Each mutant removes one refusal; its test must fail with it. Usage:
  test/compat/mutants.py BUILD_DIR NAME     one mutant: its test's status
  test/compat/mutants.py BUILD_DIR --list
BUILD_DIR is a configured build of this checkout. The mutant is applied, its test rebuilt and run,
and every file restored. Exits 0 when the test passes (the mutant survives), the test's nonzero
status when it fails, and 127 when the mutant does not apply or does not build, so a
`campaign job submit --fails-without` job passes only on a killed mutant.
"""
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
ROOT_APP = "include/strata/placement/root.hh"
LOG = "include/strata/core/manifest_log.hh"
OPEN = "include/strata/core/index_open.hh"
GROUP = "include/strata/group/group.hh"

LATE_STATE_DECODE = [
    (GROUP, "\t\tauto state = app_->decode(b.state);\n\t\treturn {std::move(b), std::move(state)};", "\t\treturn {std::move(b), state_type{}};"),
    (GROUP, "\t\tstate_ = std::move(state);", "\t\tstate_ = b.state.empty() ? std::move(state) : app_->decode(b.state);"),
]

STAGE_REFUSAL = """				try {
					throw;
				} catch (const ::strata::unsupported& e) {
					std::lock_guard lock(mu_);
					stage_refusal_ = e.what();  // a newer source's files: named, the leader's retry stays refused
				} catch (...) {}
"""

# name: (target, args, [(file, old, new), ...])
MUTANTS = {
    # F8 (A2): the root applies a command it cannot read as an `invalid` no-op.
    "unsupported-as-noop": ("compat_root_fence_test", ["1"], [(ROOT_APP, "\t\t\tc = decode_command(e.command);\n\t\t} catch (const corrupt_record&) {",
                                                               "\t\t\tc = decode_command(e.command);\n\t\t} catch (const std::exception&) {")]),
    # W1 (A3): a manifest log of a newer files version is read as this one, then appended to or
    # rolled back over to an older version.
    "newer-log-read": ("compat_test", ["writers"], [(LOG, "\twindow.check<unsupported_index>(v);", "\t(void)0;")]),
    # D1 (F1): a fallback open takes a newer log as damage and rolls it back over at this version.
    "fallback-newer-as-damage": ("compat_test", ["t2-log"], [(OPEN, "\t\t} catch (const unsupported&) {\n\t\t\tthrow;", "\t\t} catch (const unsupported&) {\n\t\t\tnewest = top;")]),
    # D1 (F2): the bundle's application state decoded only at adopt, after the stage activated and
    # the file set was recovered, so a newer state is refused after bytes changed.
    "late-state-decode": ("compat_group_state_test", ["install"], LATE_STATE_DECODE),
    "late-state-decode-recovery": ("compat_group_state_test", ["recovery"], LATE_STATE_DECODE),
    # D1 (F3): the re-found marker's base judged by its bundle alone, so a newer application state
    # is read as empty and the target founded over it.
    "refound-base-decode-only": ("compat_group_state_test", ["refound"], [(GROUP, "\t\t\t\tauto base = decode_whole(b.marker->bundle);", "\t\t\t\tauto base = whole{decode(b.marker->bundle), state_type{}};")]),
    # D1 (N1): a staged log of a newer version fails the stage unnamed, as any other failure.
    "stage-refusal-unnamed": ("compat_group_state_test", ["stage"], [(GROUP, STAGE_REFUSAL, "")]),
    # D1, U4: an STRLOG block of another version is left to the tail rule.
    "block-version-unchecked": ("compat_test", ["t2-log"], [(LOG, "\tcheck_log_blocks(bytes, log_stream(uuid, g));\n", "")]),
}


def main() -> int:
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
    target, args, edits = MUTANTS[name]
    saved: dict[pathlib.Path, str] = {}
    try:
        for path, old, new in edits:
            f = ROOT / path
            text = f.read_text()
            saved.setdefault(f, text)
            if text.count(old) != 1:
                print(f"mutant {name}: {path} does not hold its text once", file=sys.stderr)
                return 127
            f.write_text(text.replace(old, new))
        if subprocess.run(["cmake", "--build", str(build), "--target", target]).returncode != 0:
            print(f"mutant {name}: the build failed", file=sys.stderr)
            return 127
        status = subprocess.run([str(build / target), *args]).returncode
        print(f"mutant {name}: {target} {' '.join(args)} exited {status}")
        return status
    finally:
        for f, text in saved.items():
            f.write_text(text)


if __name__ == "__main__":
    sys.exit(main())
