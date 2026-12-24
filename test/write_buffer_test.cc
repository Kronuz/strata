// The write buffer's step 1, items 2 and 3 (docs/design/write-buffer.md D2, D3, D4, D6, D8, D10;
// WB-2, WB-9, WB-16, WB-19): lanes and records, the version map without removal, the position
// index, tombstones and prev, rejections, pending deletes carried through installs, freeze, the
// flush's install clearing superseded copies, and checkout and check-in under the write lease.
#include "kv_test.hh"
#include "strata/core/owner.hh"
#include "strata/core/work_pool_executor.hh"
#include "strata/core/write_buffer.hh"
#include "whole_records.hh"

#include <atomic>
#include <bit>
#include <chrono>
#include <set>
#include <string_view>
#include <thread>
#include <utility>

namespace strata {
struct index_test_access {
	static void freeze(kv_index& ix) {
		const lease_scope l{ix.lease_};
		ix.freeze();
	}
	// The oldest frozen buffer flushed and installed alone, as a flush on the pool would be.
	static void flush_oldest(kv_index& ix) {
		const lease_scope l{ix.lease_};
		ix.await_build(*ix.frozen_.front());
		ix.install_built();
	}
	static std::size_t frozen(const kv_index& ix) { return ix.frozen_.size(); }
	// A merge of every segment that leaves the buffer's pending deletes pending, as a background
	// merge scheduled before them finds them at its install.
	static void merge_leaving_pending(kv_index& ix) {
		const lease_scope l{ix.lease_};
		ix.run_merges([&](std::vector<merge_policy::candidate> c) { return ix.opts_.policy.find_forced_merges(std::move(c), 1); }, true, true);
	}
	static std::size_t records(const kv_index& ix) { return ix.wb_ ? ix.wb_->order.size() : 0; }
	static std::size_t pending(const kv_index& ix) { return ix.wb_ ? ix.wb_->pending.size() : 0; }
	static std::size_t key_entries(const kv_index& ix) { return ix.wb_ ? ix.wb_->keys.size() : 0; }
	static std::uint64_t lane_bytes(const kv_index& ix) { return ix.wb_ ? ix.wb_->lane.bytes() : 0; }
	static std::uint64_t buffered_bytes(const kv_index& ix) { return ix.buffered_bytes(); }
	static std::uint64_t segment_dead(const kv_index& ix, std::size_t i) { return ix.segs_[i]->dead; }
	static std::size_t segment_count(const kv_index& ix) { return ix.segs_.size(); }
	struct rec {
		bool tomb;
		std::uint64_t docid, version;
		std::uint32_t position;
		wbuf::ref_t prev;
		std::string value;
	};
	// The active buffer's records for a key, newest first, by following prev from its slot.
	static std::vector<rec> chain(const kv_index& ix, std::string_view key) {
		std::vector<rec> out;
		if (!ix.wb_) { return out; }
		const auto& b = *ix.wb_;
		for (wbuf::ref_t r = ix.find_key_in(b, key); r != wbuf::no_ref;) {
			const auto& x = b.lane.at(r);
			out.push_back({x.tombstone(), x.docid, x.version, x.position, x.prev, std::string(x.stored())});
			r = x.prev;
		}
		return out;
	}
	static const write_lease& lease(const kv_index& ix) { return ix.lease_; }
	static bool merges_done(const kv_index& ix) {
		for (const auto& j : ix.pending_) {
			if (!j->done.load()) { return false; }
		}
		return !ix.pending_.empty();
	}
	// Waits up to 60 s for the pool's merges, by time: a loaded runner outlasts any spin count.
	static bool wait_merges_done(const kv_index& ix) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
		while (!merges_done(ix)) {
			if (std::chrono::steady_clock::now() >= deadline) { return false; }
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return true;
	}
};
}  // namespace strata

