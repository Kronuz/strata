// docs/design/parallel-ingest.md, phase 2: segment builds off the writer. Each case drives a
// defer_io index as strata::group does (flush_owed -> rotate, a checkpoint drains the builds first)
// with an executor that holds every posted build until the test runs it, in any order, and a
// "worker" that claims a build and finishes it later. The same stream without an executor (the
// inline flush) is the serial run: at every commit both directories are equal byte for byte.
#include "kv_test.hh"
#include "strata/core/executor.hh"
#include "strata/core/work_pool_executor.hh"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <thread>

namespace strata {
struct index_test_access {
	template <class Ix>
	static std::size_t frozen(const Ix& ix) { return ix.frozen_.size(); }
	template <class Ix>
	static std::uint64_t frozen_bytes(const Ix& ix) { return ix.frozen_bytes_; }
	template <class Ix>
	static std::uint64_t active_bytes(const Ix& ix) { return ix.active_bytes() + ix.active_map_bytes(); }
	template <class Ix>
	static std::uint64_t limit(const Ix& ix) { return ix.buffer_limit(); }
	// A worker takes the build of frozen buffer i: claimed, not yet run.
	template <class Ix>
	static bool hold(Ix& ix, std::size_t i) { return ix.frozen_[i]->job->claim(); }
	// The worker finishes it and signals, as the posted work does.
	template <class Ix>
	static void finish(Ix& ix, std::size_t i) {
		const auto b = ix.frozen_[i];
		Ix::run_build(*b, *b->job, ix.build_env_now());
		ix.built_->finished.fetch_add(1);
	}
	template <class Ix>
	static bool running(const Ix& ix, std::size_t i) { return ix.frozen_[i]->job->state.load() == Ix::build_job::running; }
	template <class Ix>
	static std::vector<std::uint64_t> ids(const Ix& ix, std::size_t i) { return ix.frozen_[i]->job->ids; }
	template <class Ix>
	static std::uint64_t reserved(const Ix& ix) { return ix.reserved_; }
	template <class Ix>
	static std::uint64_t frozen_reserved(const Ix& ix) { return ix.frozen_reserved_; }
	// The next commit rolls the manifest log over (a snapshot, not an edit).
	template <class Ix>
	static void owe_rollover(Ix& ix) { ix.rollover_owed_ = true; }
	// The pending merge's output id (0: none), and whether a live segment has `id`.
	template <class Ix>
	static std::uint64_t merge_id(const Ix& ix) { return ix.pending_.empty() ? 0 : ix.pending_.front()->id; }
	template <class Ix>
	static bool live_segment(const Ix& ix, std::uint64_t id) {
		return std::any_of(ix.segs_.begin(), ix.segs_.end(), [&](const auto& s) { return s->ref.id == id; });
	}
	// A merge of every segment into one, scheduled on the executor and not awaited.
	template <class Ix>
	static void start_merge(Ix& ix) {
		const typename Ix::writer_scope leased{ix};
		ix.run_merges([&](std::vector<merge_policy::candidate> c) { return ix.opts_.policy.find_forced_merges(std::move(c), 1); }, false, true);
	}
};
}  // namespace strata

using peek = strata::index_test_access;
using gaccess = strata::group_access<document_layout>;
using rotation = gaccess::rotation;

// Posted work waits here until the test runs it.
struct held_executor final : executor {
	struct held_group final : group {
		held_executor* e;
		explicit held_group(held_executor* x) : e(x) {}
		void post(work w) override { e->queue.push_back(std::move(w)); }
		void cancel() noexcept override {}
		void wait() override { e->run_all(); }
	};
	std::deque<work> queue;
	std::size_t flush_groups = 0;
	std::unique_ptr<group> open() override { return std::make_unique<held_group>(this); }
	std::unique_ptr<group> open_for(work_kind k) override {
		if (k == work_kind::flush) { ++flush_groups; }
		return open();
	}
	std::uint64_t now() override { return 0; }
	bool sleep_until(std::uint64_t, const task::cancel_token&) override { return true; }
	void run_one(std::size_t i) {
		work w = std::move(queue[i]);
		queue.erase(queue.begin() + std::ptrdiff_t(i));
		task::cancel_source s;
		w(s.token());
	}
	void run_all() {
		while (!queue.empty()) { run_one(0); }
	}
};

static std::uint64_t fnv(std::uint64_t h, std::string_view s) {
	for (const char c : s) { h = (h ^ std::uint8_t(c)) * 1099511628211ull; }
	return h;
}
static std::uint64_t files_hash(const fl::filesystem& fs) {
	std::uint64_t h = 14695981039346656037ull;
	for (const std::string& name : fs.list()) {
		h = fnv(fnv(h, name), "\n");
		try {
			h = fnv(h, fs.view(name));
		} catch (const std::exception&) {}
	}
	return h;
}

// One side of a run: the index, and for the parallel side its executor and held builds.
struct side {
	fl::filesystem fs;
	fl::io io{fs};
	held_executor ex;
	kv_index ix;
	bool parallel;
	side(bool par, kv_index::options o) : ix([&] {
		o.defer_io = true;
		if (par) { o.background = &ex; }
		return kv_index::create(io, o, uuid_of("pi"));
	}()), parallel(par) {}
	// A worker finishes the oldest build it took (claimed, not run): false when it holds none.
	bool finish_one() {
		for (std::size_t i = 0; i < peek::frozen(ix); ++i) {
			if (peek::running(ix, i)) {
				peek::finish(ix, i);
				return true;
			}
		}
		return false;
	}
	// A worker takes the oldest queued build.
	void hold_one() {
		for (std::size_t i = 0; i < peek::frozen(ix); ++i) {
			if (peek::hold(ix, i)) { return; }
		}
	}
	// What a wait answer asks: a build a worker runs ends.
	void on_wait() { CHECK(finish_one()); }
	// The group's flush point.
	void flush_point() {
		for (int n = 0; n < 1000; ++n) {
			const rotation r = gaccess::rotate(ix);
			if (r == rotation::ready) { return; }
			CHECK(r == rotation::wait);
			on_wait();
		}
		CHECK(false);
	}
	verdict apply(const transaction& t) {
		for (int n = 0; n < 1000; ++n) {
			const verdict v = ix.apply(t, {});
			if (v.result == verdict::flush_owed) {
				flush_point();
				continue;
			}
			if (v.result == verdict::drain_owed) {
				(void)ix.reclaim_for_space();
				continue;
			}
			return v;
		}
		CHECK(false);
		return {};
	}
	// A checkpoint: the builds drained first, then the commit.
	std::uint64_t commit() {
		for (int n = 0; n < 1000; ++n) {
			const rotation r = gaccess::drain_builds(ix);
			if (r == rotation::ready) { break; }
			CHECK(r == rotation::wait);
			on_wait();
		}
		ix.commit();
		ex.run_all();
		return files_hash(fs);
	}
	// Item 2 of a group's checkpoint: the seal's builds, then its commit.
	void complete(std::uint64_t e) {
		for (int n = 0; n < 1000; ++n) {
			const rotation r = gaccess::settle_seal(ix, e);
			if (r == rotation::ready) { break; }
			CHECK(r == rotation::wait);
			on_wait();
		}
		gaccess::commit_sealed(ix, e);
		ex.run_all();
	}
	// Between entries: a worker takes or finishes a build, or a queued one runs on the executor.
	void chaos(std::mt19937_64& r) {
		if (!parallel) { return; }
		switch (r() % 4) {
		case 0: hold_one(); break;
		case 1: (void)finish_one(); break;
		case 2:
			if (!ex.queue.empty()) { ex.run_one(r() % ex.queue.size()); }
			break;
		default: break;
		}
	}
};

