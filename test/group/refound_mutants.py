#!/usr/bin/env python3
"""Mutants for strata::group's re-found (docs/design/refound.md, C1 to C4).

Each mutant removes one check, flush or order; refound_test's case beside it must fail with it. Usage:
  test/group/refound_mutants.py BUILD_DIR NAME [CASE ...]   the case's status with the mutant
  test/group/refound_mutants.py BUILD_DIR --list
CASE replaces the mutant's own case (refound_test's arguments). BUILD_DIR is configured here
(Ninja, Release) when it holds no build. group_refound_test is built whole first, then the mutant
applied, rebuilt and run, and every file restored; a `journal:` file is the build's journal
source. Exits 0 when the case passes (the mutant survives), the case's nonzero status when it
fails, and 127 when the build, the mutant or its rebuild fails, so a `campaign job submit
--fails-without` job passes only on a killed mutant.
"""
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
REFOUND = "include/strata/group/refound.hh"
MARKER = "include/strata/group/refound_marker.hh"
GROUP = "include/strata/group/group.hh"
INSTALL = "include/strata/group/install.hh"
REPAIR = "include/strata/group/repair.hh"
STORAGE = "include/strata/core/index_storage.hh"
CHECKPOINT = "include/strata/core/index_checkpoint.hh"
TARGET = "group_refound_test"
JOURNAL = "journal:"  # a file of the build's journal source (BUILD_DIR/_deps/journal-src)

