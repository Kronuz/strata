#!/usr/bin/env python3
"""Mutants for the manifest log's reader, appender and replay cost (manifest-log step 3).

Each mutant breaks one claim; manifest_log_test, or the test a mutant names, must fail with it. Usage:
  test/manifest_log_mutants.py BUILD_DIR   (a configured build of this checkout)
  test/manifest_log_mutants.py --run NAME BUILD   (one mutant; the exit status is the test's: nonzero kills it)
Restores every file it touches; exits 1 when a mutant survives or does not apply.
"""
import os
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
LOG = "include/strata/core/manifest_log.hh"
FIELDS = "include/strata/core/fields.hh"
INDEX = "include/strata/core/index.hh"
ROLLOVERS_ONLY = {"STRATA_CRASH_POINTS": "0", "STRATA_BG_CRASH_POINTS": "0"}

MUTANTS = [
    ("an empty scan reads as a fresh state", LOG,
     '\tif (scan.records.empty()) { bad("no whole snapshot"); }  // D6.3\n',
     '\tif (scan.records.empty()) { return {}; }\n'),
    ("the snapshot's generation unchecked", LOG,
     'if (out.state.generation != g) { bad("snapshot generation differs from its log"); }',
     'if (false) { bad("snapshot generation differs from its log"); }'),
    ("the snapshot's UUID unchecked", LOG,
     'if (out.state.uuid != uuid) { bad("snapshot UUID differs from its blocks"); }',
     'if (false) { bad("snapshot UUID differs from its blocks"); }'),
    ("no bounds on read", LOG,
     'if (!log_within(out.state, out.end, out.edits, 2))',
     'if (false && !log_within(out.state, out.end, out.edits, 2))'),
    ("bounds on read at the writer's slack", LOG,
     'if (!log_within(out.state, out.end, out.edits, 2))',
     'if (!log_within(out.state, out.end, out.edits, 1) && out.edits > 300)'),
    ("a failure inside replay read as a torn tail", LOG,
     '\t\tapply(out.state, decode_edit(scan.records[i].bytes, r, out.version));\n',
     '\t\ttry { apply(out.state, decode_edit(scan.records[i].bytes, r, out.version)); } catch (const std::bad_alloc&) { out.dirty = true; return out; }\n'),
    ("damage without `to` passes the open", LOG,
     '\tif (scan.tail == fr::Tail::damage) {\n\t\tconst std::uint64_t damaged',
     '\tif (false) {\n\t\tconst std::uint64_t damaged'),
    ("damage past `to` not reported", LOG,
     'if (scan.tail == fr::Tail::damage) { out.damaged = g + scan.records.size(); }',
     ''),
    ("no truncate-back", LOG,
     '\t\t\tfile_.truncate(end_);\n\t\t\tfile_.sync_data();\n',
     ''),
    ("a truncate-back without its sync", LOG,
     '\t\t\tfile_.truncate(end_);\n\t\t\tfile_.sync_data();\n',
     '\t\t\tfile_.truncate(end_);\n'),
    ("two records in flight", LOG,
     'if (in_flight_) { throw std::logic_error("manifest log: an append is already in flight"); }',
     ''),
    ("the end moves before the barrier", LOG,
     '\t\tpending_ = emitter.position();\n\t\tin_flight_ = true;\n',
     '\t\tpending_ = end_ = emitter.position();\n\t\tin_flight_ = true;\n'),
    ("pieces not ending on a sector", LOG,
     'if (at + n < bytes.size()) { n -= (end_ + at + n) % 512; }',
     ''),
    ("a failed barrier leaves the appender usable", LOG,
     '\t\t} catch (...) {\n\t\t\tundo();\n\t\t\tbroken_ = true;\n\t\t\tthrow;\n\t\t}\n\t\tend_ = pending_;',
     '\t\t} catch (...) {\n\t\t\tundo();\n\t\t\tin_flight_ = false;\n\t\t\tthrow;\n\t\t}\n\t\tend_ = pending_;'),
    ("a failed truncate-back leaves the appender usable", LOG,
     '\t\t\tbroken_ = true;  // the caller\'s error stands',
     '\t\t\t(void)0;  // the caller\'s error stands'),
    # The replay-cost bounds count operator new's bytes: each regression below allocates in
    # proportion to the state per edit or per declaration (the sink keeps a copy from being elided).
    ("declaration names copied per declaration", LOG,
     'if (s.fields.find(d.name) || !names.insert(d.name).second) { bad("a name twice"); }',
     '{ static volatile const void* sink; std::vector<std::string_view> copy(names.begin(), names.end()); sink = copy.data(); }\n\t\t\tif (s.fields.find(d.name) || !names.insert(d.name).second) { bad("a name twice"); }'),
    ("identities copied per edit", LOG,
     '\tif (!added.empty()) {\n\t\tstd::set<std::array<std::uint8_t, 16>> leaving;',
     '\tif (!added.empty()) {\n\t\t{ static volatile const void* sink; std::set<std::array<std::uint8_t, 16>> copy(s.identities); sink = &copy; }\n\t\tstd::set<std::array<std::uint8_t, 16>> leaving;'),
    ("a snapshot's name twice accepted", LOG,
     'if (s.fields.find(d.name)) { in.bad("a name twice"); }',
     ''),
    ("a snapshot's second key field accepted", LOG,
     'if (d.role == field_role::key && s.fields.key_field()) { in.bad("two key fields"); }',
     ''),
    ("an edit's name twice accepted", LOG,
     '|| !names.insert(d.name).second) { bad("a name twice"); }',
     ') { bad("a name twice"); }'),
    ("an added identity not checked against the state", LOG,
     'if (s.identities.count(id) && !leaving.count(id)) { bad("segment identity twice"); }',
     ''),
    ("a bitset decodes to ordinals (D42)", LOG,
     'const bool dense = log_deleted::dense_at(dead, s.doc_count);',
     'const bool dense = false;'),
    ("a deltas body decodes to ordinals past the threshold (D42)", LOG,
     '\t\tif (dense) {\n\t\t\tstd::vector<std::uint64_t> words(log_deleted::words_for(s.doc_count));',
     '\t\tif (false) {\n\t\t\tstd::vector<std::uint64_t> words(log_deleted::words_for(s.doc_count));'),
    ("a delete edit collects the whole set's ordinals (A3)", LOG,
     'return deltas_ + delta_change(fresh, doc_count); }',
     '{ static volatile std::uint64_t sink; std::uint64_t n = 0; for (std::uint64_t o : ordinals()) { n += o; } sink = n; } return deltas_ + delta_change(fresh, doc_count); }'),
    ("a dense neighbour copies the words (SR2)", LOG,
     '\t\tconst std::vector<std::uint64_t>& v = level(l);\n\t\tif (x == 0) { return std::nullopt; }',
     '\t\tconst std::vector<std::uint64_t>& v = level(l);\n\t\t{ static volatile const void* sink; std::vector<std::uint64_t> copy(v); sink = copy.data(); }\n\t\tif (x == 0) { return std::nullopt; }'),
    ("the read applies each edit to a copy of the state (SR2)", LOG,
     '\t\tapply(out.state, decode_edit(scan.records[i].bytes, r, out.version));\n\t\tout.end = scan.records[i].end;',
     '\t\t{ static volatile const void* sink; log_state copy = out.state; sink = &copy; }\n\t\tapply(out.state, decode_edit(scan.records[i].bytes, r, out.version));\n\t\tout.end = scan.records[i].end;'),
    ("ordinals merged into one run per insert (SR2)", LOG,
     'while (runs_.size() >= 2 && runs_[runs_.size() - 2].size() <= 2 * runs_.back().size())',
     'while (runs_.size() >= 2)'),
    ("a set bit's summary not marked", LOG,
     '\t\t\tif (was) { return; }\n',
     '\t\t\treturn;\n'),
    ("a delete edit's delta bytes not kept", LOG,
     '\t\tcount_ += fresh.size();\n\t\tdeltas_ = deltas;\n',
     '\t\tcount_ += fresh.size();\n'),
    ("the field table grows by one", FIELDS,
     '\t\troom(decls_);\n\t\troom(chain_);\n',
     '\t\tdecls_.reserve(decls_.size() + 1);\n\t\tchain_.reserve(chain_.size() + 1);\n'),
    # The index's writer (name, path, old, new, test, environment).
    ("the head's replay fences only on damage (A5)", INDEX,
     '\t\t} catch (...) {\n\t\t\tfenced_ = true;\n\t\t\tfence("strata: commit: the head cannot follow its durable edit");',
     '\t\t} catch (const corrupt_index&) {\n\t\t\tfenced_ = true;\n\t\t\tfence("strata: commit: the head cannot follow its durable edit");',
     "apply_atomic_test", {}),
    ("the log's barrier fences only on a system error (A5)", INDEX,
     'durable([&] { appender_->sync(); });',
     'appender_->sync();',
     "apply_atomic_test", {}),
    ("a durability fence set only once its message is allocated (A5)", INDEX,
     "\t\t\tfenced_ = true;  // first: the message's allocation may fail too\n\t\t\tfence(std::string(\"strata: durability failure: \") + e.what());",
     "\t\t\tfence(std::string(\"strata: durability failure: \") + e.what());",
     "apply_atomic_test", {}),
    ("an installed record's live length read from its body (cold-tier D9)", INDEX,
     "f.length = !x.dead ? s.total_length : x.deletes_dirty ? live_length(s, x.bits) : s.ref.live_length;",
     "f.length = x.dead ? live_length(s, x.bits) : s.total_length;",
     "cold_segment_test", {}),
    ("a rollover without its directory sync (T4 case 1)", INDEX,
     "\t\t\tsync_dir();\n\t\t});\n\t\t// Durable: the new log is the head's.",
     "\t\t});\n\t\t// Durable: the new log is the head's.",
     "lifecycle_test", ROLLOVERS_ONLY),
    ("a failed barrier not truncated back (T4 case 11)", LOG,
     '\t\t} catch (...) {\n\t\t\tundo();\n\t\t\tbroken_ = true;',
     '\t\t} catch (...) {\n\t\t\tbroken_ = true;',
     "index_test", {}),
    ("an unforced rollover's ENOSPC owes nothing (T4 case 7)", INDEX,
     "\t\t\trollover_owed_ = true;  // the allowance holds S from now on (D8)\n",
     "",
     "index_test", {}),
    ("the open syncs the log only (T4 case 10)", INDEX,
     "\t\t\tsync_dir();\n\t\t\tlog_ = io_->open_existing(index_detail::manifest_name(chosen));",
     "\t\t\tlog_ = io_->open_existing(index_detail::manifest_name(chosen));",
     "index_test", {}),
]


