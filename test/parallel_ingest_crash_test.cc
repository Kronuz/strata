// docs/design/parallel-ingest.md, A3: power cuts on parallel ingest's path, with parallel_ingest_test's
// harness (held builds, the group's two checkpoint items). Each reopen reads, by value, one durable
// state of the serial run, never a mix:
// - post_seal_unsynced (the seal table's `unsynced`): a buffer frozen after a seal is built and
//   installed before the seal completes; the next commit names it, then a cut loses every
//   unsynced byte and name.
// - crash_after_sealed_edit (D1): post_seal_writes' sequence cut at each mutation of the seal's
//   complete and the next commit.
// - build_enospc_crash (D6): seal_enospc's sequence cut at each mutation of the failed build's
//   removal, its retry, the sealed commit and the next commit; a commit after the reopen meets no
//   file left under a reused id.
// - crash_past_seal (D206): the seal's builds left to the workers while entries apply past the
//   seal, cut at each mutation from the builds through the sealed commit and the next commit.
// - crash_install_seal (D209): an image install lands while a seal is pending, its builds queued
//   (item 2 waiting) or built and not installed (item 2 queued): the seal goes void and commits
//   nothing; cut at each mutation from the install through the next commit, the reopen reads the
//   state before the seal, the image, or the image and the next commit's document.
// - install_orphan_seal (D209, no cut): a seal whose item 2 never runs (a damaged replica refused
//   it) ends at the repair's install, and merges that finish later publish (rule 6's gate opens);
//   the control's item 2 committed its seal first.
#define main parallel_ingest_main
#include "parallel_ingest_test.cc"
#undef main

#include <set>
#include <string>

// Reads and metadata, by value.
static std::string state_of(kv_index& ix, const std::vector<std::string>& keys) {
	std::string s;
	for (const auto& k : keys) {
		const auto v = ix.get(k);
		s += k + "=" + (v ? *v : "-") + ";";
	}
	for (const auto& [k, v] : ix.metadata()) { s += "@" + k + "=" + v + ";"; }
	return s;
}

static kv_index::options reopen_options() {
	kv_index::options r;
	r.keyed = true;
	return r;
}

// After the cut: the reopen reads one of `durable` (its index returned, -1 for none); a commit
// on it then reopens to the same reads plus its own document.
static int reopen_check(side& s, std::uint64_t seed, fl::crash_policy policy, const std::vector<std::string>& keys, const std::vector<std::string>& durable,
	const char* name, std::uint64_t at) {
	s.fs.crash(seed, policy);
	s.fs.clear_faults();
	int which = -1;
	try {
		auto ix = kv_index::open(s.io, reopen_options());
		const std::string got = state_of(ix, keys);
		for (std::size_t i = 0; i < durable.size(); ++i) {
			if (got == durable[i]) { which = int(i); }
		}
		if (which < 0) {
			std::fprintf(stderr, "FAIL: %s: cut at %llu, seed %llu: the reopen reads no durable state: %s\n", name, (unsigned long long)at, (unsigned long long)seed, got.c_str());
			++failures;
			return -1;
		}
		// A new segment takes an id no file left by the cut holds (create_exclusive).
		CHECK(ix.apply(tx({add("Z9", "after")}), {}).result == verdict::accepted);
		ix.commit();
		ix.close();
		auto again = kv_index::open(s.io, reopen_options());
		std::vector<std::string> plus = keys;
		plus.push_back("Z9");
		const std::size_t meta = std::min(got.find('@'), got.size());  // the keys, then the metadata
		const std::string now = state_of(again, plus);
		if (now != got.substr(0, meta) + "Z9=after;" + got.substr(meta)) {
			std::fprintf(stderr, "FAIL: %s: cut at %llu, seed %llu: the commit after the reopen reads %s\n", name, (unsigned long long)at, (unsigned long long)seed, now.c_str());
			++failures;
		}
		again.close();
	} catch (const std::exception& x) {
		std::fprintf(stderr, "FAIL: %s: cut at %llu, seed %llu: %s\n", name, (unsigned long long)at, (unsigned long long)seed, x.what());
		++failures;
		return -1;
	}
	return which;
}