namespace {

kv_index::options opts() {
	kv_index::options o;
	o.keyed = true;
	return o;
}
operation keyless(const std::string& body) {
	operation o;
	o.type = operation::add;
	o.doc = doc("", body);
	return o;
}
operation erase_docid(std::uint64_t d) {
	operation o;
	o.type = operation::delete_docid;
	o.docid = d;
	return o;
}
operation replace_docid(std::uint64_t d, const std::string& key, const std::string& body) {
	operation o;
	o.type = operation::replace_docid;
	o.docid = d;
	o.doc = doc(key, body);
	return o;
}
bool ok(const verdict& v) { return v.result == verdict::accepted; }
template <class F>
std::uint64_t breaks(F&& f) {
	detail::abort_on_owner_break().store(false);
	const std::uint64_t before = detail::off_owner_changes().load();
	f();
	const std::uint64_t n = detail::off_owner_changes().load() - before;
	detail::abort_on_owner_break().store(true);
	return n;
}
// Every live document's stored value by key, through the index's own reads.
std::map<std::string, std::string> scanned(const kv_index& ix) {
	std::map<std::string, std::string> out;
	ix.scan("", [&](std::string_view k, std::string_view v, std::uint64_t) { out.emplace(std::string(k), std::string(v)); });
	return out;
}

// D4: slots store a reference with release, nothing is removed, and a restore in reverse order
// returns the table to its state before the stores.
void version_map_basics() {
	wbuf::version_map m;
	std::vector<std::uint32_t> vals;
	const auto eq = [&](std::uint32_t want) { return [&, want](wbuf::ref_t r) { return r == want; }; };
	m.reserve(1);
	for (std::uint32_t i = 0; i < 1000; ++i) {
		m.reserve(1);
		const auto p = m.locate(i * 7919u, eq(i));
		CHECK(wbuf::version_map::ref_of(p) == wbuf::no_ref);
		m.store(p, i * 7919u, i);
	}
	CHECK(m.size() == 1000);
	for (std::uint32_t i = 0; i < 1000; ++i) { CHECK(m.find(i * 7919u, eq(i)) == i); }
	// A transaction's stores, then their restore in reverse: the map is as before.
	m.reserve(4);
	std::vector<wbuf::version_map::place> undo;
	for (std::uint32_t i : {5u, 2000u, 2001u, 7u}) {
		const auto p = m.locate(i * 7919u, eq(i));
		undo.push_back(p);
		m.store(p, i * 7919u, i);
	}
	CHECK(m.size() == 1002);
	for (auto it = undo.rbegin(); it != undo.rend(); ++it) { m.restore(*it); }
	CHECK(m.size() == 1000 && m.find(2000u * 7919u, eq(2000)) == wbuf::no_ref && m.find(5u * 7919u, eq(5)) == 5);
	for (std::uint32_t i = 0; i < 1000; ++i) { CHECK(m.find(i * 7919u, eq(i)) == i); }
	std::printf("version map: ok\n");
}

// D3, WB-19: references stay valid across every chunk and directory block; a pin refuses appends
// and owns exactly the records' bytes.
void lane_refs() {
	struct rec {
		std::uint64_t a, b;
		std::array<char, 104> pad;
	};
	{
		// CR6: the first chunk holds a few records, so an index with one buffered document pays
		// at most 1 KiB of lane.
		wbuf::lane<rec> one;
		const std::uint64_t empty = one.bytes();
		one.append(rec{});
		CHECK(one.bytes() - empty <= 1024);
	}
	wbuf::lane<rec> l;
	std::vector<wbuf::ref_t> refs;
	const std::size_t n = 300000;  // about 35 MiB: past the 8 inline entries and two blocks
	for (std::size_t i = 0; i < n; ++i) { refs.push_back(l.append(rec{i, ~i, {}})); }
	bool all = true;
	for (std::size_t i = 0; i < n; ++i) { all = all && l.at(refs[i]).a == i && l.at(refs[i]).b == ~i; }
	CHECK(all);
	CHECK(wbuf::ref_chunk(refs.back()) >= 24);
	{
		auto pin = l.pin();
		CHECK(l.pinned() && pin.owns(&l.at(refs[0])) && pin.owns(&l.at(refs[n / 2])) && pin.owns(&l.at(refs.back())));
		const rec outside{};
		CHECK(!pin.owns(&outside));
		CHECK(throws([&] { l.append(rec{}); }));
	}
	CHECK(!l.pinned());
	wbuf::stable_array<std::uint32_t> a;
	for (std::uint32_t i = 0; i < 5000; ++i) { a.push_back(i); }
	const std::uint32_t* p = &a[100];
	for (std::uint32_t i = 5000; i < 20000; ++i) { a.push_back(i); }
	a.rewind(7000);
	CHECK(a.size() == 7000 && a[6999] == 6999 && p == &a[100] && *p == 100);
	std::printf("lane: %zu chunks' worth of records, refs stable\n", wbuf::ref_chunk(refs.back()) + 1);
}

// D3, D4, D6: every version is a record; the slot names the newest; a delete appends a
// tombstone the slot then names; prev links each record to the one its slot named before.
void tombstones_and_prev() {
	fl::filesystem fs;
	fl::io io(fs);
	auto ix = kv_index::create(io, opts(), uuid_of("tomb"));
	CHECK(ok(ix.apply(tx({replace("ka", "v1")}), {})));
	CHECK(ok(ix.apply(tx({replace("ka", "v2")}), {})));
	CHECK(ok(ix.apply(tx({erase("ka")}), {})));
	const auto c = index_test_access::chain(ix, "ka");
	CHECK(c.size() == 3 && c[0].tomb && !c[1].tomb && !c[2].tomb);
	CHECK(c.size() == 3 && c[1].value == "v2" && c[2].value == "v1" && c[1].version == 2 && c[2].version == 1 && c[0].docid == c[2].docid);
	CHECK(c.size() == 3 && c[0].position == 3 && c[1].position == 2 && c[2].position == 1 && c[2].prev == wbuf::no_ref);
	CHECK(index_test_access::key_entries(ix) == 1);  // the slot stays, naming the tombstone
	CHECK(!ix.get("ka") && !ix.find_key("ka") && scanned(ix).empty() && ix.buffered_count() == 2);
	CHECK(ok(ix.apply(tx({add("ka", "v3")}), {})));  // a re-add: a new document at version 1
	CHECK(ix.find_key("ka")->second == 1 && *ix.get("ka") == "v3");
	ix.refresh();
	CHECK(*ix.get("ka") == "v3" && contents(ix).size() == 1);
	(void)ix.check();
	std::printf("tombstones and prev: ok\n");
}

// D4: a rejected transaction restores the slots it changed and rewinds the position index; its
// records are never flushed.
void rejection_restores() {
	fl::filesystem fs;
	fl::io io(fs);
	auto ix = kv_index::create(io, opts(), uuid_of("reject"));
	CHECK(ok(ix.apply(tx({replace("ka", "v1")}), {})));
	const std::size_t records = index_test_access::records(ix), keys = index_test_access::key_entries(ix);
	const auto v = ix.apply(tx({replace("ka", "v2"), add("kb", "b"), erase("ka"), add("kb", "again")}), {});
	CHECK(v.result == verdict::version_conflict && v.op == 3);
	CHECK(index_test_access::records(ix) == records && index_test_access::key_entries(ix) == keys);
	CHECK(*ix.get("ka") == "v1" && !ix.get("kb") && ix.find_key("ka")->second == 1);
	CHECK(scanned(ix) == (std::map<std::string, std::string>{{"ka", "v1"}}));
	ix.refresh();
	CHECK(contents(ix).size() == 1 && contents(ix).begin()->second.second == "v1");
	// The docid map is built before the transaction changes anything (D3, D4): built during it,
	// it would take a slot for a record the rejection leaves unreferenced.
	CHECK(ok(ix.apply(tx({replace("kc", "c")}), {})));
	const std::uint64_t next = ix.find_key("kc")->first + 1;
	CHECK(ix.apply(tx({add("kq", "q"), erase_docid(9999), add("kc", "dup")}), {}).result == verdict::version_conflict);
	CHECK(!ix.has_docid(next) && !ix.get("kq"));
	(void)ix.check();
	std::printf("rejection restores: ok\n");
}

// CR1: a rejection cuts the lane back to the transaction's start, so its records and their
// document copies are freed at once, with or without an accepted record in the buffer.
void rejection_frees() {
	struct counted {
		int* live;
		explicit counted(int* l) : live(l) { ++*live; }
		~counted() { --*live; }
	};
	int live = 0;
	{
		wbuf::lane<counted> l;
		for (int i = 0; i < 10; ++i) { l.append(&live); }
		const auto m = l.tell();
		const std::uint64_t bytes = l.bytes();
		for (int i = 0; i < 1000; ++i) { l.append(&live); }  // past the first chunk
		l.truncate(m);
		CHECK(live == 10 && l.bytes() == bytes);
		const wbuf::ref_t r = l.append(&live);
		CHECK(live == 11 && l.at(r).live == &live);
	}
	CHECK(live == 0);
	const std::string big(64 * 1024, 'z');
	for (const bool in_segment : {false, true}) {
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, opts(), uuid_of("frees"));
		CHECK(ok(ix.apply(tx({replace("kexisting", "x")}), {})));
		if (in_segment) { ix.refresh(); }  // the buffer then holds no accepted record
		const auto reject = [&](int i) { return ix.apply(tx({replace("k" + std::to_string(i % 10), big), add("kexisting", "again")}), {}).result; };
		CHECK(reject(0) == verdict::version_conflict);
		const std::uint64_t lane = index_test_access::lane_bytes(ix);
		const std::size_t records = index_test_access::records(ix);
		const std::uint64_t buffered = index_test_access::buffered_bytes(ix);
		bool same = true;
		for (int i = 1; i < 2000; ++i) { same = reject(i) == verdict::version_conflict && same; }
		CHECK(same && index_test_access::lane_bytes(ix) == lane && index_test_access::records(ix) == records && index_test_access::buffered_bytes(ix) == buffered);
		CHECK(index_test_access::lane_bytes(ix) < 8192);
		ix.refresh();
		CHECK(contents(ix).size() == 1 && *ix.get("kexisting") == "x");
		(void)ix.check();
	}
	std::printf("rejection frees: ok\n");
}