static transaction random_entry(std::mt19937_64& r, bool keyed) {
	transaction t;
	auto key = [&] { return t.storage.copy(keyed ? "Q" + std::to_string(r() % 20) : std::string()); };
	auto body = [&] { return t.storage.copy("doc " + std::to_string(r() % 1000) + std::string(r() % 120, 'x')); };
	const std::string_view repeated = key();
	for (std::size_t k = 1 + r() % 4; k-- > 0;) {
		operation op;
		switch (r() % 8) {
		case 0: op.type = operation::add; op.doc.key = key(); op.doc.stored = body(); break;
		case 1:
		case 2:
			if (keyed) {
				op.type = operation::replace_key;
				op.key = r() % 3 ? key() : repeated;
				op.doc.key = op.key;
			} else {
				op.type = operation::replace_docid;
				op.docid = 1 + r() % 50;
			}
			op.doc.stored = body();
			break;
		case 3:
			if (keyed) {
				op.type = operation::delete_key;
				op.key = r() % 3 ? key() : repeated;
			} else {
				op.type = operation::delete_docid;
				op.docid = 1 + r() % 50;
			}
			break;
		case 4: op.type = operation::delete_docid; op.docid = 1 + r() % 50; break;
		case 5:
			op.type = r() % 3 ? operation::set_meta : operation::delete_meta;
			op.meta_key = t.storage.copy("m" + std::to_string(r() % 4));
			op.meta_value = t.storage.copy(std::to_string(r() % 100));
			break;
		default: op.type = operation::add; op.doc.stored = body(); break;
		}
		t.ops.push_back(std::move(op));
	}
	if (r() % 12 == 0) { t.fields.push_back({"f" + std::to_string(r() % 6)}); }  // a declaration the seal must not see
	return t;
}

// The files a commit wrote, by name.
static std::map<std::string, std::string> files_of(const fl::filesystem& fs) {
	std::map<std::string, std::string> out;
	for (const std::string& name : fs.list()) {
		try {
			out.emplace(name, std::string(fs.view(name)));
		} catch (const std::exception&) {}
	}
	return out;
}
// Where two directories part: each differing file, its first differing byte and, for a manifest
// log, the first generation whose state differs and the parts that do. `sealed`: the parallel
// side may hold segment files the builds after a seal wrote.
static void explain(const std::map<std::string, std::string>& serial, const std::map<std::string, std::string>& par, bool sealed) {
	namespace sc = files::log_scalar;
	static const char* const scalar_names[sc::count] = {"revision", "last_docid", "next_segment", "applied_index", "applied_count", "applied_term", "schema_version",
		"configured", "mask", "min_version", "max_version", "doc_count", "total_length", "live_count", "live_length"};
	for (const auto& [name, bytes] : serial) {
		if (!par.count(name)) { std::fprintf(stderr, "  only serial: %s (%zu bytes)\n", name.c_str(), bytes.size()); }
	}
	for (const auto& [name, bytes] : par) {
		const auto it = serial.find(name);
		if (it == serial.end()) {
			if (!sealed || name.starts_with("manifest")) { std::fprintf(stderr, "  only parallel: %s (%zu bytes)\n", name.c_str(), bytes.size()); }
			continue;
		}
		const std::string& a = it->second;
		if (a == bytes) { continue; }
		std::size_t at = 0;
		while (at < a.size() && at < bytes.size() && a[at] == bytes[at]) { ++at; }
		std::fprintf(stderr, "  %s differs at byte %zu (serial %zu bytes, parallel %zu)\n", name.c_str(), at, a.size(), bytes.size());
		const auto p = index_detail::parse_name(name);
		if (!p || p->type != index_detail::parsed_name::manifest) { continue; }
		try {
			const std::uint64_t head = std::max(files::read_log(a, p->a).state.generation, files::read_log(bytes, p->a).state.generation);
			for (std::uint64_t g = p->a; g <= head; ++g) {
				const files::log_state x = files::read_log(a, p->a, {}, g).state, y = files::read_log(bytes, p->a, {}, g).state;
				if (x == y) { continue; }
				std::fprintf(stderr, "    generation %llu:", (unsigned long long)g);
				for (unsigned i = 0; i < sc::count; ++i) {
					const std::uint64_t u = x.*files::log_scalars[i], v = y.*files::log_scalars[i];
					if (u != v) { std::fprintf(stderr, " %s %llu/%llu", scalar_names[i], (unsigned long long)u, (unsigned long long)v); }
				}
				for (const auto& [id, s] : x.segments) {
					const auto o = y.segments.find(id);
					if (o == y.segments.end()) {
						std::fprintf(stderr, " seg %llu only serial;", (unsigned long long)id);
					} else if (!(o->second == s)) {
						const files::log_segment& t = o->second;
						std::fprintf(stderr, " seg %llu (docs %llu/%llu, live %llu/%llu, length %llu/%llu, deleted %llu/%llu, size %llu/%llu);", (unsigned long long)id,
							(unsigned long long)s.doc_count, (unsigned long long)t.doc_count, (unsigned long long)s.live_count, (unsigned long long)t.live_count,
							(unsigned long long)s.live_length, (unsigned long long)t.live_length, (unsigned long long)s.deleted.size(), (unsigned long long)t.deleted.size(),
							(unsigned long long)s.size, (unsigned long long)t.size);
					}
				}
				for (const auto& [id, s] : y.segments) {
					if (!x.segments.count(id)) { std::fprintf(stderr, " seg %llu only parallel;", (unsigned long long)id); }
				}
				if (x.metadata != y.metadata) { std::fprintf(stderr, " metadata (%zu/%zu keys);", x.metadata.size(), y.metadata.size()); }
				if (!(x.fields == y.fields)) { std::fprintf(stderr, " fields;"); }
				if (x.pins != y.pins) { std::fprintf(stderr, " pins;"); }
				if (x.attributes != y.attributes) { std::fprintf(stderr, " attributes;"); }
				std::fprintf(stderr, "\n");
				break;
			}
		} catch (const std::exception& e) {
			std::fprintf(stderr, "    unreadable: %s\n", e.what());
		}
	}
}
// A sealed commit's directory against the serial commit's at the seal: every file of the serial
// one, byte for byte, and no other manifest (the builds after the seal leave segment files only).
static bool same_at_seal(const std::map<std::string, std::string>& serial, const fl::filesystem& fs) {
	for (const auto& [name, bytes] : serial) {
		try {
			if (fs.view(name) != bytes) { return false; }
		} catch (const std::exception&) {
			return false;
		}
	}
	for (const std::string& name : fs.list()) {
		if (!serial.count(name) && name.starts_with("manifest")) { return false; }
	}
	return true;
}