// Every unsynced byte and name lost.
static constexpr fl::crash_policy lose_unsynced{fl::epoch_pick::none, fl::name_pick::durable, fl::size_pick::durable, fl::sector_pick::old};

static void post_seal_unsynced() {
	for (std::uint64_t seed = 1; seed <= 4; ++seed) {
		kv_index::options o;
		o.keyed = true;
		o.identity_seed = 90 + seed;
		o.buffered_docs_cap = 4;
		side par(true, o);
		std::vector<std::string> keys;
		std::string want;
		const auto put = [&](const std::string& k) {
			(void)par.apply(tx({add(k, "body " + k)}));
			keys.push_back(k);
		};
		put("A1");
		put("A2");
		(void)par.commit();
		put("B1");
		put("B2");
		const std::uint64_t e = gaccess::seal(par.ix);  // B's buffer frozen at the seal
		for (int i = 0; i < 16 && peek::frozen(par.ix) < 2; ++i) { put("C" + std::to_string(i)); }  // a post-seal freeze
		CHECK(peek::frozen(par.ix) == 2);
		par.ex.run_all();  // workers build both
		for (int n = 0; n < 8 && peek::frozen(par.ix); ++n) { (void)gaccess::rotate(par.ix); }  // both install before item 2
		CHECK(peek::frozen(par.ix) == 0);
		par.complete(e);  // the sealed commit at B
		(void)par.commit();  // the next commit names C's segment
		for (const auto& k : keys) { want += k + "=body " + k + ";"; }
		par.ix.close();
		CHECK(reopen_check(par, seed, lose_unsynced, keys, {want}, "post_seal_unsynced", 0) == 0);
	}
}

// post_seal_writes' sequence up to the seal's complete. `serial`, when given, records the
// serial run's durable states: before the seal, at it, and after the next commit.
static std::uint64_t sealed_prefix(side& par, side* serial, std::vector<std::string>* states, const std::vector<std::string>& keys) {
	const auto both = [&](const transaction& t) {
		const auto v = par.apply(t);
		if (serial) { CHECK(serial->apply(t).result == v.result); }
	};
	both(tx({add("A1", "a"), add("A2", "b"), set_meta("m1", "x"), set_meta("m2", "y")}));
	(void)par.commit();
	if (serial) {
		(void)serial->commit();
		states->push_back(state_of(serial->ix, keys));
	}
	both(tx({add("B1", "c"), add("B2", "d")}));
	if (serial) {
		peek::owe_rollover(serial->ix);
		(void)serial->commit();
		states->push_back(state_of(serial->ix, keys));
	}
	peek::owe_rollover(par.ix);
	const std::uint64_t e = gaccess::seal(par.ix);
	operation drop;
	drop.type = operation::delete_meta;
	drop.meta_key = "m2";
	transaction t = tx({erase("A1"), erase("B1"), set_meta("m1", "z"), drop});
	t.fields.push_back({"f1"});
	both(t);
	for (int i = 0; i < 8 && peek::frozen(par.ix) < 2; ++i) { both(tx({add("C" + std::to_string(i), "e")})); }
	CHECK(peek::frozen(par.ix) == 2);
	return e;
}

static kv_index::options sealed_options(std::uint64_t seed) {
	kv_index::options o;
	o.keyed = true;
	o.identity_seed = seed;
	o.buffered_docs_cap = 4;
	return o;
}

static std::vector<std::string> sealed_keys() {
	std::vector<std::string> keys{"A1", "A2", "B1", "B2"};
	for (int i = 0; i < 8; ++i) { keys.push_back("C" + std::to_string(i)); }
	return keys;
}