// D6, D8: a replace or delete of a segment's copy is pending until the freeze, shadowed meanwhile;
// the freeze applies it to the segment's bits.
void pending_until_freeze() {
	fl::filesystem fs;
	fl::io io(fs);
	auto ix = kv_index::create(io, opts(), uuid_of("pending"));
	CHECK(ok(ix.apply(tx({replace("ka", "v1"), replace("kb", "b"), keyless("loose")}), {})));
	const std::uint64_t loose = 3;
	ix.refresh();
	CHECK(ok(ix.apply(tx({replace("ka", "v2"), erase("kb"), erase_docid(loose)}), {})));
	CHECK(index_test_access::pending(ix) == 3 && index_test_access::segment_dead(ix, 0) == 0);
	CHECK(*ix.get("ka") == "v2" && !ix.get("kb") && !ix.has_docid(loose) && ix.find_key("ka")->second == 2);
	CHECK(scanned(ix) == (std::map<std::string, std::string>{{"ka", "v2"}}));
	CHECK(ix.apply(tx({erase_docid(loose)}), {}).docids == std::vector<std::uint64_t>{0});  // already gone
	(void)ix.check();  // the digest applies them: one live copy per key and docid
	ix.refresh();
	CHECK(index_test_access::segment_dead(ix, 0) == 3 && contents(ix).size() == 1);
	(void)ix.check();
	std::printf("pending until freeze: ok\n");
}

// WB-2: a merge's install carries the pending deletes naming its sources to its output.
void merge_carries_pending() {
	fl::filesystem fs;
	fl::io io(fs);
	auto ix = kv_index::create(io, opts(), uuid_of("merge"));
	CHECK(ok(ix.apply(tx({replace("ka", "a"), replace("kb", "b")}), {})));
	ix.refresh();
	CHECK(ok(ix.apply(tx({replace("kc", "c")}), {})));
	ix.refresh();
	CHECK(ok(ix.apply(tx({erase("ka"), replace("kc", "c2")}), {})));  // pending on both segments
	CHECK(index_test_access::pending(ix) == 2);
	index_test_access::merge_leaving_pending(ix);
	CHECK(index_test_access::segment_count(ix) == 1 && index_test_access::pending(ix) == 2);
	CHECK(!ix.get("ka") && *ix.get("kc") == "c2");
	(void)ix.check();
	ix.refresh();
	CHECK(!ix.get("ka") && *ix.get("kc") == "c2" && contents(ix).size() == 2);
	(void)ix.check();
	std::printf("merge carries pending: ok\n");
}