// A2 with builds off the writer, rule 1 (deletes naming frozen buffers), rule 2 (freeze points),
// rule 3 (installs in freeze order): verdicts, reads and every commit's bytes equal the serial run's.
static std::size_t froze_behind = 0, sealed_commits = 0, covered_seals = 0;

static void identity(std::uint64_t seed, bool keyed, std::size_t runs) {
	std::mt19937_64 r(seed * 31 + runs + (keyed ? 7 : 0));
	kv_index::options o;
	o.keyed = keyed;
	o.identity_seed = seed + 1;
	o.buffer_share = 1024 + r() % 3072;
	o.buffered_docs_cap = 5 + r() % 12;
	o.flush_threads = runs;
	o.flush_min_docs = 2;
	side serial(false, o), par(true, o);
	CHECK(par.ex.flush_groups == 1);
	std::mt19937_64 rs(seed), rp(seed);  // the same entries on both sides
	std::mt19937_64 chaos(seed ^ 0x5eed);
	// A group's checkpoint: sealed at one entry, completed a few entries later (the seal table, rules
	// 5 to 7); the serial run commits at the seal's entry.
	std::optional<std::uint64_t> seal;
	std::map<std::string, std::string> at_seal;
	int left = 0;
	bool covered = false;  // a bare commit covers it: the serial run flushes at the seal and commits only there
	int explained = 0;  // the run stops at its first difference: later ones follow from it
	const auto complete = [&](int i) {
		par.complete(*seal);
		const bool same = same_at_seal(at_seal, par.fs);
		if (!same) {
			std::fprintf(stderr, "FAIL: identity seed %llu keyed %d runs %zu: the sealed commit completed at entry %d differs\n", (unsigned long long)seed, int(keyed), runs, i);
			if (!explained++) { explain(at_seal, files_of(par.fs), true); }
		}
		CHECK(same);
		seal.reset();
	};
	for (int i = 0; i < 300; ++i) {
		if (explained) { return; }
		const transaction t = random_entry(rs, keyed);
		(void)random_entry(rp, keyed);
		const verdict a = serial.apply(t), b = par.apply(t);
		CHECK(a.result == b.result);
		CHECK(a.docids == b.docids);
		CHECK(a.versions == b.versions);
		if (peek::frozen(par.ix) > 1) { ++froze_behind; }  // a buffer behind an uninstalled one
		par.chaos(chaos);
		if (keyed) {
			const std::string k = "Q" + std::to_string(chaos() % 20);
			CHECK(serial.ix.get(k) == par.ix.get(k));
		}
		if (seal && left-- == 0 && !covered) {
			complete(i);
		} else if (seal && left < 0) {
			// A catalog-style bare commit between the seal and its complete covers it (rule 5).
			const std::uint64_t ha = serial.commit(), hb = par.commit();
			if (ha != hb) {
				std::fprintf(stderr, "FAIL: identity seed %llu keyed %d runs %zu: a bare commit over a seal at entry %d differs\n", (unsigned long long)seed, int(keyed), runs, i);
				if (!explained++) { explain(files_of(serial.fs), files_of(par.fs), false); }
			}
			CHECK(ha == hb);
			par.complete(*seal);
			CHECK(files_hash(par.fs) == hb);  // the stale seal writes nothing
			seal.reset();
			++covered_seals;
		} else if (!seal && chaos() % 25 == 0) {
			if (chaos() % 3) {
				covered = chaos() % 4 == 0;
				if (!covered) {
					(void)serial.commit();
					at_seal = files_of(serial.fs);
				} else {
					serial.ix.refresh();  // the seal's freeze, whose edit the bare commit writes
				}
				seal = gaccess::seal(par.ix);
				left = int(chaos() % 6);
				++sealed_commits;
			} else {
				const std::uint64_t ha = serial.commit(), hb = par.commit();
				if (ha != hb) {
					std::fprintf(stderr, "FAIL: identity seed %llu keyed %d runs %zu: commit at entry %d differs\n", (unsigned long long)seed, int(keyed), runs, i);
					if (!explained++) { explain(files_of(serial.fs), files_of(par.fs), false); }
				}
				CHECK(ha == hb);
			}
		}
	}
	if (explained) { return; }
	if (seal && covered) {
		const std::uint64_t ha = serial.commit(), hb = par.commit();
		CHECK(ha == hb);
		par.complete(*seal);
		seal.reset();
	}
	if (seal) { complete(300); }
	const std::uint64_t ha = serial.commit(), hb = par.commit();
	if (ha != hb) {
		std::fprintf(stderr, "FAIL: identity seed %llu keyed %d runs %zu: the last commit differs\n", (unsigned long long)seed, int(keyed), runs);
		if (!explained++) { explain(files_of(serial.fs), files_of(par.fs), false); }
	}
	CHECK(ha == hb);
	CHECK(serial.ix.digest() == par.ix.digest());
}

// Rule 4 by value: with one build held the next byte-driven freeze proceeds; past twice the limit
// the writer waits for the build a worker holds. Every apply starts below 2L, so the peak stays
// below 2L + T, T the most one apply adds to the accounted bytes: its records, its map entries and
// a lane chunk it opens, charged whole (4 KiB past a lane's first; L is 4 KiB here).
static void memory_bound() {
	kv_index::options o;
	o.keyed = true;
	o.buffer_share = 4096;
	side p(true, o);
	const std::uint64_t L = peek::limit(p.ix);
	const auto held = [&] { return peek::frozen_bytes(p.ix) + peek::active_bytes(p.ix); };
	std::uint64_t peak = 0, waits = 0, T = 0, late = 0;
	for (int i = 0; i < 200; ++i) {
		transaction t;
		t.ops.push_back(replace("K" + std::to_string(i), std::string(300, 'x')));
		for (int n = 0; n < 100; ++n) {
			const std::uint64_t before = held();
			const verdict v = p.ix.apply(t, {});
			if (v.result != verdict::flush_owed) {
				CHECK(v.result == verdict::accepted);
				if (before >= 2 * L && late++ == 0) { std::fprintf(stderr, "FAIL: memory_bound: entry %d applied at %llu, past 2L (L %llu)\n", i, (unsigned long long)before, (unsigned long long)L); }
				T = std::max<std::uint64_t>(T, held() - before);
				break;
			}
			const rotation r = gaccess::rotate(p.ix);
			// A worker takes every queued build at once: none runs on the writer.
			for (std::size_t k = 0; k < peek::frozen(p.ix); ++k) { (void)peek::hold(p.ix, k); }
			if (r == rotation::wait) {
				++waits;
				CHECK(held() >= 2 * L);
				p.finish_one();
			}
		}
		peak = std::max(peak, held());
		if (i == 20) { CHECK(peek::frozen(p.ix) >= 1); }  // a build in flight did not stop the writer
	}
	std::printf("memory_bound: L %llu, T %llu, peak %llu, %llu waits\n", (unsigned long long)L, (unsigned long long)T, (unsigned long long)peak, (unsigned long long)waits);
	if (waits == 0) { std::fprintf(stderr, "FAIL: memory_bound: the writer never waited at 2L\n"); }
	CHECK(waits > 0);
	CHECK(late == 0);
	CHECK(T <= wbuf::next_chunk(L) + 2048);  // one opened chunk, a record and its map growth
	if (peak >= 2 * L + T) { std::fprintf(stderr, "FAIL: memory_bound: peak %llu past 2L + T (L %llu, T %llu)\n", (unsigned long long)peak, (unsigned long long)L, (unsigned long long)T); }
	CHECK(peak < 2 * L + T);
	p.commit();
}