static void crash_after_sealed_edit() {
	const auto keys = sealed_keys();
	std::vector<std::string> states;
	std::uint64_t total = 0;
	{
		side serial(false, sealed_options(77)), par(true, sealed_options(77));
		const std::uint64_t e = sealed_prefix(par, &serial, &states, keys);
		const std::uint64_t base = par.fs.mutations();
		par.complete(e);
		(void)par.commit();
		par.ix.close();
		total = par.fs.mutations() - base;
		(void)serial.commit();
		states.push_back(state_of(serial.ix, keys));
		auto ix = kv_index::open(par.io, reopen_options());
		CHECK(state_of(ix, keys) == states.back());
	}
	std::size_t seen[3] = {0, 0, 0};
	for (std::uint64_t at = 0; at <= total; ++at) {
		for (std::uint64_t k = 0; k < 2; ++k) {
			side par(true, sealed_options(77));
			const std::uint64_t e = sealed_prefix(par, nullptr, nullptr, keys);
			par.fs.power_off_after(at);
			try {
				par.complete(e);
				(void)par.commit();
			} catch (const std::exception&) {
			}
			try {
				par.ix.close();
			} catch (const std::exception&) {
			}
			const std::uint64_t seed = at * 2 + k;
			const int w = reopen_check(par, seed, k ? lose_unsynced : fl::crash_policy{}, keys, states, "crash_after_sealed_edit", at);
			if (w >= 0) { ++seen[w]; }
		}
	}
	std::printf("crash_after_sealed_edit: %llu cut points, reopened before the seal %zu, at it %zu, after the next commit %zu\n", (unsigned long long)total + 1, seen[0], seen[1], seen[2]);
	CHECK(seen[1] > 0 && seen[2] > 0);
}

// seal_enospc's sequence: B1 sealed and frozen, C frozen behind it, B1's first build write fails.
static std::uint64_t enospc_prefix(side& par, side* serial, std::vector<std::string>* states, const std::vector<std::string>& keys) {
	if (serial) { states->push_back(state_of(serial->ix, keys)); }
	const auto both = [&](const transaction& t) {
		const auto v = par.apply(t);
		if (serial) { CHECK(serial->apply(t).result == v.result); }
	};
	both(tx({add("A1", "a"), add("A2", "b")}));
	if (serial) {
		(void)serial->commit();
		states->push_back(state_of(serial->ix, keys));
	}
	const std::uint64_t e = gaccess::seal(par.ix);
	for (int i = 0; i < 8 && peek::frozen(par.ix) < 2; ++i) { both(tx({add("C" + std::to_string(i), "c")})); }
	CHECK(peek::frozen(par.ix) == 2);
	return e;
}

// From the failing build through the retry, the sealed commit and the next commit.
static void enospc_rest(side& par, std::uint64_t e) {
	const auto ids = peek::ids(par.ix, 0);
	par.fs.add_fault({fl::op::write, 1, ENOSPC});
	if (gaccess::settle_seal(par.ix, e) != rotation::stall) { return; }
	try {
		par.io.create_exclusive(index_detail::segment_name(ids.front())).reset();  // a name the failed attempt left
	} catch (const std::exception&) {
	}
	par.complete(e);
	(void)par.commit();
}