// CR5: merge, force_merge and force_merge_deletes count the buffer's pending deletes as deletes:
// the merged segment drops the documents the buffer deleted.
void forced_merges_drop_pending() {
	for (int how = 0; how < 3; ++how) {
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, opts(), uuid_of("forced"));
		for (int s = 0; s < 2; ++s) {
			std::vector<operation> ops;
			for (int i = 0; i < 50; ++i) { ops.push_back(replace("k" + std::to_string(s * 100 + i), std::string(200, 'x'))); }
			CHECK(ok(ix.apply(tx(ops), {})));
			ix.refresh();
		}
		std::vector<operation> del;
		for (int s = 0; s < 2; ++s) {
			for (int i = 0; i < 45; ++i) { del.push_back(erase("k" + std::to_string(s * 100 + i))); }
		}
		CHECK(ok(ix.apply(tx(del), {})));
		CHECK(index_test_access::pending(ix) == 90);
		if (how == 0) {
			ix.force_merge(1);
		} else if (how == 1) {
			ix.force_merge_deletes();
		} else {
			std::vector<std::uint64_t> ids;
			for (const auto& s : ix.segments()) { ids.push_back(s.id); }
			ix.merge(ids);
		}
		std::uint64_t docs = 0, dead = 0;
		for (const auto& s : ix.segments()) {
			docs += s.seg()->core().doc_count();
			dead += s.dead;
		}
		CHECK(index_test_access::segment_count(ix) == 1 && docs == 10 && dead == 0 && index_test_access::pending(ix) == 0);
		CHECK(!ix.get("k0") && *ix.get("k45") == std::string(200, 'x') && contents(ix).size() == 10);
		(void)ix.check();
	}
	std::printf("forced merges drop pending: ok\n");
}

// WB-16: a frozen buffer keeps no live bits; a newer record or tombstone shadows its copies. A
// delete of a frozen copy waits in the active buffer's pending list, names the new segment at the
// install and applies at that buffer's freeze (parallel-ingest rule 1).
void flush_install_clears() {
	fl::filesystem fs;
	fl::io io(fs);
	auto ix = kv_index::create(io, opts(), uuid_of("install"));
	CHECK(ok(ix.apply(tx({replace("ka", "a1"), replace("kb", "b"), replace("kx", "x")}), {})));
	index_test_access::freeze(ix);
	CHECK(index_test_access::frozen(ix) == 1 && index_test_access::records(ix) == 0);
	CHECK(*ix.get("ka") == "a1" && ix.find_key("kb")->second == 1);  // read through the frozen buffer
	CHECK(ok(ix.apply(tx({replace("ka", "a2"), erase("kx")}), {})));
	CHECK(index_test_access::pending(ix) == 2);  // ka's and kx's frozen copies
	CHECK(*ix.get("ka") == "a2" && !ix.get("kx") && ix.find_key("ka")->second == 2);
	CHECK(scanned(ix) == (std::map<std::string, std::string>{{"ka", "a2"}, {"kb", "b"}}));
	(void)ix.check();
	index_test_access::flush_oldest(ix);
	CHECK(index_test_access::frozen(ix) == 0 && index_test_access::pending(ix) == 2 && index_test_access::segment_dead(ix, 0) == 0);
	CHECK(*ix.get("ka") == "a2" && !ix.get("kx"));
	(void)ix.check();
	ix.refresh();
	CHECK(index_test_access::segment_dead(ix, 0) == 2);
	CHECK(*ix.get("ka") == "a2" && !ix.get("kx") && contents(ix).size() == 2);
	CHECK(scanned(ix) == (std::map<std::string, std::string>{{"ka", "a2"}, {"kb", "b"}}));
	(void)ix.check();
	std::printf("flush install clears: ok\n");
}

// WB-16, D6: keyless documents in a frozen buffer, deleted or replaced by docid, are shadowed
// through the active buffer's docid map; their deletes apply at the active buffer's freeze.
void keyless_docid_shadowing() {
	fl::filesystem fs;
	fl::io io(fs);
	auto ix = kv_index::create(io, opts(), uuid_of("keyless"));
	const auto v = ix.apply(tx({keyless("one"), keyless("two"), replace("ka", "a")}), {});
	CHECK(ok(v) && v.docids.size() == 3);
	const std::uint64_t d1 = v.docids[0], d2 = v.docids[1], da = v.docids[2];
	index_test_access::freeze(ix);
	CHECK(ix.has_docid(d1) && ix.has_docid(d2));
	CHECK(ok(ix.apply(tx({erase_docid(d1), replace_docid(d2, "", "two-b")}), {})));
	CHECK(!ix.has_docid(d1) && ix.has_docid(d2));
	CHECK(ix.apply(tx({erase_docid(d1)}), {}).docids == std::vector<std::uint64_t>{0});
	// The keyed document by docid: replace it under a new key; its old key dies with it.
	CHECK(ok(ix.apply(tx({replace_docid(da, "kz", "z")}), {})));
	CHECK(!ix.get("ka") && *ix.get("kz") == "z");
	(void)ix.check();
	index_test_access::flush_oldest(ix);
	CHECK(index_test_access::pending(ix) == 3 && index_test_access::segment_dead(ix, 0) == 0);
	CHECK(!ix.has_docid(d1) && ix.has_docid(d2) && !ix.get("ka"));
	(void)ix.check();
	ix.refresh();
	CHECK(index_test_access::segment_dead(ix, 0) == 3);
	const auto c = contents(ix);
	CHECK(c.size() == 2 && !c.count(d1) && c.count(d2) && c.at(d2).second == "two-b" && c.at(da).second == "z");
	(void)ix.check();
	std::printf("keyless docid shadowing: ok\n");
}

