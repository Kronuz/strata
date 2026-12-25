// A stopped or reopened index leaves no merge unpublished and no file no generation names
// (docs/mechanisms/merges-settle-at-stop.md):
// - shutdown_publishes: a finished, unpublished merge at the catalog's shutdown is published and
//   committed; the reopen's head holds its output and the directory nothing else.
// - close_removes_output: close() and the destructor remove a finished, unpublished merge's output.
// - open_reclaims: a directory a killed process left (a merge's output no generation names, or the
//   sources a commit dropped and never reclaimed) holds none of them after an open, reads and a close.
// - named_files_survive: what the head, a pin or a retained predecessor names survives the open.
// - shutdown_cancels_running: a merge mid-write at the shutdown is cancelled, its file removed, its
//   sources still the head (the stepping executor); shutdown_threaded, the same on WorkPool threads.
// - shutdown_crash, open_crash: power lost at each mutation of the shutdown's close, and of the
//   open's reclaim after a process killed at each mutation of the merge's commit: the reopen reads
//   every document from a head whose files all exist.
// argv[1]: one case alone (the names above).
#include "catalog_world.hh"
#include "stepping_executor.hh"
#include "strata/core/work_pool_executor.hh"

#include <cstdarg>
#include <random>
#include <set>
#include <string>
#include <thread>