// A failed build (ENOSPC) stalls at its install and retries with its freeze-time ids; the index
// then equals the failure-free serial run byte for byte.
static void build_enospc() {
	kv_index::options o;
	o.keyed = true;
	o.identity_seed = 99;
	o.buffered_docs_cap = 4;
	side serial(false, o), par(true, o);
	std::mt19937_64 rs(5), rp(5);
	bool failed = false, stalled = false;
	std::vector<std::uint64_t> failed_ids;
	for (int i = 0; i < 60; ++i) {
		const transaction t = random_entry(rs, true);
		(void)random_entry(rp, true);
		CHECK(serial.apply(t).result == [&] {
			for (int n = 0; n < 100; ++n) {
				const verdict v = par.ix.apply(t, {});
				if (v.result != verdict::flush_owed) { return v.result; }
				const rotation r = gaccess::rotate(par.ix);
				if (r == rotation::stall) {
					stalled = true;
					CHECK(peek::frozen(par.ix) >= 1);
					CHECK(peek::ids(par.ix, 0) == failed_ids);  // the retry keeps its ids
					// A name the failed attempt left (a create that failed may): the rerun removes it.
					par.io.create_exclusive(index_detail::segment_name(failed_ids.front())).reset();
					continue;  // the host's resume(): the next rotate retries
				}
				CHECK(r == rotation::ready);
				if (!failed && peek::frozen(par.ix) >= 1 && !par.ex.queue.empty()) {
					failed_ids = peek::ids(par.ix, 0);
					par.fs.add_fault({fl::op::write, 1, ENOSPC});
					par.ex.run_all();  // the oldest build's first write fails
					failed = true;
				}
			}
			return verdict::outcome::invalid;
		}());
	}
	if (!stalled) { std::fprintf(stderr, "FAIL: build_enospc: no stall\n"); }
	CHECK(failed && stalled);
	const std::uint64_t ha = serial.commit(), hb = par.commit();
	if (ha != hb) { std::fprintf(stderr, "FAIL: build_enospc: the index differs from the serial run\n"); }
	CHECK(ha == hb);
}

// D1 by value: between a seal and its complete, deletes from a sealed installed segment and from a
// sealed unbuilt buffer (rule 1), metadata set and removed, a field declared, and a rotate that
// applies them; the complete rolls the log over. Its state equals the serial run's at the seal,
// and the next commit carries the post-seal changes once: equal to the serial run's.
static void post_seal_writes() {
	kv_index::options o;
	o.keyed = true;
	o.identity_seed = 77;
	o.buffered_docs_cap = 4;
	side serial(false, o), par(true, o);
	const auto both = [&](const transaction& t) { CHECK(serial.apply(t).result == par.apply(t).result); };
	both(tx({add("A1", "a"), add("A2", "b"), set_meta("m1", "x"), set_meta("m2", "y")}));
	CHECK(serial.commit() == par.commit());
	both(tx({add("B1", "c"), add("B2", "d")}));
	peek::owe_rollover(serial.ix);
	(void)serial.commit();
	const auto at_seal = files_of(serial.fs);
	peek::owe_rollover(par.ix);
	const std::uint64_t e = gaccess::seal(par.ix);
	CHECK(peek::frozen(par.ix) == 1);  // B1 and B2, unbuilt
	operation drop;
	drop.type = operation::delete_meta;
	drop.meta_key = "m2";
	transaction t = tx({erase("A1"), erase("B1"), set_meta("m1", "z"), drop});
	t.fields.push_back({"f1"});
	both(t);
	for (int i = 0; i < 8 && peek::frozen(par.ix) < 2; ++i) { both(tx({add("C" + std::to_string(i), "e")})); }  // a rotate freezes and applies the deletes
	CHECK(peek::frozen(par.ix) == 2);
	par.complete(e);
	if (!same_at_seal(at_seal, par.fs)) { std::fprintf(stderr, "FAIL: post_seal_writes: the sealed rollover differs from the serial commit at the seal\n"); ++failures; }
	const std::uint64_t ha = serial.commit(), hb = par.commit();
	if (ha != hb) { std::fprintf(stderr, "FAIL: post_seal_writes: the next commit differs from the serial run's\n"); ++failures; }
	CHECK(!par.ix.get("A1") && !par.ix.get("B1") && par.ix.get("B2"));
}

// D6 with a seal pending: ENOSPC on the seal's build with a later buffer frozen behind it. Item 2
// stalls with nothing installed, the retry (the resume) keeps the ids and removes what the failed
// attempt left, and the sealed commit and the next one equal the serial run's.
static void seal_enospc() {
	kv_index::options o;
	o.keyed = true;
	o.identity_seed = 55;
	o.buffered_docs_cap = 4;
	side serial(false, o), par(true, o);
	const auto both = [&](const transaction& t) { CHECK(serial.apply(t).result == par.apply(t).result); };
	both(tx({add("A1", "a"), add("A2", "b")}));
	(void)serial.commit();
	const auto at_seal = files_of(serial.fs);
	const std::uint64_t e = gaccess::seal(par.ix);
	CHECK(peek::frozen(par.ix) == 1);
	if (peek::frozen(par.ix) != 1) { return; }
	const auto ids = peek::ids(par.ix, 0);
	for (int i = 0; i < 8 && peek::frozen(par.ix) < 2; ++i) { both(tx({add("C" + std::to_string(i), "c")})); }
	CHECK(peek::frozen(par.ix) == 2);
	par.fs.add_fault({fl::op::write, 1, ENOSPC});
	CHECK(gaccess::settle_seal(par.ix, e) == rotation::stall);
	CHECK(peek::frozen(par.ix) == 2 && peek::ids(par.ix, 0) == ids && !par.ix.fenced());
	par.io.create_exclusive(index_detail::segment_name(ids.front())).reset();  // a name the failed attempt left
	try {
		par.complete(e);
		if (!same_at_seal(at_seal, par.fs)) { std::fprintf(stderr, "FAIL: seal_enospc: the sealed commit differs from the serial commit at the seal\n"); ++failures; }
		const std::uint64_t ha = serial.commit(), hb = par.commit();
		if (ha != hb) { std::fprintf(stderr, "FAIL: seal_enospc: the next commit differs from the serial run's\n"); ++failures; }
	} catch (const std::exception& x) {
		std::fprintf(stderr, "FAIL: seal_enospc: the retry failed: %s\n", x.what());
		++failures;
	}
}