// D8: writes after a freeze land in a new buffer; a scan merges the frozen and active buffers
// newest first, a tombstone hiding the frozen copy; a failed flush keeps its frozen buffer.
void freeze_and_scan() {
	fl::filesystem fs;
	fl::io io(fs);
	auto ix = kv_index::create(io, opts(), uuid_of("scan"));
	for (int i = 0; i < 6000; ++i) { CHECK(ok(ix.apply(tx({replace("k" + std::to_string(10000 + i), "f")}), {}))); }
	index_test_access::freeze(ix);
	CHECK(ok(ix.apply(tx({erase("k10003"), replace("k10004", "a"), replace("k99999", "new")}), {})));
	const auto got = scanned(ix);
	CHECK(got.size() == 6000 && !got.count("k10003") && got.at("k10004") == "a" && got.at("k99999") == "new");
	std::size_t calls = 0;
	ix.scan("k10002", 3, [&](std::string_view k, std::string_view v, std::uint64_t ver) {
		CHECK((calls == 0 && k == "k10002" && v == "f") || (calls == 1 && k == "k10004" && v == "a" && ver == 2) || (calls == 2 && k == "k10005"));
		++calls;
	});
	CHECK(calls == 3);
	ix.refresh();
	CHECK(scanned(ix) == got && index_test_access::frozen(ix) == 0);
	(void)ix.check();
	std::printf("freeze and scan: ok\n");
}

// D2: checkout never waits; check-in runs the chores owed (finished merges, retired views) under
// the lease when it is free, and leaves them to the holder when a writer holds it.
void checkout_and_check_in() {
	WorkPool::Options po;
	po.threads = 2;
	po.reserve = 0;
	po.name_format = "wbtest{:02}";
	WorkPool pool(po);
	work_pool_executor ex(pool);
	reader_registry reg(4);
	fl::filesystem fs;
	fl::io io(fs);
	auto o = opts();
	o.background = &ex;
	o.readers = &reg;
	o.policy.segments_per_tier = 2;
	o.policy.floor_bytes = 1;
	o.policy.max_runs = 0;  // ordered keys would make runs: the tiers alone, as these tests count
	auto ix = kv_index::create(io, o, uuid_of("checkin"));
	for (int s = 0; s < 4; ++s) {
		CHECK(ok(ix.apply(tx({replace("k" + std::to_string(s), "v")}), {})));
		ix.refresh();
	}
	const std::size_t before = index_test_access::segment_count(ix);
	ix.maybe_merge();
	// Wait for the merges to finish on the pool without publishing them.
	CHECK(index_test_access::wait_merges_done(ix));
	CHECK(index_test_access::segment_count(ix) == before);
	std::uint64_t n = breaks([&] {
		std::thread([&] {
			const auto c = ix.check_out();  // on another thread, while no writer runs
		}).join();
	});
	CHECK(n == 0 && index_test_access::segment_count(ix) < before);
	// A check-in while a writer holds the lease leaves the chores owed, with no break.
	n = breaks([&] {
		const lease_scope held{index_test_access::lease(ix)};
		std::thread([&] { auto c = ix.check_out(); }).join();
		CHECK(ix.chores_owed());
	});
	CHECK(n == 0);
	CHECK(ok(ix.apply(tx({replace("k9", "v")}), {})));  // the next writer call runs them
	CHECK(!ix.chores_owed());
	ix.commit();
	(void)ix.check();
	std::printf("checkout and check-in: %zu segments to %zu\n", before, index_test_access::segment_count(ix));
}

// CR2: a check-in whose chores fail (a merge that failed with EIO) fences the index instead of
// throwing from ~checkout; the next writer call reports the fence.
void checkin_fences() {
	WorkPool::Options po;
	po.threads = 2;
	po.reserve = 0;
	po.name_format = "wbfence{:02}";
	WorkPool pool(po);
	work_pool_executor ex(pool);
	fl::filesystem fs;
	fl::io io(fs);
	auto o = opts();
	o.background = &ex;
	o.policy.segments_per_tier = 2;
	o.policy.floor_bytes = 1;
	o.policy.max_runs = 0;  // ordered keys would make runs: the tiers alone, as these tests count
	auto ix = kv_index::create(io, o, uuid_of("fences"));
	for (int s = 0; s < 4; ++s) {
		CHECK(ok(ix.apply(tx({replace("k" + std::to_string(s), "v")}), {})));
		ix.refresh();
	}
	fs.add_fault({fl::op::create, 1, EIO, false});  // the merge's first create
	ix.maybe_merge();
	CHECK(index_test_access::wait_merges_done(ix));
	{
		auto c = ix.check_out();
	}  // publishes the failed merge: fences, and survives
	bool fenced = false;
	try {
		ix.apply(tx({replace("ka", "v")}), {});
	} catch (const index_fenced&) {
		fenced = true;
	}
	CHECK(fenced);
	std::printf("check-in fences: ok\n");
}

// CR4: a check-in that meets a writer's lease leaves its chores owed; the writer re-reads the
// flag after its handoff, so none stays owed with the lease free, whatever the call (here apply,
// refresh and the short wait_merges) and however the check-in's timing falls against the handoff.
void owed_chores_run() {
	fl::filesystem fs;
	fl::io io(fs);
	auto ix = kv_index::create(io, opts(), uuid_of("owed"));
	const int trials = 40000;
	const auto span = [](int t) { return t % 4 < 2 ? 3000u : 200u; };  // short calls, short delays
	std::atomic<int> round{0}, ready{0}, done{0};
	std::thread other([&] {
		for (int t = 1; t <= trials; ++t) {
			while (round.load(std::memory_order_acquire) < t) {}
			ready.fetch_add(1);
			while (ready.load() < 2 * t) {}
			for (volatile unsigned i = 0; i < (t * 2654435761u >> 7) % span(t); ++i) {}
			{ auto c = ix.check_out(); }
			done.fetch_add(1);
		}
	});
	int stuck = 0;
	for (int t = 1; t <= trials; ++t) {
		round.store(t, std::memory_order_release);
		ready.fetch_add(1);
		while (ready.load() < 2 * t) {}
		if (t % 4 == 0) {
			ix.refresh();
		} else if (t % 4 == 1) {
			ix.apply(tx({replace("k" + std::to_string(t % 5), "v")}), {});
		} else {
			ix.wait_merges();
		}
		while (done.load() < t) {}
		if (ix.chores_owed()) {
			++stuck;
			ix.apply(tx({replace("kz", "v")}), {});
		}
	}
	other.join();
	CHECK(stuck == 0);
	std::printf("owed chores run: %d of %d trials left them owed\n", stuck, trials);
}

