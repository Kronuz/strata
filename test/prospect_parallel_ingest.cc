// docs/design/parallel-ingest.md on an inverting layout, prospect's search layout (built by
// test/prospect_parallel_ingest.sh against this checkout): `flush_active` inverts a frozen buffer
// off the writer while the writer applies into the next one.
//   threaded: builds on a real pool's workers, seals completed a few entries later, a reader
//     thread searching the published views; every commit equals the inline run's (the TSan case).
//   supersede_frozen (D2, rule 7): B1's build held, B2 replacing B1's keys frozen after the seal;
//     the seal's finish publishes its cut, so a search finds exactly one copy of each key.
#include "faultlab/faultfs.h"
#include "prospect/index.hh"
#include "strata/core/executor.hh"
#include "strata/core/work_pool_executor.hh"

#include <atomic>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>

namespace strata {
struct index_test_access {
	template <class Ix>
	static std::size_t frozen(const Ix& ix) { return ix.frozen_.size(); }
	template <class Ix>
	static bool hold(Ix& ix, std::size_t i) { return ix.frozen_[i]->job->claim(); }
	template <class Ix>
	static void finish(Ix& ix, std::size_t i) {
		const auto b = ix.frozen_[i];
		Ix::run_build(*b, *b->job, ix.build_env_now());
		ix.built_->finished.fetch_add(1);
	}
	template <class Ix>
	static bool inverting(const Ix& ix) { return ix.inverting(); }
};
}  // namespace strata

namespace {

namespace fl = kronuz::faultlab;
using peek = strata::index_test_access;
using gaccess = strata::group_access<prospect::search_layout>;
using rotation = gaccess::rotation;
int failures = 0;
#define CHECK(cond) \
	do { \
		if (!(cond)) { std::fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); if (++failures > 30) std::exit(1); } \
	} while (0)

constexpr std::array<char, 16> uuid{'p', 'i'};

// The operations' bytes, kept for the process: an operation's views are borrowed until apply
// returns, and the transactions built from them are applied later.
std::string_view kept(std::string_view s) {
	static std::mutex mu;
	static strata::view_storage bytes(std::size_t(1) << 20);
	const std::lock_guard lock(mu);
	return bytes.copy(s);
}
prospect::operation put(std::string_view key, std::string_view value) {
	prospect::operation op;
	op.type = prospect::operation::replace_key;
	op.key = kept(key);
	op.doc.key = op.key;
	op.doc.field().text = std::string(value) + " w" + std::to_string(value.size() % 7) + " common";
	op.doc.field().split_text = true;
	op.doc.stored = kept(value);
	return op;
}
prospect::operation erase(std::string_view key) {
	prospect::operation op;
	op.type = prospect::operation::delete_key;
	op.key = kept(key);
	return op;
}
prospect::transaction tx(std::vector<prospect::operation> ops) {
	prospect::transaction t;
	t.fields = {{"text", strata::field_role::indexed, strata::field_postings::positions, false}};
	t.ops = std::move(ops);
	return t;
}