static void build_enospc_crash() {
	std::vector<std::string> keys{"A1", "A2"};
	for (int i = 0; i < 8; ++i) { keys.push_back("C" + std::to_string(i)); }
	std::vector<std::string> states;
	std::uint64_t total = 0;
	{
		side serial(false, sealed_options(55)), par(true, sealed_options(55));
		const std::uint64_t e = enospc_prefix(par, &serial, &states, keys);
		const std::uint64_t base = par.fs.mutations();
		enospc_rest(par, e);
		par.ix.close();
		total = par.fs.mutations() - base;
		(void)serial.commit();
		states.push_back(state_of(serial.ix, keys));
		auto ix = kv_index::open(par.io, reopen_options());
		CHECK(state_of(ix, keys) == states.back());
	}
	std::size_t seen[3] = {0, 0, 0};
	for (std::uint64_t at = 0; at <= total; ++at) {
		for (std::uint64_t k = 0; k < 2; ++k) {
			side par(true, sealed_options(55));
			const std::uint64_t e = enospc_prefix(par, nullptr, nullptr, keys);
			par.fs.power_off_after(at);
			try {
				enospc_rest(par, e);
			} catch (const std::exception&) {
			}
			try {
				par.ix.close();
			} catch (const std::exception&) {
			}
			const std::uint64_t seed = 1000 + at * 2 + k;
			const int w = reopen_check(par, seed, k ? lose_unsynced : fl::crash_policy{}, keys, states, "build_enospc_crash", at);
			if (w >= 0) { ++seen[w]; }
		}
	}
	std::printf("build_enospc_crash: %llu cut points, reopened empty %zu, at the seal %zu, after the next commit %zu\n", (unsigned long long)total + 1, seen[0], seen[1], seen[2]);
	CHECK(seen[1] > 0 && seen[2] > 0);
}

// Item 2's lifecycle (D206): the seal's builds wait queued for the workers while entries apply past
// the seal (item 2 is not queued yet); the workers build, the installs and more applies follow,
// then item 2 (settle_seal, which finds them installed) and the sealed commit, then the next commit. Cut at each mutation from the
// first build write on: the reopen reads the state before the seal, at it, or after the next commit.
static void past_seal_rest(side& par, side* serial, std::uint64_t e) {
	const auto builds = gaccess::seal_builds(par.ix, e);
	if (serial) { CHECK(!builds.empty() && !gaccess::ended(builds)); }  // queued: the workers' to run
	par.ex.run_all();
	if (serial) { CHECK(gaccess::ended(builds)); }  // the workers build the seal's buffer and the later one
	for (int i = 0; i < 2; ++i) {
		const transaction t = tx({add("D" + std::to_string(i), "g")});
		const auto v = par.apply(t);  // installs both in freeze order, then applies
		if (serial) { CHECK(serial->apply(t).result == v.result); }
	}
	const rotation settled = gaccess::settle_seal(par.ix, e);
	if (serial) { CHECK(settled == rotation::ready); }
	gaccess::commit_sealed(par.ix, e);
	par.ex.run_all();
	(void)par.commit();
}

static void crash_past_seal() {
	auto keys = sealed_keys();
	keys.push_back("D0");
	keys.push_back("D1");
	std::vector<std::string> states;
	std::uint64_t total = 0;
	{
		side serial(false, sealed_options(78)), par(true, sealed_options(78));
		const std::uint64_t e = sealed_prefix(par, &serial, &states, keys);
		const std::uint64_t base = par.fs.mutations();
		past_seal_rest(par, &serial, e);
		par.ix.close();
		total = par.fs.mutations() - base;
		(void)serial.commit();
		states.push_back(state_of(serial.ix, keys));
		auto ix = kv_index::open(par.io, reopen_options());
		CHECK(state_of(ix, keys) == states.back());
	}
	std::size_t seen[3] = {0, 0, 0};
	for (std::uint64_t at = 0; at <= total; ++at) {
		for (std::uint64_t k = 0; k < 2; ++k) {
			side par(true, sealed_options(78));
			const std::uint64_t e = sealed_prefix(par, nullptr, nullptr, keys);
			par.fs.power_off_after(at);
			try {
				past_seal_rest(par, nullptr, e);
			} catch (const std::exception&) {
			}
			try {
				par.ix.close();
			} catch (const std::exception&) {
			}
			const int w = reopen_check(par, at * 2 + k, k ? lose_unsynced : fl::crash_policy{}, keys, states, "crash_past_seal", at);
			if (w >= 0) { ++seen[w]; }
		}
	}
	std::printf("crash_past_seal: %llu cut points, reopened before the seal %zu, at it %zu, after the next commit %zu\n", (unsigned long long)total + 1, seen[0], seen[1], seen[2]);
	CHECK(seen[1] > 0 && seen[2] > 0);
}