def run(cmd):
    return subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


CONFIGURE = ["cmake", "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_CXX_FLAGS_RELEASE=-O3"]


def run_one(name, build):
    """One mutant, for a job that must fail: the test's own exit status, 127 when the mutant cannot be tried."""
    build = pathlib.Path(build).resolve()
    matches = [m for m in MUTANTS if m[0] == name]
    if len(matches) != 1:
        print(f"no mutant named {name!r}")
        return 127
    _, path, old, new, *target = matches[0]
    target, env = target or ("manifest_log_test", {})
    f = ROOT / path
    run(["git", "checkout", "--", path])  # a mutant a killed job left behind
    text = f.read_text()
    if text.count(old) != 1:
        print(f"DOES NOT APPLY: {name}")
        return 127
    if not (build / "build.ninja").exists():
        c = run(CONFIGURE + ["-B", str(build)])
        if c.returncode != 0:
            print(c.stdout)
            return 127
    f.write_text(text.replace(old, new))
    try:
        b = run(["cmake", "--build", str(build), "--target", target, "-j", "4"])
        if b.returncode != 0:
            print(b.stdout)
            print(f"the mutant does not build: {name}")
            return 127
        t = subprocess.run([str(build / target)], cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env={**os.environ, **env})
        print(t.stdout)
        print(f"{'killed' if t.returncode else 'SURVIVED'}: {name} (exit {t.returncode})")
        return t.returncode
    finally:
        f.write_text(text)


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--run":
        return run_one(sys.argv[2], sys.argv[3])
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    build = pathlib.Path(sys.argv[1]).resolve()
    survived = []
    for name, path, old, new, *target in MUTANTS:
        target, env = target or ("manifest_log_test", {})
        test = build / target
        f = ROOT / path
        text = f.read_text()
        if text.count(old) != 1:
            print(f"DOES NOT APPLY: {name}")
            survived.append(name)
            continue
        f.write_text(text.replace(old, new))
        try:
            b = run(["cmake", "--build", str(build), "--target", target, "-j", "4"])
            if b.returncode != 0:
                print(f"killed (build): {name}")
                continue
            t = subprocess.run([str(test)], cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env={**os.environ, **env})
            failed = [ln.split(":")[0] for ln in t.stdout.splitlines() if ln.endswith("FAILED") and not ln.startswith("manifest_log")]
            if t.returncode == 0:
                print(f"SURVIVED: {name}")
                survived.append(name)
            else:
                print(f"killed: {name} ({', '.join(failed) or 'exit ' + str(t.returncode)})")
        finally:
            f.write_text(text)
    run(["cmake", "--build", str(build), "--target", "manifest_log_test", "apply_atomic_test", "lifecycle_test", "cold_segment_test", "index_test", "-j", "4"])
    print(f"{len(MUTANTS) - len(survived)} of {len(MUTANTS)} killed")
    return 1 if survived else 0


if __name__ == "__main__":
    sys.exit(main())