// D2: a writer that finds a check-in's chores running waits for them instead of reporting a
// second holder; two writers at once are still reported (SR-D20).
void writer_waits_for_chores() {
	fl::filesystem fs;
	fl::io io(fs);
	auto ix = kv_index::create(io, opts(), uuid_of("waits"));
	std::atomic<bool> in{false}, go{false};
	const std::uint64_t n = breaks([&] {
		std::thread chores([&] {
			const chore_scope c{index_test_access::lease(ix)};
			CHECK(bool(c));
			in = true;
			while (!go) { std::this_thread::yield(); }
		});
		while (!in) { std::this_thread::yield(); }
		std::thread release([&] {
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			go = true;
		});
		CHECK(ok(ix.apply(tx({replace("ka", "v")}), {})));  // waits for the chore scope
		CHECK(go.load());
		chores.join();
		release.join();
	});
	CHECK(n == 0);
	if constexpr (detail::lease_checks) {
		// CR3: a lease-less read while another thread's check-in runs chores is reported.
		in = false;
		go = false;
		const std::uint64_t reads = breaks([&] {
			std::thread chores([&] {
				const chore_scope c{index_test_access::lease(ix)};
				in = true;
				while (!go) { std::this_thread::yield(); }
			});
			while (!in) { std::this_thread::yield(); }
			(void)ix.get("ka");
			(void)ix.find_key("ka");
			go = true;
			chores.join();
			(void)ix.get("ka");  // no chores running: nothing reported
		});
		CHECK(reads == 2);
		const std::uint64_t second = breaks([&] {
			const lease_scope held{index_test_access::lease(ix)};
			std::thread([&] { const lease_scope other{index_test_access::lease(ix)}; }).join();
		});
		CHECK(second == 1);
	}
	std::printf("writer waits for chores: ok\n");
}

// WB-9's order at one writer with a reader on another thread: a slot a reader loads names a
// complete record. The map is reserved first, so no growth frees a table under the reader.
void slot_after_record() {
	struct rec {
		std::uint64_t key, check;
	};
	wbuf::lane<rec> l;
	wbuf::version_map m;
	const std::uint32_t n = 200000;
	m.reserve(n);
	std::atomic<bool> done{false};
	std::atomic<std::uint64_t> torn{0}, seen{0};
	std::thread reader([&] {
		std::uint32_t k = 0;
		while (!done.load(std::memory_order_acquire)) {
			const wbuf::ref_t r = m.find(k * 2654435761u, [](wbuf::ref_t) { return true; });
			if (r != wbuf::no_ref) {
				const rec& x = l.at(r);
				if (x.check != ~x.key) { ++torn; }
				++seen;
			}
			k = (k + 1) % n;
		}
	});
	for (std::uint32_t k = 0; k < n; ++k) {
		const auto p = m.locate(k * 2654435761u, [&](wbuf::ref_t r) { return l.at(r).key == k; });
		const wbuf::ref_t r = l.append(rec{k, ~std::uint64_t(k)});
		m.store(p, k * 2654435761u, r);
	}
	done.store(true, std::memory_order_release);
	reader.join();
	CHECK(torn.load() == 0);
	std::printf("slot after record: %llu reads, %llu torn\n", (unsigned long long)seen.load(), (unsigned long long)torn.load());
}

// CR9: room_for counts the chunks a run of records may still open, so a transaction that cannot
// fit the lane is refused whole, never thrown mid-transaction.
void chunk_limit_room() {
	struct rec {
		std::uint64_t a, b;
		std::array<char, 104> pad;
	};
	constexpr std::size_t bytes = wbuf::lane<rec>::stride;
	for (const std::size_t limit : {1, 2, 3, 5, 12}) {
		wbuf::lane<rec> probe(limit);
		std::size_t cap = 0;
		while (!throws([&] { probe.append(rec{}); })) { ++cap; }
		CHECK(cap > 0 && probe.room_for(0, bytes));
		bool exact = true;
		for (std::size_t used = 0; used <= cap; used += 1 + used / 7) {
			wbuf::lane<rec> l(limit);
			for (std::size_t i = 0; i < used; ++i) { l.append(rec{}); }
			exact = exact && l.room_for(cap - used, bytes) && !l.room_for(cap - used + 1, bytes);
		}
		CHECK(exact);
	}
	std::printf("chunk limit room: ok\n");
}

