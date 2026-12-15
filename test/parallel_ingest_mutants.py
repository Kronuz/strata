#!/usr/bin/env python3
"""Mutants for parallel ingest (docs/design/parallel-ingest.md, quest strata-parallel-ingest).

Each mutant breaks one rule; its test (parallel_ingest_test unless TESTS names another, with its arguments) must fail
with it, or hang past HANG seconds, which counts as a failure. Usage:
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
OPEN = "include/strata/core/index_open.hh"
COMMIT = "include/strata/core/index_commit.hh"
CHECKPOINT = "include/strata/core/index_checkpoint.hh"
MERGE = "include/strata/core/index_merge.hh"
GROUP = "include/strata/group/group.hh"
CATALOG_PIN = "include/strata/core/catalog_pin.hh"
EXECUTOR = "include/strata/core/executor.hh"
TEST = "parallel_ingest_test"
HANG = 120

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
    "freeze-always": [(FLUSH, "if (!all && !through && (freeze_owed_ || holds_rejected())) {", "if (!all && !through) {")],
    # Rule 4: the stall at L, so the writer waits with one buffer in flight.
    "stall-at-L": [(FLUSH, "\treturn held / 2 >= limit;", "\treturn held >= limit;")],
    # Rule 4 off: no stall; memory is unbounded.
    "stall-off": [(FLUSH, "\tif (frozen_.empty()) { return false; }\n\tconst std::uint64_t limit", "\tif (true) { return false; }\n\tconst std::uint64_t limit")],
    # A failed build's retry takes a new id (the serial run's segment ids differ).
    "retry-new-id": [(FLUSH, "\t\t\tb.job->reported = false;\n", "\t\t\tb.job->reported = false;\n\t\t\tb.job->ids.front() = cur_.next_segment++;\n")],
    # A failed build's rerun keeps what the failed attempt left under the freeze's ids (EEXIST).
    "leftover-kept": [(FLUSH, "\tdiscard_outputs(*io_, j);\n\tsync_dir();\n", "\tsync_dir();\n")],
    # A closed group keeps its index's build notifier (its heap past the bound).
    "notifier-kept": [(GROUP, "\t\tgroup_access<layout>::clear(built_);\n\t\tbuilt_.reset();\n", "")],
    # A failed build stalls nothing: it is installed as if built.
    "failure-ignored": [(FLUSH, "\t\tif (s == build_job::failed) { return true; }\n\t\tif (s != build_job::built) { return false; }",
                         "\t\tif (s == build_job::failed) { frozen_.front()->job->state.store(build_job::built); }\n\t\telse if (s != build_job::built) { return false; }")],
    # N4: a frozen buffer's storage reservation outlives its install (reservations only grow).
    "reservation-kept": [(FLUSH, "\treserved_ -= j.reserved;\n", "")],
    # A teardown from inside a build waits for that build: the build waits on itself.
    "build-self-wait": [(BUFFER, "\trequire_outside_builds();  // else it would wait for the build it runs in\n", "")],
    # close() refuses a worker's running build (its pinned buffer) instead of waiting for it.
    "close-refuses-workers": [(OPEN, "\trequire_outside_builds();\n\tif (scanning_)", "\trequire_buffers_unpinned();\n\tif (scanning_)")],
    # D4: a checkpoint waits for the builds through the executor's group (WorkGroup::wait).
    "jc-waits-group": [(FLUSH, "\tif (install_ready()) { return failed(); }\n\tif (!all && !through && (freeze_owed_",
                        "\tif ((all || through) && build_group_) { build_group_->wait(); }\n\tif (install_ready()) { return failed(); }\n\tif (!all && !through && (freeze_owed_")],
    # Rule 3 off: a finished build installs before the builds frozen ahead of it (completion order).
    "install-on-completion": [(FLUSH, "\t\tif (s != build_job::built) { return false; }\n",
                               "\t\tif (s != build_job::built) {\n\t\t\tconst auto it = std::find_if(frozen_.begin(), frozen_.end(), [](const auto& f) { return f->job->state.load() == build_job::built; });\n\t\t\tif (it == frozen_.end()) { return false; }\n\t\t\tstd::rotate(frozen_.begin(), it, it + 1);\n\t\t}\n")],
    # The seal table, one field read live instead of sealed (the identity test's sealed commits):
    # the deleted bits,
    "sealed-bits-live": [(COMMIT, "x.bits.data(), x.bits.size(), s.ref.doc_count", "x.seg->deleted.data(), x.seg->deleted.size(), s.ref.doc_count")],
    # the dead counts,
    "sealed-dead-live": [(COMMIT, "f.count = s.ref.doc_count - x.dead;", "f.count = s.ref.doc_count - s.dead;")],
    # the metadata values,
    "sealed-meta-live": [(COMMIT, "const std::map<std::string, std::string>& meta = s.meta ? *s.meta : m_.metadata;", "const std::map<std::string, std::string>& meta = meta_;")],
    # the metadata keys changed before the seal and again after it, dropped with the seal's,
    "meta-since-dropped-early": [(COMMIT, "std::erase_if(meta_since_, [&](const auto& k) { return k.second <= e; });", "std::erase_if(meta_since_, [&](const auto& k) { return k.second <= e + 1; });")],
    # the deletes applied after the seal,
    "deletes-untagged": [(COMMIT, "if (deleted_since_[j].tag <= sealed.freeze_number)", "if (true)")],
    # the field table's length,
    "sealed-fields-live": [(COMMIT, "\tif (s.fields > m_.fields.size()) {", "\tif (fields_.size() > m_.fields.size()) {"),
                           (COMMIT, "i < s.fields; ++i)", "i < fields_.size(); ++i)")],
    # the scalars.
    "sealed-scalars-live": [(COMMIT, "const live_scalars& c = sealed.scalars;", "const live_scalars& c = cur_;")],
    # The durable step clears whole what the seal took only part of: the change lists,
    "deleted-since-cleared": [(COMMIT, "std::erase_if(deleted_since_, [&](const deleted_entry& d) { return d.tag <= e; });", "deleted_since_.clear();")],
    "meta-since-cleared": [(COMMIT, "std::erase_if(meta_since_, [&](const auto& k) { return k.second <= e; });", "meta_since_.clear();")],
    # and the applied count (the next edit's revision).
    "applied-since-reset": [(COMMIT, "applied_since_commit_ -= sealed.applied_since;", "applied_since_commit_ = 0;")],
    # Rule 5 off: a stale seal writes its edit after the bare commit that covered it.
    "stale-seal-written": [(COMMIT, "if (s->edits != edits_) {", "if (false) {")],
    # An install hands a seal its segments after every deferred delete, the post-seal ones too.
    "install-seal-late": [(FLUSH, "\t\ttake(tag);\n", "")],
    # The seal table's metadata at an install: the change list cleared, not naming the keys the
    # source's metadata changes, so the rollover writes the old head's metadata (install_metadata).
    "install-meta-unlisted": [(CHECKPOINT, "it == meta_.end() || it->second != v) { meta_since_[k] = freezes_ + 1; }", "(void)it, false) {}"),
                              (CHECKPOINT, "if (!m_.metadata.count(k)) { meta_since_[k] = freezes_ + 1; }", "(void)v;")],
    # C4: an install allocates after it moved its segments into segs_ (the change list unreserved),
    # so a bare commit's retry after that bad_alloc installs moved-out segments (apply_atomic).
    "install-unreserved": [(FLUSH, "\tdeleted_since_.reserve(deleted_since_.size() + since.size());\n", "")],
    # C4: the install's landings cache is built in place, so a throw leaves a partial one that the
    # retry takes as whole and drops the deferred deletes it lacks.
    "landings-partial": [(FLUSH, "\t\tstd::unordered_map<const record*, std::pair<std::uint64_t, ordinal_t>> landings;\n", "\t\tauto& landings = j.landings;\n"),
                         (FLUSH, "\t\tj.landings = std::move(landings);\n", "")],
    # C5: close's second drop of the builds waits on a build its first drop claimed and never ran.
    "drop-keeps-claim": [(FLUSH, "\t\t\tj.state.store(build_job::failed, std::memory_order_release);\n\t\t\tj.state.notify_all();\n\t\t} else {", "\t\t} else {")],
    # D4 (C1): a build's end leaves the parked item parked: its kick finds nothing to run (after-park).
    "kick-lost": [(GROUP, "\t\t\tbuild_parked_ = false;\n", "")],
    # D4 (C1): the park skips its re-read of builds_finished(), so a build that ends between the
    # item's wait answer and the park (its kick finding the chore running) is lost (before-park).
    "park-no-reread": [(GROUP, "if (r == step::build_wait && group_access<layout>::builds_finished(*ix_) == build_seen_) { build_parked_ = true; }",
                        "if (r == step::build_wait) { build_parked_ = true; }")],
    # Rule 6 off (C3): a merge finished between a seal and its complete publishes at the entries' chores.
    "rule6-gate-off": [(MERGE, "\tif (!wait && !seals_.empty()) { return; }  // rule 6: the seal's finish publishes them\n", "")],
    # Rule 7 off (C3): the seal's finish publishes the live segments, not the seal's cut, in an
    # inverting layout. Its test is prospect's layout: BUILD_DIR is test/prospect_parallel_ingest.sh's OUT.
    "rule7-live-view": [(COMMIT, "publish_view(live_reads() ? build_view() : build_cut_view(*cut));", "publish_view(build_view());")],
    # The seal table's unsynced (DU1): the sealed commit resets every segment's handle, a post-seal
    # one's too, so the next edit names that segment with its bytes unsynced (post_seal_unsynced).
    "unsynced-reset-all": [(COMMIT, "\t\t\ts.unsynced.reset();\n", "\t\t\tfor (auto& g : segs_) { g->unsynced.reset(); }\n")],
    # D1 (DU2): the commit's edit goes out without its segments' files ordered ahead of it, so a cut
    # keeps the edit and loses the bytes it names (crash_after_sealed_edit).
    "sealed-files-unordered": [(COMMIT, "\t\tif (x.seg->unsynced) { files.push_back(x.seg->unsynced.get()); }\n", "")],
    # The freeze is not all or nothing: its last allocation comes after the reservation moved to
    # the job, so a retry after that throw leaves the reservation held forever (apply_atomic).
    "freeze-unreserved": [(FLUSH, "\tfrozen_.reserve(frozen_.size() + 1);\n", "")],
    # The pending seals drop after the destructor's lease: their sealed segments' bits are shares
    # (owner-only). Fails in assert-on builds only (owner_only), so BUILD_DIR is a Debug build.
    "seals-off-lease": [(OPEN, "\tseals_.clear();  // the sealed segments' bits are shares of the live ones: dropped under the lease\n", "")],
    # A build's own records are owner state from the start: a build failing on a worker drops
    # them off the lease (apply_atomic's worker sweep counts it in every build).
    "build-owned-off": [(FLUSH, "\tseg->build_owned = true;  // the build's until its install, on whatever thread it fails\n", "")],
    # The open takes next_segment from the manifest alone, not above every file on disk: a cut
    # leaves a failed build's file at a later id, and the next build's create finds it (RC2).
    "open-scan-off": [(OPEN, "std::max(m_.next_segment, max_segment + 1)", "((void)max_segment, m_.next_segment)")],
    # D206: no off-chore wait: item 2 queues at once and runs the seal's queued build on the
    # writer, so the workers sit idle at every checkpoint (group_build_wait checkpoint counts it).
    "item2-claims": [(GROUP, "\t\t\tco_await seal_built(made.builds);\n", "")],
    # The wait ends at any build's end (builds_finished moving), not the seal's: item 2 then meets
    # the seal's running build and parks the chore (group_build_wait later-first).
    "wait-any-build": [(GROUP, "\t\t\tif (group_access<layout>::ended(builds)) { break; }\n", "\t\t\tbreak;\n")],
    # The wait honors the caller's cancel: the serializer goes with a seal pending.
    "wait-cancels": [(GROUP, "\t\t\tco_await seal_built(made.builds);\n",
                      "\t\t\tif (token.requested()) { throw std::runtime_error(\"strata::group: cancelled\"); }\n\t\t\tco_await seal_built(made.builds);\n")],
    # The notifier fires from the worker's task, not run_build's end: a seal build the writer ran
    # wakes no waiting checkpoint (group_build_wait seal-on-jc).
    "notifier-in-task": [(FLUSH, "\tenv.owner->ended();  // wherever it ran: a worker, or the writer (parallel-ingest \"Waits\")\n", ""),
                         (FLUSH, "\t\tif (j->claim()) { run_build(*b, *j, env); }\n\t});", "\t\tif (j->claim()) { run_build(*b, *j, env); }\n\t\tsig->ended();\n\t});")],
    # D209: item 2 commits a seal an image install ended, publishing its bundle older than the image.
    "item2-commits-void": [(GROUP, "\t\t\tif (group_access<layout>::seal_void(*ix_, out.sealed)) {", "\t\t\tif (false) {")],
    # L1: a build's end wakes the waiting checkpoint with the caller scheduler's own-thread post, from
    # the builder's thread (TSan: group_build_wait inline checkpoint; BUILD_DIR is a TSan build).
    "wake-posts": [(GROUP, "\t\tif (sealing) { strata::wake(sealing->home, sealing->handle); }", "\t\tif (sealing) { sealing->home.post(sealing->handle); }")],
    # L1's class: a build's end kicks the chore by spawning on it from the builder's thread (TSan).
    "kick-spawns": [(GROUP, "\t\tstrata::spawn_from_any(chore_, drain());", "\t\ttask::spawn(chore_, drain());")],
    # Round 14: a kick on the chore's own thread starts the drain two hops later (post_call, then a
    # spawn's post), so every chore's schedule shifts: seeds that settle by an install no longer do.
    "kick-two-hops": [(GROUP, "\t\tstrata::spawn_from_any(chore_, drain());",
                       "\t\tif (!chore_.post_call([](void* g) { task::spawn(static_cast<group*>(g)->chore_, static_cast<group*>(g)->drain()); }, this)) { task::spawn(chore_, drain()); }")],
    # Round 14's class: spawn_from_any reaches the scheduler in two hops, off a spawn's place.
    "spawn-two-hops": [(EXECUTOR, "\ttask::spawn(task::scheduler_ref::of(w), std::move(t));",
                        "\t(void)w;\n\tstruct start { task::scheduler_ref s; task::task<void> t; static void run(void* a) { auto* p = static_cast<start*>(a); task::spawn(p->s, std::move(p->t)); delete p; } };\n\tif (!s.post_call(&start::run, new start{s, std::move(t)})) { std::terminate(); }")],
    # L1's class: an open's delivery, on a pool thread, posts to the waiter's scheduler (TSan).
    "deliver-posts": [(CATALOG_PIN, "\t\t\t\twake(sched, h);  // from the thread that ended the transition", "\t\t\t\tsched.post(h);")],
    # L2/DU11: the install leaves the pending seals, so one whose item 2 a damaged replica refused
    # stays pending and holds every later merge's publication (rule 6).
    "install-leaves-seal": [(CHECKPOINT, "\t\tseals_.clear();\n", "")],
    "install-leaves-seal-group": [(CHECKPOINT, "\t\tseals_.clear();\n", "")],
    # L3: drop_builds fails the queued builds without firing the notifier: the checkpoint waiting for
    # the seal's builds is never woken by the install that dropped them.
    "drop-no-notify": [(FLUSH, "\t\t\tbuilt_->ended();  // a checkpoint waiting for it looks again\n", "")],
}
# The test each mutant's failure shows in, when not TEST.
TESTS = {"build-self-wait": "flush_memory_test", "close-refuses-workers": "flush_memory_test", "notifier-kept": "group_footprint_test",
         "install-unreserved": "apply_atomic_test", "landings-partial": "apply_atomic_test",
         "kick-lost": "group_build_wait_test", "park-no-reread": "group_build_wait_test", "rule7-live-view": "prospect_parallel_ingest",
         "unsynced-reset-all": "parallel_ingest_crash_test", "sealed-files-unordered": "parallel_ingest_crash_test",
         "freeze-unreserved": "apply_atomic_test", "seals-off-lease": "group_lone_voter_test", "build-owned-off": "apply_atomic_test",
         "open-scan-off": "parallel_ingest_crash_test enospc", "item2-claims": "group_build_wait_test checkpoint",
         "wait-any-build": "group_build_wait_test later-first", "wait-cancels": "group_build_wait_test cancel",
         "notifier-in-task": "group_build_wait_test seal-on-jc",
         "item2-commits-void": "group_install_bundle_test seal", "wake-posts": "group_build_wait_test inline checkpoint",
         "kick-spawns": "group_build_wait_test inline after-park", "deliver-posts": "catalog_post_lifetime_test",
         "install-leaves-seal": "parallel_ingest_crash_test install-orphan", "install-leaves-seal-group": "group_install_bundle_test seal-damage",
         "drop-no-notify": "group_install_bundle_test seal",
         "kick-two-hops": "group_voters_test", "spawn-two-hops": "spawn_from_any_test"}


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
    test, *args = TESTS.get(name, TEST).split()  # the target, then its arguments
    saved, mutated = {}, {}
    try:
        for path, old, new in MUTANTS[name]:
            f = ROOT / path
            text = mutated.get(f) or saved.setdefault(f, f.read_text())  # a second edit of a file applies on the first
            if text.count(old) != 1:
                print(f"mutant {name}: {path} does not hold its text once", file=sys.stderr)
                return 127
            mutated[f] = text.replace(old, new)
            f.write_text(mutated[f])
        built = subprocess.run(["cmake", "--build", str(build), "--target", test, "-j", "4"], capture_output=True, text=True, check=False)
        if built.returncode != 0:
            print(built.stdout[-4000:] + built.stderr[-4000:], file=sys.stderr)
            return 127
        try:
            rc = subprocess.run([str(build / test), *args], timeout=HANG, check=False).returncode
        except subprocess.TimeoutExpired:
            print(f"FAIL: mutant {name}: {test} hung past {HANG} s")
            rc = 3  # not 124, which a job reads as its own timeout
        print(f"FAIL: mutant {name}: {test} fails (killed)" if rc else f"mutant {name}: {test} passes (survives)")
        return rc
    finally:
        for f, text in saved.items():
            f.write_text(text)
        subprocess.run(["cmake", "--build", str(build), "--target", test, "-j", "4"], capture_output=True, check=False)


if __name__ == "__main__":
    sys.exit(main())