// The writer's own rerun (a commit after one whose build failed) reuses the freeze's ids: a name
// the failed attempt left under them is removed first, and the commit equals the serial run's.
static void build_leftover() {
	kv_index::options o;
	o.keyed = true;
	o.identity_seed = 98;
	side twin(false, o), s(false, o);
	const transaction first = tx({add("Q1", "a"), add("Q2", "b")}), second = tx({add("Q3", "c"), replace("Q1", "d")});
	CHECK(twin.apply(first).result == verdict::accepted && s.apply(first).result == verdict::accepted);
	(void)twin.commit();
	(void)s.commit();
	CHECK(twin.apply(second).result == verdict::accepted && s.apply(second).result == verdict::accepted);
	const std::uint64_t want = twin.commit();
	s.fs.add_fault({fl::op::write, 1, ENOSPC});
	bool space = false;
	try {
		s.ix.commit();
	} catch (const std::system_error& e) {
		space = e.code().value() == ENOSPC;
	}
	CHECK(space && !s.ix.fenced() && peek::frozen(s.ix) == 1);
	if (!space || peek::frozen(s.ix) != 1) { return; }
	s.io.create_exclusive(index_detail::segment_name(peek::ids(s.ix, 0).front())).reset();
	try {
		if (s.commit() != want) { std::fprintf(stderr, "FAIL: build_leftover: the index differs from the serial run\n"); ++failures; }
	} catch (const std::exception& e) {
		std::fprintf(stderr, "FAIL: build_leftover: the rerun failed: %s\n", e.what());
		++failures;
	}
}

// N4 by value: a frozen buffer's storage reservation ends at its install, so the active buffer's
// share equals the serial run's at every entry (the serial flush ends them all at its freeze).
static void storage_reservation() {
	byte_budget ss(std::uint64_t(1) << 40), sp(std::uint64_t(1) << 40);
	kv_index::options o;
	o.keyed = true;
	o.identity_seed = 7;
	o.buffer_share = 2048;
	o.buffered_docs_cap = 6;
	kv_index::options os = o, op = o;
	os.storage = &ss;
	op.storage = &sp;
	side serial(false, os), par(true, op);
	std::mt19937_64 rs(11), rp(11), chaos(12);
	std::size_t frozen_seen = 0;
	for (int i = 0; i < 200; ++i) {
		const transaction t = random_entry(rs, true);
		(void)random_entry(rp, true);
		CHECK(serial.apply(t).result == par.apply(t).result);
		const std::uint64_t active = peek::reserved(par.ix) - peek::frozen_reserved(par.ix), want = peek::reserved(serial.ix);
		if (active != want) { std::fprintf(stderr, "FAIL: storage_reservation: entry %d: the active buffer reserves %llu, the serial run %llu\n", i, (unsigned long long)active, (unsigned long long)want); }
		CHECK(active == want);
		if (peek::frozen(par.ix)) { ++frozen_seen; }
		par.chaos(chaos);
		if (i % 40 == 39) {
			(void)serial.commit();
			(void)par.commit();
			CHECK(peek::reserved(serial.ix) == 0 && peek::reserved(par.ix) == 0 && peek::frozen_reserved(par.ix) == 0);
		}
	}
	CHECK(frozen_seen > 0);
}

// An install replaces the metadata whole: its rollover writes the source's keys, values and
// removals, which the seal reads from the change list, so a reopen reads what the live index does.
static void install_metadata() {
	using meta = std::map<std::string, std::string>;
	kv_index::options o;
	o.keyed = true;
	o.identity_seed = 3;
	fl::filesystem sfs;
	fl::io sio{sfs};
	std::uint64_t g = 0;
	{
		auto s = kv_index::create(sio, o, uuid_of("pi-source"));
		s.apply(tx({add("S1", "one"), set_meta("b", "3"), set_meta("s", "1")}), {});
		s.commit();
		g = s.checkpoint();
		s.close();
	}
	fl::filesystem fs;
	fl::io io{fs};
	const meta want{{"b", "3"}, {"s", "1"}};
	{
		auto ix = kv_index::create(io, o, uuid_of("pi"));
		ix.apply(tx({add("T1", "x"), set_meta("a", "1"), set_meta("b", "2")}), {});
		ix.commit();
		ix.apply(tx({set_meta("c", "uncommitted")}), {});
		ix.install(sio, g);
		CHECK(ix.metadata() == want);
		ix.close();
	}
	{
		auto ix = kv_index::open(io, o);
		if (ix.metadata() != want) { std::fprintf(stderr, "FAIL: install_metadata: the reopened install holds %zu keys, not the source's 2\n", ix.metadata().size()); }
		CHECK(ix.metadata() == want);
		CHECK(ix.get("S1") == std::optional<std::string>("one") && !ix.get("T1"));
		ix.apply(tx({set_meta("d", "4")}), {});
		ix.commit();  // an edit on the rolled head
		ix.close();
	}
	const meta after{{"b", "3"}, {"d", "4"}, {"s", "1"}};
	CHECK(kv_index::open(io, o).metadata() == after);
}

// Applies t through its flush points as the group's driver does: a wait parks until a build ends
// (counted before the rotate), so a descheduled worker delays the entry and never drops it.
static verdict apply_through(kv_index& ix, const transaction& t) {
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
	for (;;) {
		const verdict v = ix.apply(t, {});
		if (v.result != verdict::flush_owed) { return v; }
		const std::uint64_t seen = gaccess::builds_finished(ix);
		if (gaccess::rotate(ix) != rotation::wait) { continue; }
		while (gaccess::builds_finished(ix) == seen) {
			if (std::chrono::steady_clock::now() > deadline) {
				std::fprintf(stderr, "FAIL: parallel_ingest: no build ended in 120 s\n");
				std::exit(1);
			}
			std::this_thread::sleep_for(std::chrono::microseconds(50));
		}
	}
}