// The source of crash_install_seal's image: a committed, pinned generation.
static std::uint64_t image_source(fl::io& sio) {
	auto s = kv_index::create(sio, sealed_options(5), uuid_of("pi-image"));
	s.apply(tx({add("S1", "image"), add("A2", "image"), set_meta("m1", "image")}), {});
	s.commit();
	const std::uint64_t g = s.checkpoint();
	s.close();
	return g;
}

// From the pending seal: its builds run (`built`) or stay queued; the install ends the seal and
// drops the buffers; item 2 finds no seal and commits nothing; then one document and the next commit.
static void install_seal_rest(side& par, std::uint64_t e, bool built, fl::io& sio, std::uint64_t g, std::vector<std::string>* states, const std::vector<std::string>& keys) {
	const auto builds = gaccess::seal_builds(par.ix, e);
	if (states) { CHECK(!builds.empty() && !gaccess::ended(builds)); }
	if (built) { par.ex.run_all(); }
	if (states) { CHECK(gaccess::ended(builds) == built); }
	par.ix.install(sio, g);
	if (states) {
		CHECK(gaccess::ended(builds));  // drop_builds failed the queued ones: a waiting item 2 wakes
		CHECK(gaccess::seal_void(par.ix, e));
		states->push_back(state_of(par.ix, keys));
	}
	CHECK(gaccess::seal_void(par.ix, e) && gaccess::seals_pending(par.ix) == 0);  // item 2: nothing to commit
	par.ex.run_all();  // the dropped builds run nothing
	CHECK(par.apply(tx({add("E1", "after")})).result == verdict::accepted);
	(void)par.commit();
	if (states) { states->push_back(state_of(par.ix, keys)); }
}

static void crash_install_seal() {
	auto keys = sealed_keys();
	keys.push_back("S1");
	keys.push_back("E1");
	fl::filesystem sfs;
	fl::io sio{sfs};
	const std::uint64_t g = image_source(sio);
	for (const bool built : {false, true}) {
		const char* name = built ? "crash_install_seal built" : "crash_install_seal waiting";
		std::vector<std::string> states;
		std::uint64_t total = 0;
		{
			side serial(false, sealed_options(78)), par(true, sealed_options(78));
			const std::uint64_t e = sealed_prefix(par, &serial, &states, keys);
			states.resize(1);  // par's durable state before the seal: the prefix's first commit
			const std::uint64_t base = par.fs.mutations();
			install_seal_rest(par, e, built, sio, g, &states, keys);
			par.ix.close();
			total = par.fs.mutations() - base;
			CHECK(states.size() == 3 && states[1].find("S1=image;") != std::string::npos && states[1].find("A1=-;") != std::string::npos);
			auto ix = kv_index::open(par.io, reopen_options());
			CHECK(state_of(ix, keys) == states.back());
		}
		std::size_t seen[3] = {0, 0, 0};
		for (std::uint64_t at = 0; at <= total; ++at) {
			for (std::uint64_t k = 0; k < 2; ++k) {
				side par(true, sealed_options(78));
				const std::uint64_t e = sealed_prefix(par, nullptr, nullptr, keys);
				par.fs.power_off_after(at);
				try {
					install_seal_rest(par, e, built, sio, g, nullptr, keys);
				} catch (const std::exception&) {
				}
				try {
					par.ix.close();
				} catch (const std::exception&) {
				}
				const int w = reopen_check(par, at * 2 + k, k ? lose_unsynced : fl::crash_policy{}, keys, states, name, at);
				if (w >= 0) { ++seen[w]; }
			}
		}
		std::printf("%s: %llu cut points, reopened before the seal %zu, at the image %zu, after the next commit %zu\n", name, (unsigned long long)total + 1, seen[0], seen[1], seen[2]);
		CHECK(seen[0] > 0 && seen[1] > 0 && seen[2] > 0);
	}
}