// The lane's chunks grow by a 32nd of what it holds (next_chunk), so the open chunk charged whole
// is at most a 32nd of the lane past 128 KiB, and the directory still holds about 32 GiB.
void lane_growth() {
	bool bounded = true;
	for (std::uint64_t t = 0; t <= (std::uint64_t(64) << 20); t += 1000 + t / 64) {
		const std::size_t n = wbuf::next_chunk(t);
		bounded = bounded && n % wbuf::min_chunk == 0 && n >= (t ? 4 * wbuf::min_chunk : wbuf::min_chunk) && n <= wbuf::max_chunk && n <= std::max<std::uint64_t>(t ? 4 * wbuf::min_chunk : wbuf::min_chunk, t / 32);
	}
	CHECK(bounded && wbuf::next_chunk(0) == wbuf::min_chunk && wbuf::next_chunk(std::uint64_t(1) << 40) == wbuf::max_chunk);
	std::uint64_t capacity = 0;
	for (std::size_t i = 0; i < wbuf::max_chunks; ++i) { capacity += wbuf::next_chunk(capacity); }
	CHECK(capacity >= (std::uint64_t(31) << 30));
	// The lane takes exactly those chunks: its bytes are the chunks plus the directory's blocks.
	struct rec {
		std::uint64_t a, b;
		std::array<char, 104> pad;
	};
	wbuf::lane<rec> l;
	const std::uint64_t empty = l.bytes();
	std::uint64_t chunks = 0, directory = 0;
	std::size_t opened = 0;
	bool exact = true;
	for (std::size_t i = 0; i < 100000; ++i) {
		l.append(rec{});
		const std::size_t now = l.tell().chunks;
		if (now != opened) {
			// Chunk `opened` lands in the directory: blocks of 8 << k entries after 8 inline ones.
			if (opened >= 8) {
				const std::size_t j = opened - 8, k = std::size_t(std::bit_width(j / 8 + 1)) - 1;
				if (j == 8 * ((std::size_t(1) << k) - 1)) { directory += (std::size_t(8) << k) * (sizeof(void*) + 2 * sizeof(std::size_t)); }
			}
			chunks += wbuf::next_chunk(chunks);
			opened = now;
		}
		exact = exact && l.bytes() - empty == chunks + directory;
	}
	CHECK(exact && opened > 24);
	// The lane's unused bytes are at most its open chunk (a 32nd of its chunks, or 4 KiB) and less
	// than a record at each closed chunk's tail.
	const std::uint64_t records = 100000 * wbuf::lane<rec>::stride;
	CHECK(chunks - records <= std::max<std::uint64_t>(4 * wbuf::min_chunk, chunks / 32) + opened * wbuf::lane<rec>::stride);
	std::printf("lane growth: %zu chunks, %llu B for %llu B of records\n", opened, (unsigned long long)chunks, (unsigned long long)records);
}

// CR9: with a three-chunk lane, transactions of every size are accepted or invalid, none throws
// halfway; a buffer too full for one freezes first.
void chunk_limit_transactions() {
	fl::filesystem fs;
	fl::io io(fs);
	auto o = opts();
	o.lane_chunks_cap = 3;
	auto ix = kv_index::create(io, o, uuid_of("lane"));
	std::map<std::string, std::string> model;
	std::size_t accepted = 0, invalid = 0;
	int n = 0;
	for (int round = 0; round < 40; ++round) {
		for (const int size : {1, 4, 9, 15, 22, 30, 45, 90, 400}) {
			std::vector<operation> ops;
			std::map<std::string, std::string> add_to;
			for (int i = 0; i < size; ++i) {
				const std::string k = "k" + std::to_string(n++), v = "v" + k;
				ops.push_back(replace(k, v));
				add_to[k] = v;
			}
			const verdict v = ix.apply(tx(std::move(ops)), {});
			CHECK(ok(v) || v.result == verdict::invalid);
			if (ok(v)) {
				model.insert(add_to.begin(), add_to.end());
				++accepted;
			} else {
				++invalid;
			}
		}
	}
	CHECK(accepted > 100 && invalid > 0 && index_test_access::segment_count(ix) + index_test_access::frozen(ix) > 0);
	CHECK(scanned(ix) == model);
	(void)ix.check();
	std::printf("chunk limit transactions: %zu accepted, %zu invalid\n", accepted, invalid);
}

// A record keeps its key and stored bytes in itself: values of every size through a chunk's edge
// (a whole record past 1 KiB), empty values, keyless documents, rejected transactions that cut
// inline and whole records, reads before and after a flush, against a model.
void inline_records() {
	fl::filesystem fs;
	fl::io io(fs);
	auto ix = kv_index::create(io, opts(), uuid_of("inline"));
	std::map<std::string, std::string> model;
	const std::size_t sizes[] = {0, 1, 7, 100, 500, 900, 940, 960, 1000, 1100, 4000, 70000};
	int n = 0;
	for (int round = 0; round < 4; ++round) {
		for (const std::size_t size : sizes) {
			const std::string k = "key" + std::to_string(n % 17) + std::string(size % 5 * 40, 'k'), v(size, char('a' + n % 26));
			++n;
			CHECK(ok(ix.apply(tx({replace(k, v)}), {})));
			model[k] = v;
			CHECK(ix.get(k) == v);
			// A batch that fails after its first operations leaves no trace.
			CHECK(!ok(ix.apply(tx({replace(k, std::string(size + 1, 'z')), add("keep" + k, v), replace(k, "x", 12345)}), {})));
			CHECK(ix.get(k) == v && !ix.get("keep" + k));
		}
		CHECK(scanned(ix) == model);
		CHECK(ok(ix.apply(tx({erase("key3"), erase("key9")}), {})));
		model.erase("key3");
		model.erase("key9");
		CHECK(scanned(ix) == model);
		if (round % 2) {
			ix.refresh();  // the flush borrows the inline bytes
			CHECK(scanned(ix) == model);
		}
	}
	ix.refresh();
	for (const auto& [k, v] : model) { CHECK(ix.get(k) == v); }
	(void)ix.check();
	std::printf("inline records: ok\n");
}