// The index's directory with the first segment create off the writer's thread held for `hold`: a
// build worker descheduled for that long, as a loaded CI host does.
class held_io final : public kronuz::journal::IO {
public:
	held_io(fl::io& in, std::chrono::milliseconds hold) : in_(in), hold_(hold), writer_(std::this_thread::get_id()) {}
	std::unique_ptr<kronuz::journal::OwnerLock> acquire_owner(bool c) override { return in_.acquire_owner(c); }
	std::unique_ptr<kronuz::journal::OwnerLock> acquire_directory_owner() override { return in_.acquire_directory_owner(); }
	kronuz::journal::FilesystemClass directory_filesystem() const override { return in_.directory_filesystem(); }
	kronuz::journal::DirectoryTrust directory_trust() const override { return in_.directory_trust(); }
	std::unique_ptr<kronuz::journal::File> open_existing(std::string_view n) override { return in_.open_existing(n); }
	std::unique_ptr<kronuz::journal::File> create_exclusive(std::string_view n) override {
		if (n.starts_with("seg-") && std::this_thread::get_id() != writer_ && !held_.exchange(true)) { std::this_thread::sleep_for(hold_); }
		return in_.create_exclusive(n);
	}
	std::unique_ptr<kronuz::journal::File> open_existing_read_only(std::string_view n) override { return in_.open_existing_read_only(n); }
	void open_existing_read_only_into(std::string_view n, kronuz::journal::File& f) override { in_.open_existing_read_only_into(n, f); }
	std::unique_ptr<kronuz::journal::File> open_reclaim_candidate_read_only(std::string_view n) override { return in_.open_reclaim_candidate_read_only(n); }
	bool open_reclaim_candidate_read_only_into(std::string_view n, kronuz::journal::File& f) override { return in_.open_reclaim_candidate_read_only_into(n, f); }
	void replace(std::string_view a, std::string_view b) override { in_.replace(a, b); }
	void remove(std::string_view n) override { in_.remove(n); }
	std::unique_ptr<kronuz::journal::DirectoryCursor> scan_directory() override { return in_.scan_directory(); }
	std::optional<kronuz::journal::EntryFootprint> entry_footprint(std::string_view n) override { return in_.entry_footprint(n); }
	void sync_directory() override { in_.sync_directory(); }
	void flush_device() override { in_.flush_device(); }

private:
	fl::io& in_;
	std::chrono::milliseconds hold_;
	std::thread::id writer_;
	std::atomic<bool> held_{false};
};

// Builds on a real pool's workers while the writer applies and reads the frozen buffers they build
// from (N3), as strata::group drives it: the TSan case. Every commit equals the inline run's.
static void threaded(std::uint64_t seed, std::chrono::milliseconds starve = std::chrono::milliseconds(0)) {
	WorkPool::Options po;
	po.threads = 3;
	WorkPool pool(po);
	work_pool_executor ex(pool, 1);
	kv_index::options o;
	o.keyed = true;
	o.identity_seed = seed + 1;
	o.buffer_share = 2048;
	o.buffered_docs_cap = 8;
	side serial(false, o);
	fl::filesystem fs;
	fl::io plain(fs);
	held_io held(plain, starve);
	kronuz::journal::IO& io = starve.count() ? static_cast<kronuz::journal::IO&>(held) : plain;
	o.defer_io = true;
	o.background = &ex;
	auto ix = kv_index::create(io, o, uuid_of("pi"));
	std::mt19937_64 rs(seed), rp(seed), reads(seed + 1);
	for (int i = 0; i < (starve.count() ? 120 : 400); ++i) {
		const transaction t = random_entry(rs, true);
		(void)random_entry(rp, true);
		const verdict a = serial.apply(t);
		const verdict b = apply_through(ix, t);
		CHECK(a.result == b.result && a.docids == b.docids && a.versions == b.versions);
		const std::string k = "Q" + std::to_string(reads() % 20);
		CHECK(serial.ix.get(k) == ix.get(k));  // through the frozen buffers while workers build them
		if (i % 50 == 49) {
			while (gaccess::drain_builds(ix) == rotation::wait) { std::this_thread::yield(); }
			ix.commit();
			ix.wait_deletes();  // the pool's deletes, which the serial run makes inline
			const std::uint64_t ha = serial.commit(), hb = files_hash(fs);
			if (ha != hb) { std::fprintf(stderr, "FAIL: threaded seed %llu: commit at entry %d differs\n", (unsigned long long)seed, i); }
			CHECK(ha == hb);
		}
	}
	ix.close();
}

// threaded with the first worker's segment create held 1.5 s: the writer waits for the build to end
// and every commit still equals the inline run's.
static void starved_worker() { threaded(0, std::chrono::milliseconds(1500)); }

// Xapiand's binding (D4): work_pool_executor(pool, 1) with a block_guard that counts, and every
// background worker held by a long merge. The writer claims the queued builds itself: a checkpoint
// completes and the guard never runs while it ingests.
static std::atomic<int> guard_calls{0};
static void counting_guard(const char*) noexcept { ++guard_calls; }

// close() over frozen buffers whose builds never ran: end_merges and clear_buffer each drop the
// builds, and the second must not wait on a build the first claimed. It returns, and the index
// reopens to its last commit, by value.
static void close_with_queued_builds() {
	kv_index::options o;
	o.keyed = true;
	o.buffered_docs_cap = 4;
	side par(true, o);
	(void)par.apply(tx({add("A1", "a")}));
	(void)par.commit();
	for (int i = 0; i < 16 && peek::frozen(par.ix) < 2; ++i) { (void)par.apply(tx({add("B" + std::to_string(i), "b")})); }
	CHECK(peek::frozen(par.ix) == 2 && !peek::running(par.ix, 0) && !peek::running(par.ix, 1));
	std::atomic<bool> done{false};
	std::thread closer([&] {
		par.ix.close();
		done = true;
	});
	const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
	while (!done && std::chrono::steady_clock::now() < end) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
	if (!done) {
		std::fprintf(stderr, "FAIL: close_with_queued_builds: close() waits forever on a build it dropped\n");
		std::_Exit(3);
	}
	closer.join();
	kv_index::options r;
	r.keyed = true;
	auto again = kv_index::open(par.io, r);
	CHECK(again.get("A1") == std::optional<std::string>("a"));
	CHECK(!again.get("B0"));
	again.close();
}