# name: (the case's arguments that kill it, [(file, old, new), ...])
MUTANTS = {
    # C1: a checkpoint commits strata at P_b with the log's tail in the journal drive's cache
    # (journal older): the close's or an ordinary one's. Also kills `close-cut 16` and
    # `checkpoint-cut 16` (plain, two disks).
    "close-unbarriered": ("crash plain", [(GROUP,
        "\t\tcommit_at(b.position, [&] {\n", "\t\tcommit_at(0, [&] {\n")]),
    # C1: a checkpoint's strata commit left in the index drive's cache while the journal's drive
    # writes its record out (the checkpoint's or the close's): the log forgets what the index
    # lacks (index older). Also kills `close-cut 16` and `checkpoint-cut 16`.
    "close-index-unflushed": ("crash seed=1 plain two power split index", [(GROUP,
        "\t\t});\n\t\tsettle(files_.io());\n", "\t\t});\n")]),
    # C1: the journal flushed once at the close's start, not before each checkpoint's commit: a
    # write placed during the close's checkpoints is past it. checkpoint-cut checks each
    # checkpoint's settle (journal 0, index 1 here); `crash plain` places no write there.
    "close-flush-early": ("checkpoint-cut 16", [(GROUP,
        "\t\tcommit_at(b.position, [&] {\n", "\t\tcommit_at(0, [&] {\n"), (GROUP,
        "\ttask::task<void> close(cs::Close mode = cs::Close::now) {\n\t\tclosing_.store(true);\n",
        "\ttask::task<void> close(cs::Close mode = cs::Close::now) {\n\t\tclosing_.store(true);\n\t\tloop_->host().flush_device();\n")]),
    # D199: a release commits strata at its applied position, past its durable head, with no
    # journal call first (journal older on two disks); release-cut checks by value that no
    # release moves the head.
    "release-moves-head": ("release-cut 8", [(GROUP,
        "\t\t\tif (head_moves()) { return step::done; }\n\t\t\ttry {\n\t\t\t\tix_->release(generation);\n",
        "\t\t\ttry {\n\t\t\t\tix_->release(generation);\n"), (GROUP,
        "\t\t\tif (head_moves()) { return step::done; }\n\t\t\ttry {\n\t\t\t\trelease_pin(*ix_, gone->pin);\n",
        "\t\t\ttry {\n\t\t\t\trelease_pin(*ix_, gone->pin);\n")]),
    # D199 rule table: two devices in plain mode lose their device flush (journal before a head
    # move, index before the base moves): a cut refuses the reopen.
    "two-devices-unflushed": ("checkpoint-cut 16", [(GROUP,
        "\t\t} else {\n\t\t\tio.flush_device();\n\t\t}\n", "\t\t}\n")]),
    # D199 rule table: one device loses its barrier. The cut cases on one disk do not see it (the
    # journal's ordered turns and strata's leading points order one device too); the rule table
    # checks the call by value.
    "one-device-unbarriered": ("rule-table", [(GROUP,
        "\t\tif (named.one_device) {\n\t\t\tio.order_files_and_directory({});\n\t\t} else {\n",
        "\t\tif (named.one_device) {\n\t\t} else {\n")]),
    # D199 rule table, one cell swapped: one device in plain mode flushes instead of ordering.
    "one-device-flushed": ("rule-table", [(GROUP,
        "\t\tif (named.one_device) {\n\t\t\tio.order_files_and_directory({});\n",
        "\t\tif (named.one_device) {\n\t\t\tio.flush_device();\n")]),
    # D199 rule table: full mode flushes as two plain devices do.
    "full-flushed": ("rule-table", [(GROUP,
        "\t\tif (named.full) { return; }\n", "")]),
    # D197: an install's activation commits strata at the image's boundary with no journal flush
    # first: a cut that loses the journal's cache holds no group under strata's head.
    "activation-unflushed": ("release-cut 64", [(GROUP,
        "\t\t\tif (commit_at(b.position, [&] { return ::strata::group::resume(files_.io(), b, *ix_); })) {\n",
        "\t\t\tif (commit_at(0, [&] { return ::strata::group::resume(files_.io(), b, *ix_); })) {\n")]),
    # Removals row 1 (F1): retired set files unlinked once their superseding bundle publishes,
    # before a journal flush covers it: a cut that loses the journal's cache restores a bundle that
    # names a removed file (damaged).
    "retire-unflushed": ("retire-cut 4", [(GROUP,
        "\t\tthrough = std::min(through, journal_settled_.load());\n", "")]),
    # Removals row 3 (F2): a kill's reopen removes the set names its restored bundle omits with that
    # bundle in the journal drive's cache only: a cut that loses it restores one that names a
    # removed file (damaged).
    "recover-unflushed": ("kill-cut 4", [(GROUP,
        "\t\t\tfiles_.recover(b.files, [this] { settle_journal(); });\n", "\t\t\tfiles_.recover(b.files);\n")]),
    # Removals rows 5-9 (F3): the damage marker's reason synced, not ordered ahead of its rename: a
    # cut keeps the marker without its reason.
    "damage-reason-unordered": ("quarantine-cut 64", [(REPAIR,
        "\t\t\tkronuz::journal::File* const written[] = {f.get()};\n\t\t\tdir.order_files_and_directory(written);\n",
        "\t\t\tf->sync();\n")]),
    # Removals rows 5-6 (F3): the damage marker's rename not ordered ahead of the quarantine's
    # set-aside renames: a cut keeps them and loses the marker (refused: the index is older than
    # the journal).
    "damage-rename-unordered": ("quarantine-cut 32", [(REPAIR,
        "\t\tdir.replace(d::marker_tmp, d::marker);\n\t}\n\tdir.order_files_and_directory({});\n",
        "\t\tdir.replace(d::marker_tmp, d::marker);\n\t}\n")]),
    # Removals rows 5-6 on the restart (review v5 C1): a replica found already marked returns with
    # no ordering point, so a killed open's unordered rename falls in the reopen's quarantine's
    # epoch: a cut keeps the set-aside renames and loses the marker (refused).
    "damage-marked-unordered": ("quarantine-kill-cut", [(REPAIR,
        "\tif (!marked_damaged(dir)) {\n",
        "\tif (marked_damaged(dir)) { return; }\n\t{\n")]),
    # Removals rows 16-18 (F4): strata's reclaim removes what a new head dropped with the head not
    # ordered ahead. An edit's sync_data orders itself (a barrier on plain macOS, durable elsewhere),
    # so mid-cut cannot see it; a rollover's head is a rename that a plain macOS directory fsync
    # leaves unordered: a cut keeps the removal and loses the rename (damaged). faultfs reaches that
    # state only by the name coin, which `roll-cut 32` draws (seeds 9, 10 and 16 on the serial path).
    "reclaim-unordered": ("roll-cut 32", [(STORAGE,
        "\tif (!reclaim_.empty() && bytes && !order_reclaim()) { return 0; }\n", "")]),
    # Removals row 16 (F4): retain queues the files a new head dropped and keeps the queue ordered,
    # so reclaim places no point after a rollover's rename: a cut keeps the removal and loses the
    # rename (as reclaim-unordered).
    "queue-unordered": ("roll-cut 32", [(CHECKPOINT,
        "\tif (!out.empty() && !head_ordered_) { reclaim_ordered_ = false; }  // their removal waits for a point\n", "")]),
    # Removals row 19 (F4): retention's gate syncs the open's inherited head, not ordering it ahead
    # of the removals it allows (and reclaim takes it as ordered): a cut keeps a removal and loses
    # the head (damaged).
    "inherited-unordered": ("kill-cut 4", [(STORAGE,
        "\t\t\tio_->order_files_and_directory({&f, 1});\n", "\t\t\tio_->sync_files_and_directory({&f, 1});\n")]),
    # D197: a learner's complete stage left in the index drive's cache when it answers validated,
    # so consensus records the image as the journal's base: a cut loses the stage (index older).
    "install-unflushed": ("release-cut 2", [(GROUP,
        "\t\t\t\tsettle(files_.io());\n\t\t\t\tok = true;\n", "\t\t\t\tok = true;\n")]),
    # D197: the activation's strata install not ordered ahead of the stage's removal: a cut keeps
    # the removals and loses the install (the learner below the journal's base, or P_b > P_H).
    "activation-unordered": ("release-cut 64", [(INSTALL,
        "\t\tdir.order_files_and_directory({});\n\t\tdir.remove(std::string(d::strata_prefix) + p.strata.front().name);\n",
        "\t\tdir.remove(std::string(d::strata_prefix) + p.strata.front().name);\n")]),
    # C1: a found recovered after a kill (its record in the drive's cache) and the marker unlinked
    # unflushed: a later power cut loses the found with the marker gone.
    "unlink-unbarriered": ("crash plain kill", [(GROUP,
        "\t\t\t\t\t\t\tif (!founded) { settle_journal(); }\n",
        "")]),
    # C1: journal's found not durable on return (its four device flushes gone: the founding table
    # commits' and its publication turn's), so nothing flushes before the marker's unlink.
    "found-unflushed": ("crash plain after", [(JOURNAL + "include/journal/host.h",
        "\t\tfiles.clear();\n\t\tif (founding) { io_->flush_device(); }\n",
        "\t\tfiles.clear();\n"), (JOURNAL + "include/journal/host.h",
        "\t\tio_->sync_directory();\n\t\tif (founding) { io_->flush_device(); }\n",
        "\t\tio_->sync_directory();\n"), (JOURNAL + "include/journal/journal.h",
        "token, founding_ ? TurnOrder::flushed : TurnOrder::none);", "token, TurnOrder::none);")]),
    # C1: the marker written without its device flush, then the old group deleted.
    "marker-unsynced": ("crash plain", [(MARKER,
        "\tdir.sync_directory();\n\tdir.flush_device();\n",
        "\tdir.sync_directory();\n")]),
    # Removals row 24 (review v5 C5): refound_finish leaves the old group with a killed re-found's
    # marker in the index drive's cache: a cut loses the marker after the old group's delete.
    "finish-unflushed": ("refound-kill-cut", [(REFOUND,
        "\tif (!m) { co_return; }\n\tdirectory.sync_directory();\n\tdirectory.flush_device();\n",
        "\tif (!m) { co_return; }\n")]),
    # D197 row 7 (review N2; D199): a close's release of its held pins commits strata past its head
    # with no journal call first (journal older); held-cut checks the head by value.
    "held-moves-head": ("held-cut", [(GROUP,
        "\t\t\tif (head_moves()) { return; }\n", "")]),
    # C1: the marker's bytes synced, not ordered ahead of its rename: a plain power cut keeps a torn `rf`.
    "marker-unordered": ("marker-cut", [(MARKER,
        "\t\tjn::File* const written[] = {f.get()};\n\t\tdir.order_files_and_directory(written);\n",
        "\t\tf->sync();\n")]),
    # C1: the old group left before its marker is written.
    "marker-after-delete": ("crash full kill", [(REFOUND,
        "\twrite_marker(directory, m);\n\tco_await refound_detail::leave_old(l, m);\n",
        "\tco_await refound_detail::leave_old(l, m);\n\twrite_marker(directory, m);\n")]),
    # C1: the marker unlinked before the found is durable.
    "unlink-before-found": ("crash full kill", [(GROUP,
        "\t\t\t\tco_await driver.create_from_capture(",
        "\t\t\t\tco_await on_chore([&] { remove_marker(files_.io()); });\n\t\t\t\tco_await driver.create_from_capture(")]),
    # C1, chained ids: refound_finish leaves the old id whatever group the host holds there.
    "id-only": ("chained", [(REFOUND,
        " && entry && entry->incarnation == m.old_incarnation) { co_await",
        " && entry) { co_await")]),
    # C3: the found stores no artifact; the target opens from the marker, a restart from nothing.
    "found-empty": ("records", [(GROUP,
        "source{encode(base), 0, base.position, base.term, 0}",
        "source{std::string(), 0, base.position, base.term, 0}")]),
    # C3: the close-at-bundle check goes: a close that left a `none` write past it is marked.
    "marker-on-released": ("released", [(REFOUND,
        "\tif (l.host().status(old.id()) != jn::GroupStatus::closed || !entry || !old.closed_record() || old.strata().applied().index != b.position ||\n\t\told.strata().applied_term() != b.term) {\n",
        "\tif (!entry) {\n")]),
    # C2 (b): R's identity check gone and the target given the old identities: the old copy's
    # hello matches the new group's.
    "identity-kept": ("old-copy", [(REFOUND,
        '\tif (theirs.configuration == mine.configuration) { return "the target\'s configuration identity is the old group\'s"; }\n',
        ""), ("test/group/refound_test.cc",
        "\tauto target = fresh(gid);\n\tw.shut(x, false);\n",
        ("\tauto target = fresh(gid);\n\ttarget.options.configuration.cluster = x.p->g->configuration().cluster;\n"
         "\ttarget.options.configuration.configuration = x.p->g->configuration().configuration;\n\tw.shut(x, false);\n"))]),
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
    if len(sys.argv) > 3:
        case = " ".join(sys.argv[3:])
    saved = {}
    try:
        for file, old, new in edits:
            f = out / "_deps/journal-src" / file[len(JOURNAL):] if file.startswith(JOURNAL) else ROOT / file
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
        run = subprocess.run([str(out / TARGET), *case.split()], check=False)
        print(f"mutant {name}: {case} {'fails (killed)' if run.returncode else 'passes (survives)'}")
        return run.returncode
    finally:
        for f, text in saved.items():
            f.write_text(text)
        build(out)


if __name__ == "__main__":
    sys.exit(main())