namespace {

using strata::pin_kind;
using W = world<inline_executor>;

void fail(const char* fmt, ...) {
	std::va_list ap;
	va_start(ap, fmt);
	std::fputs("FAIL: ", stderr);
	std::vfprintf(stderr, fmt, ap);
	std::fputc('\n', stderr);
	va_end(ap);
	++failures;
}

std::string kn(int i) { return "k" + std::to_string(i); }

using model = std::map<std::string, std::string>;

// `segments` committed segments of `docs` documents of `bytes` random letters each, their key
// ranges overlapping, so the policy merges them by size.
void load(kv_index& ix, model& m, int segments, int docs, std::size_t bytes, std::uint64_t seed) {
	std::mt19937_64 r(seed);
	for (int s = 0; s < segments; ++s) {
		for (int d = 0; d < docs; ++d) {
			std::string body(bytes, '\0');
			for (auto& c : body) { c = char('a' + r() % 26); }
			const std::string key = "Q" + std::to_string(d) + "-" + std::to_string(s);  // overlapping ranges: no runs
			CHECK(ix.apply(tx({add(key, body)}), {}).result == verdict::accepted);
			m[key] = body;
		}
		ix.commit();
	}
}

kv_index::options merging(executor* ex, rate_limiter* rate = nullptr) {
	kv_index::options o;
	o.keyed = true;
	o.policy.segments_per_tier = 2;
	o.policy.floor_bytes = 1;
	o.background = ex;
	o.rate = rate;
	return o;
}

kv_index::options plain() {
	kv_index::options o;
	o.keyed = true;
	return o;
}

// The files the newest head names: its segments and the log holding it.
std::set<std::string> head_names(fl::io& io) {
	std::set<std::string> out;
	const auto g = index_detail::log_holding(io);
	if (!g) { return out; }
	out.insert(index_detail::manifest_name(*g));
	for (const auto& [id, s] : index_detail::read_state(io).segments) { out.insert(index_detail::segment_name(id)); }
	return out;
}

// strata's files on disk the newest head does not name.
std::string leftovers(fl::filesystem& fs, fl::io& io) {
	const auto named = head_names(io);
	std::string out;
	for (const auto& n : fs.list()) {
		if (index_detail::parse_name(n) && !named.count(n)) { out += n + " "; }
	}
	return out;
}

std::size_t head_segments(fl::io& io) { return index_detail::read_state(io).segments.size(); }

// Every segment generation `g` names (the newest without it) is on disk with its entry's size and checksum.
std::string intact(fl::io& io, fl::filesystem& fs, std::optional<std::uint64_t> g = std::nullopt) {
	try {
		const auto m = index_detail::read_state(io, g);
		const auto names = fs.list();
		for (const auto& [id, r] : m.segments) {
			const auto name = index_detail::segment_name(id);
			if (std::find(names.begin(), names.end(), name) == names.end()) { return name + " missing"; }
			const std::string_view b = fs.view(name);
			if (b.size() != r.size) { return name + " size"; }
			if (format::decode_footer(b).toc_crc != r.footer_crc) { return name + " footer"; }
		}
	} catch (const std::exception& e) {
		return std::string("unreadable: ") + e.what();
	}
	return {};
}

// Reads every document of `m`; the first that differs, or empty.
std::string reads(kv_index& ix, const model& m) {
	for (const auto& [k, v] : m) {
		const auto got = ix.get(k);
		if (!got || *got != v) { return k + (got ? " differs" : " missing"); }
	}
	return {};
}

// A world of one directory holding `segments` loaded segments, its catalog's indexes merging on
// `merges` (the world's own executor when null).
struct merge_world {
	W w{1, 0, false};
	model m;
	explicit merge_world(int segments, int docs, std::size_t bytes, executor* merges = nullptr, rate_limiter* rate = nullptr) {
		{
			auto o = w.iopts;
			o.readers = nullptr;
			auto ix = kv_index::open(w.dirs[0].io, o);
			load(ix, m, segments, docs, bytes, 7);
			ix.close();
		}
		const auto o = merging(merges ? merges : &w.exec, rate);
		w.iopts.background = o.background;
		w.iopts.rate = o.rate;
		w.iopts.policy = o.policy;
		w.make_catalog({});
		task::run(w.exec.scheduler(), [this]() -> task::task<void> {
			auto p = co_await w.cat->pin_request(kn(0), false);
			co_return;
		}());
	}
	fl::filesystem& fs() { return w.dirs[0].fs; }
	fl::io& io() { return w.dirs[0].io; }
	// Schedules the policy's merges, posted and not run; how many.
	std::size_t schedule() {
		auto held = w.cat->try_pin(kn(0), pin_kind::chore, false);
		CHECK(held.status == cat_t::try_status::pinned);
		auto& ix = held.p.index();
		const strata::lease_scope hold{ix.lease()};
		ix.maybe_merge();
		return ix.merges_pending();
	}
	void shutdown() {
		w.finish();
		CHECK(w.cat->shut_down());
	}
};

// --- A1: the shutdown close publishes and commits a finished merge ----------------------------------

void shutdown_publishes() {
	merge_world mw(8, 3, 400);
	CHECK(mw.schedule() >= 1);
	mw.w.exec.run();  // the merges run to their end; nothing publishes them
	mw.shutdown();
	if (const auto n = head_segments(mw.io()); n >= 8) { fail("shutdown_publishes: the head keeps the merge's %zu sources", n); }
	if (const auto l = leftovers(mw.fs(), mw.io()); !l.empty()) { fail("shutdown_publishes: the shutdown leaves %s", l.c_str()); }
	auto ix = kv_index::open(mw.io(), plain());
	if (const auto r = reads(ix, mw.m); !r.empty()) { fail("shutdown_publishes: the reopen reads %s", r.c_str()); }
	ix.close();
	if (const auto l = leftovers(mw.fs(), mw.io()); !l.empty()) { fail("shutdown_publishes: the reopen leaves %s", l.c_str()); }
	std::puts("shutdown publishes a finished merge: ok");
}

// --- close() and the destructor remove a finished, unpublished merge's output -----------------------

void close_removes_output() {
	for (const bool destroy : {false, true}) {
		inline_executor ex;
		fl::filesystem fs;
		fl::io io(fs);
		model m;
		{
			auto ix = kv_index::create(io, merging(&ex), uuid_of("merges-settle"));
			load(ix, m, 8, 3, 400, 11);
			ix.maybe_merge();
			CHECK(ix.merges_pending() >= 1);
			ex.run();
			if (leftovers(fs, io).empty()) { fail("close_removes_output: no merge output on disk before the close"); }
			if (!destroy) { ix.close(); }
		}
		if (const auto l = leftovers(fs, io); !l.empty()) { fail("close_removes_output: the %s leaves %s", destroy ? "destructor" : "close", l.c_str()); }
		if (head_segments(io) != 8) { fail("close_removes_output: the head changed"); }
	}
	std::puts("close removes a finished merge's output: ok");
}

// --- A2: the open reclaims what no kept generation names ------------------------------------------

// A directory as a process killed after `stage` left it: 0, a merge finished and unpublished; 1, the
// merge committed and its sources queued, never reclaimed.
fl::filesystem killed_at(int stage, model& m) {
	inline_executor ex;
	fl::filesystem fs;
	fl::io io(fs);
	auto o = merging(&ex);
	o.reclaim_slice = 0;  // a commit leaves what it drops queued
	auto ix = kv_index::create(io, o, uuid_of("merges-settle"));
	load(ix, m, 8, 3, 400, 13);
	ix.maybe_merge();
	CHECK(ix.merges_pending() >= 1);
	ex.run();
	if (stage == 1) { ix.commit(); }
	fl::filesystem out = fs.snapshot();  // the kill: every byte stays, synced or not
	ix.close();
	return out;
}

void open_reclaims() {
	for (int stage : {0, 1}) {
		for (const bool bg : {false, true}) {
			model m;
			fl::filesystem fs = killed_at(stage, m);
			fl::io io(fs);
			if (leftovers(fs, io).empty()) { fail("open_reclaims: stage %d leaves nothing to reclaim", stage); }
			inline_executor ex;
			{
				auto ix = kv_index::open(io, bg ? merging(&ex) : plain());
				if (const auto r = reads(ix, m); !r.empty()) { fail("open_reclaims: stage %d reads %s", stage, r.c_str()); }
				ix.close();  // no commit, no reclaim(), no drain
			}
			if (const auto l = leftovers(fs, io); !l.empty()) { fail("open_reclaims: stage %d%s: the open leaves %s", stage, bg ? " (posted deletes)" : "", l.c_str()); }
			if (const auto why = intact(io, fs); !why.empty()) { fail("open_reclaims: stage %d: the head names %s", stage, why.c_str()); }
		}
	}
	std::puts("open reclaims what no kept generation names: ok");
}

// What the head, a pin and the retained predecessor name survives the open, and is read whole.
void named_files_survive() {
	fl::filesystem fs;
	fl::io io(fs);
	auto o = plain();
	o.retained_predecessors = 1;
	o.reclaim_slice = 0;
	model m;
	std::uint64_t pinned, before;
	std::set<std::string> kept;
	std::vector<std::optional<std::uint64_t>> gens;
	{
		auto ix = kv_index::create(io, o, uuid_of("merges-settle"));
		load(ix, m, 3, 2, 300, 17);
		pinned = ix.checkpoint();
		CHECK(ix.apply(tx({erase("Q1-0"), add("Q9", "nine")}), {}).result == verdict::accepted);
		m.erase("Q1-0");
		m["Q9"] = "nine";
		ix.commit();
		ix.force_merge(1);
		ix.commit();
		before = ix.manifest().generation - 1;
		gens = {pinned, before, std::nullopt};
		for (const auto& g : gens) {
			kept.insert(index_detail::manifest_name(*index_detail::log_holding(io, g)));
			for (const auto& [id, s] : index_detail::read_state(io, g).segments) { kept.insert(index_detail::segment_name(id)); }
		}
		ix.close();
	}
	for (int round = 0; round < 2; ++round) {
		auto ix = kv_index::open(io, o);
		if (const auto r = reads(ix, m); !r.empty()) { fail("named_files_survive: the reopen reads %s", r.c_str()); }
		ix.close();
		const auto names = fs.list();
		for (const auto& n : kept) {
			if (std::find(names.begin(), names.end(), n) == names.end()) { fail("named_files_survive: the open removed %s, which a kept generation names", n.c_str()); }
		}
		for (const auto& g : gens) {
			if (const auto why = intact(io, fs, g); !why.empty()) { fail("named_files_survive: generation %llu names %s", (unsigned long long)g.value_or(0), why.c_str()); }
		}
	}
	std::puts("named files survive the open: ok");
}

// --- A3: a merge running at the shutdown is cancelled -----------------------------------------------

void shutdown_cancels_running() {
	strata::testing::stepping_executor steps;
	rate_limiter rate(4096);  // 4 KiB chunks, each a step
	{
		merge_world mw(8, 4, 3000, &steps, &rate);
		CHECK(mw.schedule() >= 1);
		bool writing = false;
		for (int i = 0; i < 64 && !writing; ++i) {
			steps.step();
			writing = !leftovers(mw.fs(), mw.io()).empty() && steps.steps_pending() != 0;
		}
		if (!writing) { fail("shutdown_cancels_running: no merge mid-write"); }
		mw.shutdown();
		if (const auto l = leftovers(mw.fs(), mw.io()); !l.empty()) { fail("shutdown_cancels_running: the shutdown leaves %s", l.c_str()); }
		if (const auto n = head_segments(mw.io()); n != 8) { fail("shutdown_cancels_running: the head holds %zu segments, not the 8 sources", n); }
		auto ix = kv_index::open(mw.io(), plain());
		if (const auto r = reads(ix, mw.m); !r.empty()) { fail("shutdown_cancels_running: the reopen reads %s", r.c_str()); }
		ix.close();
	}
	std::puts("shutdown cancels a running merge: ok");
}

// The same with merges on WorkPool threads (TSan's case): whatever the merges reached at the stop, the
// shutdown leaves the head's files and nothing else.
void shutdown_threaded() {
	for (int round = 0; round < 8; ++round) {
		WorkPool::Options po;
		po.threads = 2;
		po.reserve = 0;
		po.name_format = "merge{:02}";
		WorkPool pool(po);
		work_pool_executor ex(pool);
		rate_limiter rate(4 << 20);
		{
			merge_world mw(8, 4, 3000, &ex, &rate);
			CHECK(mw.schedule() >= 1);
			std::this_thread::sleep_for(std::chrono::microseconds(200 * round));
			mw.shutdown();
			if (const auto l = leftovers(mw.fs(), mw.io()); !l.empty()) { fail("shutdown_threaded: round %d: the shutdown leaves %s", round, l.c_str()); }
			if (const auto why = intact(mw.io(), mw.fs()); !why.empty()) { fail("shutdown_threaded: round %d: the head names %s", round, why.c_str()); }
			auto ix = kv_index::open(mw.io(), merging(&ex));
			if (const auto r = reads(ix, mw.m); !r.empty()) { fail("shutdown_threaded: round %d: the reopen reads %s", round, r.c_str()); }
			ix.close();
		}
	}
	std::puts("shutdown with threaded merges: ok");
}

// --- A4: power cuts across the shutdown's close and the open's reclaim -----------------------------

// After the cut: the reopen reads every document of `m` from a head whose files all exist; its
// close and a second open leave nothing the head does not name.
void reopen_check(fl::filesystem& fs, fl::io& io, const model& m, const char* name, std::uint64_t at, std::uint64_t seed) {
	fs.clear_faults();
	try {
		if (const auto why = intact(io, fs); !why.empty()) { fail("%s: cut at %llu, seed %llu: the head names %s", name, (unsigned long long)at, (unsigned long long)seed, why.c_str()); }
		{
			auto ix = kv_index::open(io, plain());
			if (const auto r = reads(ix, m); !r.empty()) { fail("%s: cut at %llu, seed %llu: the reopen reads %s", name, (unsigned long long)at, (unsigned long long)seed, r.c_str()); }
			ix.close();
		}
		auto again = kv_index::open(io, plain());
		again.close();
		if (const auto l = leftovers(fs, io); !l.empty()) { fail("%s: cut at %llu, seed %llu: the reopens leave %s", name, (unsigned long long)at, (unsigned long long)seed, l.c_str()); }
	} catch (const std::exception& e) {
		fail("%s: cut at %llu, seed %llu: %s", name, (unsigned long long)at, (unsigned long long)seed, e.what());
	}
}

void shutdown_crash() {
	std::uint64_t total = 0;
	{
		merge_world mw(8, 3, 400);
		CHECK(mw.schedule() >= 1);
		mw.w.exec.run();
		const auto m0 = mw.fs().mutations();
		mw.shutdown();
		total = mw.fs().mutations() - m0;
	}
	if (total < 4) { fail("shutdown_crash: the shutdown makes %llu mutations", (unsigned long long)total); }
	for (std::uint64_t at = 0; at <= total; ++at) {
		for (std::uint64_t seed = 1; seed <= 2; ++seed) {
			merge_world mw(8, 3, 400);
			CHECK(mw.schedule() >= 1);
			mw.w.exec.run();
			mw.fs().power_off_after(at);
			mw.shutdown();
			mw.fs().crash(seed * 1009 + at);
			reopen_check(mw.fs(), mw.io(), mw.m, "shutdown_crash", at, seed);
		}
	}
	std::printf("shutdown crash: %llu cut points: ok\n", (unsigned long long)total + 1);
}

// A directory loaded and merged, then the merge's commit, cut after `cut` mutations (whole when
// null) and the process killed there; `count` gets the commit's mutations.
fl::filesystem merge_commit_killed(std::optional<std::uint64_t> cut, model& m, std::uint64_t* count) {
	inline_executor ex;
	fl::filesystem fs;
	fl::io io(fs);
	auto o = merging(&ex);
	o.reclaim_slice = 0;  // the commit leaves the sources queued
	auto ix = kv_index::create(io, o, uuid_of("merges-settle"));
	load(ix, m, 8, 3, 400, 19);
	ix.maybe_merge();
	ex.run();
	const auto m0 = fs.mutations();
	if (cut) { fs.power_off_after(*cut); }
	try {
		ix.commit();
	} catch (const std::exception&) {
	}
	if (count) { *count = fs.mutations() - m0; }
	fs.power_on();  // the cut ends as a process kill: every byte stays, synced or not
	fl::filesystem out = fs.snapshot();
	try {
		ix.close();
	} catch (const std::exception&) {
	}
	return out;
}

// The merge's commit cut at each mutation and the process killed there; then the open's reclaim cut
// at each of its mutations by a power loss.
void open_crash() {
	std::uint64_t opens = 0, commit_points = 0;
	{
		model m;
		(void)merge_commit_killed(std::nullopt, m, &commit_points);
	}
	for (const bool bg : {false, true}) {
		for (std::uint64_t k = 0; k <= commit_points; ++k) {
			model m;
			const fl::filesystem base = merge_commit_killed(k == commit_points ? std::nullopt : std::optional<std::uint64_t>(k), m, nullptr);
			std::uint64_t open_points = 0;
			{
				fl::filesystem fs = base.snapshot();
				fl::io io(fs);
				inline_executor ex;
				const auto m0 = fs.mutations();
				auto ix = kv_index::open(io, bg ? merging(&ex) : plain());
				ix.close();
				open_points = fs.mutations() - m0;
			}
			for (std::uint64_t at = 0; at <= open_points; ++at) {
				for (std::uint64_t seed = 1; seed <= 2; ++seed, ++opens) {
					fl::filesystem fs = base.snapshot();
					fl::io io(fs);
					{
						inline_executor ex;
						fs.power_off_after(at);
						try {
							auto ix = kv_index::open(io, bg ? merging(&ex) : plain());
							(void)reads(ix, m);
							ix.close();
						} catch (const std::exception&) {
						}
					}
					fs.crash(seed * 7919 + k * 131 + at);
					reopen_check(fs, io, m, bg ? "open_crash (posted deletes)" : "open_crash", k * 1000 + at, seed);
				}
			}
		}
	}
	std::printf("open crash: %llu commit cuts, %llu cut opens: ok\n", (unsigned long long)commit_points + 1, (unsigned long long)opens);
}

}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "";
	const std::pair<const char*, void (*)()> cases[] = {
		{"shutdown_publishes", shutdown_publishes},
		{"close_removes_output", close_removes_output},
		{"open_reclaims", open_reclaims},
		{"named_files_survive", named_files_survive},
		{"shutdown_cancels_running", shutdown_cancels_running},
		{"shutdown_threaded", shutdown_threaded},
		{"shutdown_crash", shutdown_crash},
		{"open_crash", open_crash},
	};
	bool ran = false;
	for (const auto& [name, fn] : cases) {
		if (only.empty() || only == name) {
			fn();
			ran = true;
		}
	}
	if (!ran) {
		std::fprintf(stderr, "FAIL: no case named %s\n", only.c_str());
		return 1;
	}
	if (failures) {
		std::fprintf(stderr, "merges_settle: %d failures\n", failures);
		return 1;
	}
	std::puts("merges_settle: ok");
	return 0;
}