static void xapiand_binding() {
	WorkPool::Options po;
	po.threads = 3;  // two background workers beside the reserve
	po.block_guard = &counting_guard;
	WorkPool pool(po);
	work_pool_executor ex(pool, 1);
	std::atomic<bool> release{false};
	std::atomic<int> holding{0};
	auto m1 = ex.open(), m2 = ex.open();
	for (auto* g : {m1.get(), m2.get()}) {
		g->post([&](const task::cancel_token&) {
			++holding;
			while (!release.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
		});
	}
	while (holding.load() < 2) { std::this_thread::yield(); }
	fl::filesystem fs;
	fl::io io(fs);
	kv_index::options o;
	o.keyed = true;
	o.defer_io = true;
	o.background = &ex;
	o.buffered_docs_cap = 4;
	auto ix = kv_index::create(io, o, uuid_of("xb"));
	// A watchdog ends the merges if the writer ever waits for a worker, so a failure is a count, not a hang.
	std::thread watchdog([&] {
		for (int n = 0; n < 5000 && !release.load(); ++n) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
		release = true;
	});
	std::mt19937_64 r(3);
	const auto started = std::chrono::steady_clock::now();
	int waits = 0;
	for (int i = 0; i < 100; ++i) {
		const transaction t = random_entry(r, true);
		for (int n = 0; n < 1000; ++n) {
			const verdict v = ix.apply(t, {});
			if (v.result != verdict::flush_owed) { break; }
			if (gaccess::rotate(ix) == rotation::wait) { ++waits; }
		}
	}
	while (gaccess::drain_builds(ix) == rotation::wait) { ++waits; }
	ix.commit();
	const auto took = std::chrono::steady_clock::now() - started;
	const int calls = guard_calls.load();
	const bool held_through = !release.load();
	release = true;
	watchdog.join();
	if (calls != 0) { std::fprintf(stderr, "FAIL: xapiand_binding: the block guard ran %d times while ingesting\n", calls); }
	CHECK(calls == 0);
	CHECK(waits == 0);  // nothing ran on a worker: the writer claimed every build
	CHECK(held_through);  // the merges held the workers throughout
	CHECK(took < std::chrono::seconds(4));
	m1.reset();
	m2.reset();
	ix.close();
}

// Groups queued apart, each run when the test says: merges, scan runs, deletes, then builds, in
// the order start_merges opens them. `inline_builds`: no build group, so the flush point builds.
struct staged_executor final : executor {
	struct staged_group final : group {
		std::deque<work> queue;
		void post(work w) override { queue.push_back(std::move(w)); }
		void cancel() noexcept override {}
		void wait() override { run(); }
		void run() {
			while (!queue.empty()) {
				work w = std::move(queue.front());
				queue.pop_front();
				task::cancel_source s;
				w(s.token());
			}
		}
	};
	bool inline_builds = false;
	std::vector<staged_group*> groups;  // merges, runs, deletes, builds
	std::unique_ptr<group> open() override {
		auto g = std::make_unique<staged_group>();
		groups.push_back(g.get());
		return g;
	}
	std::unique_ptr<group> open_for(work_kind k) override {
		if (k == work_kind::flush && inline_builds) { return nullptr; }
		return open();
	}
	std::uint64_t now() override { return 0; }
	bool sleep_until(std::uint64_t, const task::cancel_token&) override { return true; }
	std::size_t queued(std::size_t g) const { return groups.size() > g ? groups[g]->queue.size() : 0; }
	void run(std::size_t g) {
		if (groups.size() > g) { groups[g]->run(); }
	}
	void run_all() {
		for (auto* g : groups) { g->run(); }
	}
};

// Rule 6 by value: a merge of segments only the seal names, finished between the seal and its
// complete, publishes at the finish, not at the chores of the entries applied meanwhile (which
// would reclaim its sources before the sealed edit names them). Its twin finishes the same merge
// after the complete: both sealed commits and the next commits are equal byte for byte.
static void merge_between_seal_and_complete() {
	struct run {
		std::map<std::string, std::string> sealed, next;
		std::size_t segs_in_window = 0;
		bool in_window = false, at_seal = false, at_end = false;  // the merge's output live there
	};
	const auto drive = [](bool inside) {
		kv_index::options o;
		o.keyed = true;
		o.identity_seed = 31;
		o.buffered_docs_cap = 4;
		o.flush_min_docs = 2;
		o.defer_io = true;
		fl::filesystem fs;
		fl::io io(fs);
		staged_executor x;
		o.background = &x;
		auto ix = kv_index::create(io, o, uuid_of("pi"));
		constexpr std::size_t merges = 0, deletes = 2, builds = 3;
		std::mt19937_64 r(8);
		const auto entry = [&] {
			const transaction t = random_entry(r, true);
			for (int n = 0; n < 1000; ++n) {
				if (ix.apply(t, {}).result != verdict::flush_owed) { return; }
				while (gaccess::rotate(ix) == rotation::wait) { x.run(builds); }
			}
			CHECK(false);
		};
		const auto drain = [&] {
			while (gaccess::drain_builds(ix) == rotation::wait) { x.run(builds); }
		};
		// New keys only: no segment dies whole, so the merge's sources all stand at its publication.
		int fresh = 0;
		const auto add_entry = [&] {
			const transaction t = tx({add("N" + std::to_string(fresh), "new " + std::to_string(fresh))});
			++fresh;
			for (int n = 0; n < 1000; ++n) {
				if (ix.apply(t, {}).result != verdict::flush_owed) { return; }
				while (gaccess::rotate(ix) == rotation::wait) { x.run(builds); }
			}
			CHECK(false);
		};
		for (int round = 0; round < 4; ++round) {
			for (int i = 0; i < 6; ++i) { entry(); }
			drain();
			ix.commit();
			x.run_all();
		}
		// Segments no durable head names yet, the seal over them, then a merge of every segment.
		for (int i = 0; i < 6; ++i) { add_entry(); }
		ix.refresh();
		const std::uint64_t e = gaccess::seal(ix);
		peek::start_merge(ix);
		CHECK(x.queued(merges) == 1);
		const std::uint64_t id = peek::merge_id(ix);
		if (inside) { x.run(merges); }  // finished between the seal and its complete
		for (int i = 0; i < 5; ++i) {
			add_entry();
			ix.check_in();  // the host's chores after each entry find it finished
		}
		x.run(deletes);
		run out;
		out.segs_in_window = ix.segments().size();
		out.in_window = peek::live_segment(ix, id);
		while (gaccess::settle_seal(ix, e) == rotation::wait) { x.run(builds); }
		gaccess::commit_sealed(ix, e);
		out.at_seal = peek::live_segment(ix, id);
		x.run(deletes);
		out.sealed = files_of(fs);
		// The merge's own files, which only the inside run has written by now: no edit names them.
		for (const auto& n : {index_detail::segment_name(id), index_detail::spill_name(id), index_detail::forward_name(id), index_detail::records_name(id)}) { out.sealed.erase(n); }
		x.run(merges);
		drain();
		ix.commit();
		x.run_all();
		out.next = files_of(fs);
		out.at_end = peek::live_segment(ix, id);
		ix.close();
		return out;
	};
	const run in = drive(true), after = drive(false);
	// Inside: held through the window, published at the seal's finish; the twin's at its commit.
	if (in.in_window || !in.at_seal || !in.at_end || after.in_window || after.at_seal || !after.at_end) {
		std::fprintf(stderr, "FAIL: merge_between_seal_and_complete: the merge's output live in the window %d/%d, at the seal %d/%d, at the end %d/%d (inside/twin)\n",
			in.in_window, after.in_window, in.at_seal, after.at_seal, in.at_end, after.at_end);
		++failures;
	}
	if (in.segs_in_window != after.segs_in_window) { std::fprintf(stderr, "FAIL: merge_between_seal_and_complete: the merge published before the seal's complete\n"); ++failures; }
	if (in.sealed != after.sealed) {
		std::fprintf(stderr, "FAIL: merge_between_seal_and_complete: the sealed commit differs from its twin's\n");
		explain(after.sealed, in.sealed, false);
		++failures;
	}
	if (in.next != after.next) {
		std::fprintf(stderr, "FAIL: merge_between_seal_and_complete: the next commit differs from its twin's\n");
		explain(after.next, in.next, false);
		++failures;
	}
}

// The writer's applies, counted for the builds a worker runs beside them (reported, never failing).
static std::atomic<std::uint64_t> applies_started{0};
static std::atomic<bool> applying{false};
// work_pool_executor whose build work notes whether an apply ran while it ran.
struct overlap_executor final : executor {
	struct counted final : group {
		std::unique_ptr<group> inner;
		overlap_executor* e;
		void post(work w) override {
			inner->post([e = e, w = std::move(w)](const task::cancel_token& stop) {
				const std::uint64_t before = applies_started.load();
				const bool during = applying.load();
				w(stop);
				++e->builds;
				if (during || applying.load() || applies_started.load() != before) { ++e->overlapped; }
			});
		}
		void cancel() noexcept override { inner->cancel(); }
		void wait() override { inner->wait(); }
	};
	executor& inner;
	std::atomic<std::uint64_t> builds{0}, overlapped{0};
	explicit overlap_executor(executor& x) : inner(x) {}
	std::unique_ptr<group> open() override { return inner.open(); }
	std::unique_ptr<group> open_for(work_kind k) override {
		if (k != work_kind::flush) { return inner.open_for(k); }
		auto g = std::make_unique<counted>();
		g->inner = inner.open_for(k);
		g->e = this;
		return g;
	}
	std::uint64_t now() override { return inner.now(); }
	bool sleep_until(std::uint64_t t, const task::cancel_token& stop) override { return inner.sleep_until(t, stop); }
};

// C2: threaded with the group's two checkpoint items and a reader. Seals at random entries complete
// a few entries later (settle_seal, then commit_sealed) while workers build the sealed buffers and
// later ones; each commit holds the serial commit's files byte for byte (the reader's views may
// keep older segment files). A reader thread searches the published views throughout: every value
// it reads is one the writer wrote for that key.
static void threaded_sealed(std::uint64_t seed) {
	WorkPool::Options wo;
	wo.threads = 3;
	WorkPool pool(wo);
	work_pool_executor wx(pool, 1);
	overlap_executor ex(wx);
	kv_index::options o;
	o.keyed = true;
	o.identity_seed = seed + 1;
	o.buffer_share = 2048;
	o.buffered_docs_cap = 8;
	side serial(false, o);
	fl::filesystem fs;
	fl::io io(fs);
	reader_registry reg{8};
	o.defer_io = true;
	o.background = &ex;
	o.readers = &reg;
	auto ix = kv_index::create(io, o, uuid_of("pi"));
	auto rd = ix.reader();
	std::mutex mu;
	std::set<std::pair<std::string, std::string>> written;  // (key, value), before its apply
	std::atomic<bool> stop{false};
	std::atomic<std::uint64_t> views{0}, found{0}, foreign{0};
	std::thread reader([&] {
		std::mt19937_64 r(seed + 7);
		while (!stop.load()) {
			try {
				const auto v = rd.acquire();
				for (int k = 0; k < 20; ++k) {
					const std::string key = "Q" + std::to_string(k);
					const auto got = v->get(key);
					if (!got) { continue; }
					++found;
					std::lock_guard l(mu);
					if (!written.count({key, *got})) { ++foreign; }
				}
				++views;
			} catch (const index_closed&) {
				return;
			}
		}
	});
	std::mt19937_64 rs(seed), rp(seed), chance(seed + 3);
	std::optional<std::uint64_t> seal;
	std::map<std::string, std::string> at_seal;
	int left = 0;
	std::size_t sealed = 0, bad = 0;
	for (int i = 0; i < 400; ++i) {
		const transaction t = random_entry(rs, true);
		(void)random_entry(rp, true);
		{
			std::lock_guard l(mu);
			for (const auto& op : t.ops) {
				if (!op.doc.key.empty()) { written.emplace(op.doc.key, op.doc.stored); }
			}
		}
		const verdict a = serial.apply(t);
		++applies_started;
		applying = true;
		const verdict b = apply_through(ix, t);
		applying = false;
		CHECK(a.result == b.result && a.docids == b.docids && a.versions == b.versions);
		if (seal && left-- == 0) {
			while (gaccess::settle_seal(ix, *seal) == rotation::wait) { std::this_thread::yield(); }
			gaccess::commit_sealed(ix, *seal);
			ix.wait_deletes();
			if (!same_at_seal(at_seal, fs)) {
				if (!bad++) {
					std::fprintf(stderr, "FAIL: threaded_sealed seed %llu: the sealed commit completed at entry %d differs\n", (unsigned long long)seed, i);
					explain(at_seal, files_of(fs), true);
				}
				++failures;
			}
			seal.reset();
		} else if (!seal && chance() % 20 == 0) {
			(void)serial.commit();
			at_seal = files_of(serial.fs);
			seal = gaccess::seal(ix);
			left = int(chance() % 6);
			++sealed;
		} else if (!seal && i % 50 == 49) {
			while (gaccess::drain_builds(ix) == rotation::wait) { std::this_thread::yield(); }
			ix.commit();
			ix.wait_deletes();
			(void)serial.commit();
			if (!same_at_seal(files_of(serial.fs), fs)) {
				if (!bad++) {
					std::fprintf(stderr, "FAIL: threaded_sealed seed %llu: commit at entry %d differs\n", (unsigned long long)seed, i);
					explain(files_of(serial.fs), files_of(fs), true);
				}
				++failures;
			}
		}
	}
	if (seal) {
		while (gaccess::settle_seal(ix, *seal) == rotation::wait) { std::this_thread::yield(); }
		gaccess::commit_sealed(ix, *seal);
	}
	while (gaccess::drain_builds(ix) == rotation::wait) { std::this_thread::yield(); }
	ix.commit();
	(void)serial.commit();
	CHECK(serial.ix.digest() == ix.digest());
	stop = true;
	reader.join();
	ix.close();
	std::printf("threaded_sealed seed %llu: %zu sealed commits, %llu worker builds, %llu beside an apply, %llu views read (%llu hits)\n", (unsigned long long)seed, sealed,
		(unsigned long long)ex.builds.load(), (unsigned long long)ex.overlapped.load(), (unsigned long long)views.load(), (unsigned long long)found.load());
	if (foreign) { std::fprintf(stderr, "FAIL: threaded_sealed seed %llu: the reader read %llu values never written\n", (unsigned long long)seed, (unsigned long long)foreign.load()); }
	CHECK(foreign == 0);
	CHECK(sealed > 0);
}

int main() {
	for (std::uint64_t seed = 0; seed < 12; ++seed) {
		for (const bool keyed : {true, false}) {
			for (const std::size_t runs : {1, 2}) { identity(seed, keyed, runs); }
		}
	}
	if (froze_behind == 0) { std::fprintf(stderr, "FAIL: identity: no buffer froze behind an uninstalled one\n"); }
	CHECK(froze_behind > 0);
	if (sealed_commits == 0 || covered_seals == 0) { std::fprintf(stderr, "FAIL: identity: sealed %zu, covered %zu\n", sealed_commits, covered_seals); }
	CHECK(sealed_commits > 0 && covered_seals > 0);
	memory_bound();
	post_seal_writes();
	build_enospc();
	build_leftover();
	seal_enospc();
	storage_reservation();
	install_metadata();
	merge_between_seal_and_complete();
	close_with_queued_builds();
	for (std::uint64_t seed = 0; seed < 3; ++seed) { threaded(seed); }
	starved_worker();
	for (std::uint64_t seed = 0; seed < 3; ++seed) { threaded_sealed(seed); }
	xapiand_binding();
	if (failures) { std::fprintf(stderr, "FAIL: parallel_ingest: %d checks failed\n", failures); }
	return failures ? 1 : 0;
}