// CR9 with records of every size: the room check counts each operation's bytes, so a transaction
// is accepted or invalid and none throws halfway.
void chunk_limit_sized_transactions() {
	fl::filesystem fs;
	fl::io io(fs);
	auto o = opts();
	o.lane_chunks_cap = 3;
	auto ix = kv_index::create(io, o, uuid_of("lanesz"));
	std::map<std::string, std::string> model;
	std::size_t accepted = 0, invalid = 0;
	int n = 0;
	for (int round = 0; round < 30; ++round) {
		for (const std::size_t size : {1, 3, 10, 40}) {
			for (const std::size_t bytes : {0, 100, 800, 1000, 5000}) {
				std::vector<operation> ops;
				std::map<std::string, std::string> add_to;
				for (std::size_t i = 0; i < size; ++i) {
					const std::string k = "k" + std::to_string(n++), v(bytes, 'v');
					ops.push_back(replace(k, v));
					add_to[k] = v;
				}
				const verdict v = ix.apply(tx(std::move(ops)), {});
				CHECK(ok(v) || v.result == verdict::invalid);
				if (ok(v)) {
					model.insert(add_to.begin(), add_to.end());
					++accepted;
				} else {
					++invalid;
				}
			}
		}
	}
	CHECK(accepted > 100 && index_test_access::segment_count(ix) + index_test_access::frozen(ix) > 0);
	CHECK(scanned(ix) == model);
	(void)ix.check();
	std::printf("chunk limit sized transactions: %zu accepted, %zu invalid\n", accepted, invalid);
}

// CR1: tombstones whose keys pass a chunk, as a fresh lane's first record and in a lane of two
// chunks, are held whole and never written past their chunk; the lane refuses a record past a
// chunk in every build, so a missed bound throws here even without a sanitizer.
void long_key_records() {
	for (const std::size_t klen : {500, 980, 990, 1000, 2000, 5000, 70000}) {
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, opts(), uuid_of("longkey"));
		const std::string k(klen, 'K'), k2 = k + "2";
		try {
			CHECK(ok(ix.apply(tx({replace(k, "v")}), {})));
			ix.refresh();
			CHECK(ok(ix.apply(tx({erase(k)}), {})));  // the fresh lane's first record
			CHECK(!ix.get(k));
			CHECK(ok(ix.apply(tx({replace(k2, "x"), erase(k + "3")}), {})));
			CHECK(ok(ix.apply(tx({replace(k, "w")}), {})));
			CHECK(ok(ix.apply(tx({erase(k)}), {})));
			CHECK(!ix.get(k) && ix.get(k2) == "x");
			ix.refresh();
			CHECK(!ix.get(k) && ix.get(k2) == "x");
			(void)ix.check();
		} catch (const std::exception& e) {
			std::fprintf(stderr, "long key %zu: %s\n", klen, e.what());
			CHECK(false);
		}
	}
	fl::filesystem fs;
	fl::io io(fs);
	auto o = opts();
	o.lane_chunks_cap = 2;
	auto ix = kv_index::create(io, o, uuid_of("longcap"));
	const std::string k(1500, 'K');
	std::vector<operation> put, del;
	for (char c : {'a', 'b', 'c'}) {
		put.push_back(replace(k + c, "v"));
		del.push_back(erase(k + c));
	}
	try {
		CHECK(ok(ix.apply(tx(std::move(put)), {})));
		ix.refresh();
		const verdict v = ix.apply(tx(std::move(del)), {});
		CHECK(ok(v));
		for (char c : {'a', 'b', 'c'}) { CHECK(!ix.get(k + c)); }
		ix.refresh();
		for (char c : {'a', 'b', 'c'}) { CHECK(!ix.get(k + c)); }
	} catch (const std::exception& e) {
		std::fprintf(stderr, "long key cap: %s\n", e.what());
		CHECK(false);
	}
	std::printf("long key records: ok\n");
}

}  // namespace

// Every test in order, or only the one named (the mutant check, test/wbuf_mutants.sh, runs one alone).
int main(int argc, char** argv) {
	static constexpr std::pair<std::string_view, void (*)()> tests[] = {
		{"version_map_basics", version_map_basics},
		{"lane_refs", lane_refs},
		{"tombstones_and_prev", tombstones_and_prev},
		{"rejection_restores", rejection_restores},
		{"rejection_frees", rejection_frees},
		{"pending_until_freeze", pending_until_freeze},
		{"merge_carries_pending", merge_carries_pending},
		{"forced_merges_drop_pending", forced_merges_drop_pending},
		{"flush_install_clears", flush_install_clears},
		{"keyless_docid_shadowing", keyless_docid_shadowing},
		{"freeze_and_scan", freeze_and_scan},
		{"checkout_and_check_in", checkout_and_check_in},
		{"checkin_fences", checkin_fences},
		{"owed_chores_run", owed_chores_run},
		{"writer_waits_for_chores", writer_waits_for_chores},
		{"slot_after_record", slot_after_record},
		{"chunk_limit_room", chunk_limit_room},
		{"lane_growth", lane_growth},
		{"chunk_limit_transactions", chunk_limit_transactions},
		{"inline_records", inline_records},
		{"chunk_limit_sized_transactions", chunk_limit_sized_transactions},
		{"long_key_records", long_key_records},
		{"whole_records_keep_their_bytes", whole_records::whole_records_keep_their_bytes},
	};
	int ran = 0;
	for (const auto& [name, run] : tests) {
		if (argc < 2 || name == argv[1]) { run(), ++ran; }
	}
	if (ran == 0) {
		std::fprintf(stderr, "write_buffer_test: no test named %s\n", argv[1]);
		return 2;
	}
	if (failures) {
		std::fprintf(stderr, "%d failures\n", failures);
		return 1;
	}
	std::printf("write_buffer_test: ok\n");
	return 0;
}