std::map<std::string, std::string> files_of(const fl::filesystem& fs) {
	std::map<std::string, std::string> out;
	for (const std::string& name : fs.list()) {
		try {
			out.emplace(name, std::string(fs.view(name)));
		} catch (const std::exception&) {}
	}
	return out;
}
// The serial commit's files, byte for byte, and no other manifest.
bool same_at_seal(const std::map<std::string, std::string>& serial, const fl::filesystem& fs) {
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

// A view's live copies of each key, over its segments (an inverting layout's views hold no buffer).
template <class View>
std::map<std::string, int> copies(const View& v) {
	std::map<std::string, int> n;
	for (const auto& s : v.segments()) {
		s.seg()->template get<strata::keys_plugin>().each_key([&](std::string_view key, strata::ordinal_t o) {
			if (s.live(o)) { ++n[std::string(key)]; }
		});
	}
	return n;
}

// Posted work waits here until the test runs it.
struct held_executor final : strata::executor {
	struct held_group final : group {
		held_executor* e;
		explicit held_group(held_executor* x) : e(x) {}
		void post(work w) override { e->queue.push_back(std::move(w)); }
		void cancel() noexcept override {}
		void wait() override { e->run_all(); }
	};
	std::deque<work> queue;
	std::unique_ptr<group> open() override { return std::make_unique<held_group>(this); }
	std::uint64_t now() override { return 0; }
	bool sleep_until(std::uint64_t, const task::cancel_token&) override { return true; }
	void run_all() {
		while (!queue.empty()) {
			work w = std::move(queue.front());
			queue.pop_front();
			task::cancel_source s;
			w(s.token());
		}
	}
};

prospect::index::options base_options(std::uint64_t seed) {
	prospect::index::options o;
	o.keyed = true;
	o.identity_seed = seed + 1;
	o.flush_threads = 1;  // the inverting buffer
	o.buffer_share = 8192;
	o.buffered_docs_cap = 8;
	o.defer_io = true;
	return o;
}

// Applies `t`, rotating at each flush point; `on_wait` runs while the front build is a worker's.
template <class F>
strata::verdict apply(prospect::index& ix, const prospect::transaction& t, F on_wait) {
	for (int n = 0; n < 100000; ++n) {
		const strata::verdict v = ix.apply(t, {});
		if (v.result != strata::verdict::flush_owed) { return v; }
		if (gaccess::rotate(ix) == rotation::wait) { on_wait(); }
	}
	CHECK(false);
	return {};
}
template <class F>
void drain(prospect::index& ix, F on_wait) {
	while (gaccess::drain_builds(ix) == rotation::wait) { on_wait(); }
}

prospect::transaction random_entry(std::mt19937_64& r) {
	std::vector<prospect::operation> ops;
	for (std::size_t k = 1 + r() % 4; k-- > 0;) {
		const std::string key = "Q" + std::to_string(r() % 20);
		if (r() % 4 == 0) {
			ops.push_back(erase(key));
		} else {
			ops.push_back(put(key, "v" + std::to_string(r() % 1000) + std::string(r() % 60, 'x')));
		}
	}
	return tx(std::move(ops));
}

std::atomic<std::uint64_t> applies_started{0};
std::atomic<bool> applying{false};
// The pool's executor, its build work noting whether an apply ran beside it.
struct overlap_executor final : strata::executor {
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
	std::unique_ptr<group> open_for(strata::work_kind k) override {
		if (k != strata::work_kind::flush) { return inner.open_for(k); }
		auto g = std::make_unique<counted>();
		g->inner = inner.open_for(k);
		g->e = this;
		return g;
	}
	std::uint64_t now() override { return inner.now(); }
	bool sleep_until(std::uint64_t t, const task::cancel_token& stop) override { return inner.sleep_until(t, stop); }
};

void threaded(std::uint64_t seed) {
	WorkPool::Options wo;
	wo.threads = 3;
	WorkPool pool(wo);
	strata::work_pool_executor wx(pool, 1);
	overlap_executor ex(wx);
	fl::filesystem sfs, fs;
	fl::io sio(sfs), io(fs);
	strata::reader_registry reg{8};
	auto so = base_options(seed), o = base_options(seed);
	o.background = &ex;
	o.readers = &reg;
	auto serial = prospect::index::create(sio, so, uuid);
	auto ix = prospect::index::create(io, o, uuid);
	CHECK(peek::inverting(ix));
	auto rd = ix.reader();
	std::mutex mu;
	std::set<std::pair<std::string, std::string>> written;  // (key, value), before its apply
	std::atomic<bool> stop{false};
	std::atomic<std::uint64_t> views{0}, twice{0}, foreign{0};
	std::thread reader([&] {
		while (!stop.load()) {
			try {
				const auto v = rd.acquire();
				for (const auto& [key, n] : copies(*v)) {
					if (n > 1) { ++twice; }
					const auto got = v->get(key);
					std::lock_guard l(mu);
					if (!got || !written.count({key, *got})) { ++foreign; }
				}
				++views;
			} catch (const strata::index_closed&) {
				return;
			}
		}
	});
	const auto yield = [] { std::this_thread::yield(); };
	const auto none = [] { CHECK(false); };
	std::mt19937_64 rs(seed), chance(seed + 3);
	std::optional<std::uint64_t> seal;
	std::map<std::string, std::string> at_seal;
	int left = 0, bad = 0;
	std::size_t sealed = 0;
	for (int i = 0; i < 300; ++i) {
		const prospect::transaction t = random_entry(rs);
		{
			std::lock_guard l(mu);
			for (const auto& op : t.ops) {
				if (!op.doc.key.empty()) { written.emplace(op.doc.key, op.doc.stored); }
			}
		}
		const strata::verdict a = apply(serial, t, none);
		++applies_started;
		applying = true;
		const strata::verdict b = apply(ix, t, yield);
		applying = false;
		CHECK(a.result == b.result && a.docids == b.docids && a.versions == b.versions);
		if (seal && left-- == 0) {
			while (gaccess::settle_seal(ix, *seal) == rotation::wait) { yield(); }
			gaccess::commit_sealed(ix, *seal);
			ix.wait_deletes();
			if (!same_at_seal(at_seal, fs) && !bad++) { std::fprintf(stderr, "FAIL: threaded seed %llu: the sealed commit completed at entry %d differs\n", (unsigned long long)seed, i); }
			seal.reset();
		} else if (!seal && chance() % 15 == 0) {
			serial.commit();
			at_seal = files_of(sfs);
			seal = gaccess::seal(ix);
			left = int(chance() % 6);
			++sealed;
		} else if (!seal && i % 50 == 49) {
			drain(ix, yield);
			ix.commit();
			ix.wait_deletes();
			serial.commit();
			// The reader's views may keep older segment files: the serial commit's files, no other manifest.
			if (!same_at_seal(files_of(sfs), fs) && !bad++) { std::fprintf(stderr, "FAIL: threaded seed %llu: commit at entry %d differs\n", (unsigned long long)seed, i); }
		}
	}
	if (seal) {
		while (gaccess::settle_seal(ix, *seal) == rotation::wait) { yield(); }
		gaccess::commit_sealed(ix, *seal);
	}
	drain(ix, yield);
	ix.commit();
	stop = true;
	reader.join();
	CHECK(serial.digest() == ix.digest());
	ix.close();
	serial.close();
	failures += bad;
	std::printf("threaded seed %llu: %zu sealed commits, %llu worker builds, %llu beside an apply, %llu views searched\n", (unsigned long long)seed, sealed,
		(unsigned long long)ex.builds.load(), (unsigned long long)ex.overlapped.load(), (unsigned long long)views.load());
	if (twice || foreign) { std::fprintf(stderr, "FAIL: threaded seed %llu: %llu keys seen twice, %llu values never written or missing\n", (unsigned long long)seed, (unsigned long long)twice.load(), (unsigned long long)foreign.load()); }
	CHECK(twice == 0 && foreign == 0);
	CHECK(sealed > 0);
}

// Rule 7 by value (D2's case): B1 frozen and unbuilt, a seal, then B2 replacing B1's keys frozen
// and held by a worker, so B1's copies carry deletes tagged after the seal. The complete installs
// B1 and publishes the seal's cut: each key once, with B1's value. After B2's install, the next
// commit shows each key once with B2's value.
void supersede_frozen() {
	held_executor ex;
	fl::filesystem fs;
	fl::io io(fs);
	strata::reader_registry reg{4};
	auto o = base_options(41);
	o.background = &ex;
	o.readers = &reg;
	auto ix = prospect::index::create(io, o, uuid);
	auto rd = ix.reader();
	const auto none = [] { CHECK(false); };
	const auto freeze = [&](std::size_t want, const char* value, int from) {
		for (int k = from; peek::frozen(ix) < want && k < from + 64; ++k) { CHECK(apply(ix, tx({put("K" + std::to_string(k % 4), value)}), none).result == strata::verdict::accepted); }
		CHECK(peek::frozen(ix) == want);
	};
	freeze(1, "one", 0);  // B1: K0-K3
	const std::uint64_t e = gaccess::seal(ix);
	CHECK(peek::frozen(ix) == 2 || peek::frozen(ix) == 1);
	const std::size_t b1 = peek::frozen(ix);  // B1 and what the seal froze
	freeze(b1 + 1, "two", 0);  // B2: K0-K3 again, their B1 copies deleted at B2's freeze (rule 1)
	CHECK(peek::hold(ix, b1));  // a worker holds B2's build
	while (gaccess::settle_seal(ix, e) == rotation::wait) { CHECK(false); }
	gaccess::commit_sealed(ix, e);
	CHECK(peek::frozen(ix) == 1);  // B2, unbuilt
	{
		const auto v = rd.acquire();
		const auto n = copies(*v);
		for (int k = 0; k < 4; ++k) {
			const std::string key = "K" + std::to_string(k);
			const auto it = n.find(key);
			const int c = it == n.end() ? 0 : it->second;
			if (c != 1) { std::fprintf(stderr, "FAIL: supersede_frozen: the sealed commit's view holds %d copies of %s\n", c, key.c_str()); }
			CHECK(c == 1);
			CHECK(v->get(key) == std::optional<std::string>("one"));
		}
	}
	peek::finish(ix, 0);
	drain(ix, none);
	ix.commit();
	ex.run_all();
	{
		const auto v = rd.acquire();
		const auto n = copies(*v);
		for (int k = 0; k < 4; ++k) {
			const std::string key = "K" + std::to_string(k);
			CHECK(n.count(key) && n.at(key) == 1);
			CHECK(v->get(key) == std::optional<std::string>("two"));
		}
	}
	ix.close();
}

}  // namespace

int main() {
	supersede_frozen();
	for (std::uint64_t seed = 0; seed < 3; ++seed) { threaded(seed); }
	std::printf("prospect_parallel_ingest: %s\n", failures ? "FAILED" : "ok");
	return failures ? 1 : 0;
}