// A seal pending at the install, its item 2 run first (`item2_ran`) or never: no seal is pending
// after the install, merges that finish meanwhile publish at the next checkpoints, and a merge
// started after them is live after three commits. Counts merges still pending.
static std::size_t orphan_seal_run(bool item2_ran) {
	fl::filesystem sfs;
	fl::io sio{sfs};
	const std::uint64_t g = image_source(sio);
	const auto keys = sealed_keys();
	auto o = sealed_options(78);
	o.policy.max_runs = 0;
	o.policy.segments_per_tier = 2;
	o.policy.max_merge_at_once = 2;
	side par(true, o);
	const std::uint64_t e = sealed_prefix(par, nullptr, nullptr, keys);
	if (item2_ran) {
		par.ex.run_all();
		CHECK(gaccess::settle_seal(par.ix, e) == rotation::ready);
		gaccess::commit_sealed(par.ix, e);
	}
	par.ix.install(sio, g);  // the repair's activation
	const char* run = item2_ran ? "install_orphan_seal control" : "install_orphan_seal";
	std::printf("%s: seals pending after the install %zu\n", run, gaccess::seals_pending(par.ix));
	CHECK(gaccess::seals_pending(par.ix) == 0);
	for (int round = 0; round < 6; ++round) {  // checkpoints, both items, with merges between
		for (int i = 0; i < 6; ++i) { CHECK(par.apply(tx({add("K" + std::to_string(round * 10 + i), "v")})).result == verdict::accepted); }
		const std::uint64_t e2 = gaccess::seal(par.ix);
		par.ex.run_all();
		CHECK(gaccess::settle_seal(par.ix, e2) == rotation::ready);
		gaccess::commit_sealed(par.ix, e2);
		par.ix.maybe_merge();
		par.ex.run_all();
	}
	const std::uint64_t e3 = gaccess::seal(par.ix);  // its finish publishes what finished meanwhile
	par.ex.run_all();
	CHECK(gaccess::settle_seal(par.ix, e3) == rotation::ready);
	gaccess::commit_sealed(par.ix, e3);
	const std::size_t pending = par.ix.merges_pending();
	peek::start_merge(par.ix);
	const std::uint64_t id = peek::merge_id(par.ix);
	par.ex.run_all();  // the merge finishes on the executor
	for (int i = 0; i < 3; ++i) {
		CHECK(par.apply(tx({add("Z" + std::to_string(i), "z")})).result == verdict::accepted);
		(void)par.commit();
	}
	const bool live = id && peek::live_segment(par.ix, id);
	std::printf("%s: seals pending %zu, merges pending after the last checkpoint %zu, a later merge (id %llu) live after 3 commits %d\n", run, gaccess::seals_pending(par.ix), pending,
		(unsigned long long)id, int(live));
	CHECK(gaccess::seals_pending(par.ix) == 0 && live);
	par.ix.close();
	return pending;
}

static void install_orphan_seal() {
	const std::size_t control = orphan_seal_run(true);
	const std::size_t orphan = orphan_seal_run(false);
	CHECK(orphan <= control);
}

// `parallel_ingest_crash_test [post-seal|sealed-edit|enospc|past-seal|install-seal|install-orphan]`: one case, or all.
int main(int argc, char** argv) {
	const std::string which = argc > 1 ? argv[1] : "";
	if (which.empty() || which == "post-seal") { post_seal_unsynced(); }
	if (which.empty() || which == "sealed-edit") { crash_after_sealed_edit(); }
	if (which.empty() || which == "enospc") { build_enospc_crash(); }
	if (which.empty() || which == "past-seal") { crash_past_seal(); }
	if (which.empty() || which == "install-seal") { crash_install_seal(); }
	if (which.empty() || which == "install-orphan") { install_orphan_seal(); }
	if (failures) { std::fprintf(stderr, "FAIL: parallel_ingest_crash: %d checks failed\n", failures); }
	return failures ? 1 : 0;
}
