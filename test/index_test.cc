// The index on faultfs: keys and versions, replace and delete, atomic transactions,
// explicit docids, replayed positions, commits surviving crashes, fencing, ENOSPC
// recovery, retention, and fail-closed opens.
#include "kv_test.hh"
#include "strata/core/turn_seal.hh"

#include "journal/turn_driver.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <random>
#include <set>
#include <thread>

using kv = std::pair<std::uint64_t, std::uint64_t>;

static const auto uuid = uuid_of("core-index-test");

// `n` random bytes (incompressible), kept for the process.
static std::string_view random_bytes(std::mt19937_64& r, std::size_t n) {
	std::string s(n, '\0');
	for (auto& c : s) { c = char(r()); }
	return kept(s);
}

// faultfs's io, but the n-th later open_existing of one name fails once with `error`.
class flaky_io final : public kronuz::journal::IO {
public:
	explicit flaky_io(fl::io& inner) : inner_(&inner) {}
	void arm(std::string name, int nth, int error, int times = 1) {
		name_ = std::move(name);
		left_ = nth;
		error_ = error;
		times_ = times;
	}
	bool fired() const { return left_ == 0; }
	void watch(std::string name) {  // count its opens, fail none
		name_ = std::move(name);
		left_ = 0;
		opens_ = 0;
	}
	std::size_t opens() const { return opens_; }
	std::unique_ptr<kronuz::journal::OwnerLock> acquire_owner(bool create) override { return inner_->acquire_owner(create); }
	std::unique_ptr<kronuz::journal::OwnerLock> acquire_directory_owner() override { return inner_->acquire_directory_owner(); }
	kronuz::journal::FilesystemClass directory_filesystem() const override { return inner_->directory_filesystem(); }
	kronuz::journal::DirectoryTrust directory_trust() const override { return inner_->directory_trust(); }
	std::unique_ptr<kronuz::journal::File> open_existing(std::string_view name) override {
		opens_ += name == name_;
		if (left_ && name == name_ && --left_ == 0) {
			if (--times_ > 0) { left_ = 1; }  // the next open of it fails too
			throw std::system_error(error_, std::generic_category(), "flaky open");
		}
		return inner_->open_existing(name);
	}
	std::unique_ptr<kronuz::journal::File> create_exclusive(std::string_view name) override { return inner_->create_exclusive(name); }
	std::unique_ptr<kronuz::journal::File> open_existing_read_only(std::string_view n) override { return inner_->open_existing_read_only(n); }
	void open_existing_read_only_into(std::string_view n, kronuz::journal::File& f) override { inner_->open_existing_read_only_into(n, f); }
	std::unique_ptr<kronuz::journal::File> open_reclaim_candidate_read_only(std::string_view n) override { return inner_->open_reclaim_candidate_read_only(n); }
	bool open_reclaim_candidate_read_only_into(std::string_view n, kronuz::journal::File& f) override { return inner_->open_reclaim_candidate_read_only_into(n, f); }
	void replace(std::string_view a, std::string_view b) override { inner_->replace(a, b); }
	void remove(std::string_view name) override { inner_->remove(name); }
	std::unique_ptr<kronuz::journal::DirectoryCursor> scan_directory() override { return inner_->scan_directory(); }
	void sync_directory() override { inner_->sync_directory(); }
	void flush_device() override { inner_->flush_device(); }

private:
	fl::io* inner_;
	std::string name_;
	int left_ = 0, error_ = 0, times_ = 1;
	std::size_t opens_ = 0;
};

// A torn tail on a log: a block of zeros past its last record, so the next open owes a rollover.
static void tear(fl::io& io, const std::string& name) {
	auto f = io.open_existing(name);
	f->write_at(f->size(), std::string(512, '\0'));
	f->sync();
}

// A torn tail left in the page cache: zeros past the log's last record, unsynced.
static void tear_unsynced(fl::io& io, const std::string& name) {
	auto f = io.open_existing(name);
	f->write_at(f->size(), std::string(512, '\0'));
}

// The states an open inherits (sync-at-first-commit): a writer died after an edit's write and
// before its sync (T4 case 9), the edit 9000 bytes so it crosses sector boundaries.
static void unsynced_tail(fl::filesystem& fs, fl::io& io, const kv_index::options& o) {
	{
		auto ix = kv_index::create(io, o, uuid);
		ix.apply(tx({add("Qk", "v")}), {});
		ix.commit();
	}
	const std::uint64_t g = *index_detail::log_holding(io);
	const std::string name = index_detail::manifest_name(g);
	const files::log_state head = index_detail::read_state(io);
	files::log_edit e;
	e.generation = head.generation + 1;
	e.metadata_set = {{"m", std::string(9000, 'm')}};
	auto f = io.open_existing(name);
	files::log_appender(*f, head.uuid, g, fs.view(name).size()).write(files::encode_edit(e));
}
// A rollover stopped between its rename and its directory sync (T4 case 10); its state holds "a".
static void unsynced_rename(fl::filesystem& fs, fl::io& io, const kv_index::options& o) {
	{
		auto ix = kv_index::create(io, o, uuid);
		ix.apply(tx({add("Qa", "alpha"), add("Qb", "beta")}), {});
		ix.commit();
	}
	tear(io, index_detail::manifest_name(*index_detail::log_holding(io)));  // the next commit rolls over
	auto ix = kv_index::open(io, o);
	ix.apply(tx({set_meta("a", "1")}), {});
	fs.add_fault({fl::op::replace, 1, EIO, true});
	CHECK(throws([&] { ix.commit(); }));  // fenced after the rename
	fs.clear_faults();
}
// Qa and Qb in two segments, then a writer that deleted Qb (its segment leaves with the commit)
// and died after the edit's write, before its sync: the edit is a twin index's durable one, written
// here unsynced. `o.identity_seed` makes both indexes write the same bytes.
static void dropped_segment(fl::filesystem& fs, fl::io& io, const kv_index::options& o) {
	auto build = [&](fl::io& d) {
		auto ix = kv_index::create(d, o, uuid);
		ix.apply(tx({add("Qa", "alpha")}), {});
		ix.commit();
		ix.apply(tx({add("Qb", "beta")}), {});
		ix.commit();
	};
	fl::filesystem twin_fs;
	fl::io twin(twin_fs);
	build(twin);
	const std::string name = index_detail::manifest_name(*index_detail::log_holding(twin));
	const std::string before(twin_fs.view(name));
	{
		auto ix = kv_index::open(twin, o);
		ix.apply(tx({erase("Qb")}), {});
		ix.commit();
	}
	CHECK(index_detail::manifest_name(*index_detail::log_holding(twin)) == name);
	const std::string after(twin_fs.view(name));
	build(io);
	CHECK(fs.view(name) == before && after.size() > before.size() && after.compare(0, before.size(), before) == 0);
	io.open_existing(name)->write_at(before.size(), after.substr(before.size()));
}
static bool fenced_by(const std::function<void()>& f) {
	try {
		f();
	} catch (const index_fenced&) {
		return true;
	} catch (...) {
	}
	return false;
}

// Runs posted work at once on the poster's thread: a merge the first commit schedules fails
// before the commit's own ordering point, as a fast-failing pool merge can.
class eager_executor final : public executor {
public:
	std::unique_ptr<group> open() override { return std::make_unique<eager_group>(); }
	std::uint64_t now() override { return 0; }
	bool sleep_until(std::uint64_t, const task::cancel_token& stop) override { return !stop.requested(); }

private:
	class eager_group final : public group {
	public:
		void post(work w) override { w(source_.token()); }
		void cancel() noexcept override { source_.request(); }
		void wait() override {}

	private:
		task::cancel_source source_;
	};
};
static std::vector<operation> incompressible(const std::string& prefix, int n) {
	std::vector<operation> ops;
	std::uint64_t x = 0x9E3779B97F4A7C15ull ^ std::hash<std::string>{}(prefix);
	for (int i = 0; i < n; ++i) {
		std::string body(1000, ' ');
		for (auto& c : body) {
			x ^= x << 13, x ^= x >> 7, x ^= x << 17;
			c = char('!' + x % 90);
		}
		ops.push_back(add(prefix + std::to_string(i), body));
	}
	return ops;
}

// A flush's held section through the index's IO (flush-within-budget): its bytes come back as
// string_spill holds them; one within the gather never creates a file; the memory charged stays
// near the gather; and a failed create or write (EIO, ENOSPC) throws and leaves no spill file.
static void flush_spill() {
	const auto spills = [](const fl::filesystem& fs) {
		std::size_t n = 0;
		for (const auto& name : fs.list()) { n += name.ends_with(".spill"); }
		return n;
	};
	constexpr std::size_t mib = 1 << 20;
	std::mt19937_64 r(11);
	std::string data(3 * mib + 12345, '\0');
	for (auto& c : data) { c = char(r()); }
	const std::size_t pieces[] = {1, 7, 4096, 65536, mib, mib + 3, 300000};  // below, at and past the gather
	const auto feed = [&](spill& s, std::size_t total) {
		for (std::size_t at = 0, i = 0; at < total; ++i) {
			const std::size_t n = std::min(pieces[i % std::size(pieces)], total - at);
			s.write(data.data() + at, n);
			at += n;
		}
	};
	for (const std::size_t total : {std::size_t(0), std::size_t(100), mib, data.size()}) {
		fl::filesystem fs;
		fl::io io(fs);
		std::string want, got;
		string_spill reference;
		feed(reference, total);
		string_output w(want);
		reference.copy_to(w);
		flush_charge charge;
		{
			index_detail::io_spill s(io, index_detail::spill_name(1), &charge);
			feed(s, total);
			CHECK(spills(fs) == (total > mib ? 1u : 0u));
			CHECK(charge.held() <= 2 * mib);
			string_output g(got);
			s.copy_to(g);
			CHECK(spills(fs) == 0 && charge.held() == 0);
		}
		CHECK(got == want && got == data.substr(0, total));
	}
	// The first and second writes (before and after their effect), the create, a full disk.
	for (int k = 0; k < 6; ++k) {
		fl::filesystem fs;
		fl::io io(fs);
		int want = EIO;
		if (k < 4) {
			fs.add_fault({fl::op::write, std::uint64_t(k / 2 + 1), EIO, k % 2 == 1});
		} else if (k == 4) {
			fs.add_fault({fl::op::create, 1, EIO});
		} else {
			fs.set_capacity(fs.used() + mib);
			want = ENOSPC;
		}
		int error = 0;
		flush_charge charge;
		try {
			index_detail::io_spill s(io, index_detail::spill_name(2), &charge);
			feed(s, data.size());
			std::string out;
			string_output o(out);
			s.copy_to(o);
		} catch (const std::system_error& e) {
			error = e.code().value();
		}
		CHECK(error == want);
		CHECK(spills(fs) == 0 && charge.held() == 0);
	}
}

// applied-term (docs/mechanisms/applied-term.md): the term recorded with the applied position.
using position = files::position;
using pair_t = std::pair<position, std::uint64_t>;
static pair_t head_of(const kv_index& ix) { return {ix.applied(), ix.applied_term()}; }

// The current log's last record, an edit.
static files::log_edit last_edit(fl::io& io) {
	const std::uint64_t g = *index_detail::log_holding(io);
	const std::string bytes = index_detail::read_all(*io.open_existing(index_detail::manifest_name(g)));
	const auto scan = kronuz::journal::framing::scan(bytes, files::log_stream(uuid, g));
	CHECK(scan.records.size() >= 2);
	return files::decode_edit(scan.records.back().bytes);
}
static bool carries_term(const files::log_edit& e) { return e.scalars >> files::log_scalar::applied_term & 1; }

// Rewrites the current log as one snapshot of its head in files::pre_term_version, as a binary
// before applied-term wrote it: no applied_term scalar.
static void to_pre_term(fl::io& io) {
	namespace ld = files::log_detail;
	const std::uint64_t g = *index_detail::log_holding(io);
	const files::log_state s = files::read_log(index_detail::read_all(*io.open_existing(index_detail::manifest_name(g))), g).state;
	CHECK(s.applied_term == 0);
	std::string snap = files::encode_snapshot(s);
	const std::size_t v = 1 + ld::leb_bytes(s.generation);
	CHECK(std::uint8_t(snap[v]) == 0x89);  // 0x8000'0009's low byte
	snap[v] = char(0x88);
	const std::size_t at = v + 5 + 16 + ld::leb_bytes(s.revision) + ld::leb_bytes(s.last_docid) + ld::leb_bytes(s.next_segment) + ld::leb_bytes(s.applied_index) +
		ld::leb_bytes(s.applied_count);
	CHECK(snap[at] == 0);
	snap.erase(at, 1);
	kronuz::journal::framing::Emitter emitter(files::log_stream(s.uuid, s.generation), 0);
	emitter.record(snap);
	const std::string name = index_detail::manifest_name(s.generation);
	auto f = s.generation == g ? io.open_existing(name) : io.create_exclusive(name);
	f->truncate(0);
	f->write_at(0, emitter.bytes());
	f->sync();
	if (s.generation != g) { io.remove(index_detail::manifest_name(g)); }
	io.sync_directory();
}

static void applied_term_cases(const kv_index::options& keyed) {
	kv_index::options o = keyed;
	o.auto_merge = false;
	// Commit and reopen; a term change writes one scalar, an unchanged term none; a skipped
	// replay keeps it; a lower term at a new position refuses with nothing changed.
	{
		fl::filesystem fs;
		fl::io io(fs);
		{
			auto ix = kv_index::create(io, o, uuid);
			CHECK(head_of(ix) == pair_t({}, 0));
			CHECK(ix.apply(tx({add("Qa", "a")}), {1, 1}, 2).result == verdict::accepted);
			CHECK(head_of(ix) == pair_t({1, 1}, 2));
			ix.commit();
			CHECK(ix.manifest().applied_term == 2 && ix.manifest().applied() == position({1, 1}));
			ix.apply(tx({add("Qb", "b")}), {2, 1}, 2);
			ix.commit();
			files::log_edit e = last_edit(io);
			CHECK(e.scalars >> files::log_scalar::applied_index & 1 && !carries_term(e));
			ix.apply(tx({add("Qc", "c")}), {3, 1}, 5);
			ix.commit();
			e = last_edit(io);
			CHECK(carries_term(e) && e.values[files::log_scalar::applied_term] == 5);
			CHECK(std::popcount(e.scalars & (1u << files::log_scalar::applied_index | 1u << files::log_scalar::applied_term)) == 2);
			// A1b: the empty transaction a checkpoint applies at a NoOp's position records that
			// entry's term with it.
			CHECK(ix.apply(kv_index::transaction{}, {4, 1}, 6).result == verdict::accepted);
			CHECK(head_of(ix) == pair_t({4, 1}, 6));
			ix.commit();
			e = last_edit(io);
			CHECK(carries_term(e) && e.values[files::log_scalar::applied_term] == 6 && e.values[files::log_scalar::applied_index] == 4);
			CHECK(ix.apply(tx({add("Qd", "d")}), {3, 1}, 5).result == verdict::skipped && head_of(ix) == pair_t({4, 1}, 6));
			CHECK(throws([&] { ix.apply(tx({add("Qd", "d")}), {5, 1}, 5); }));
			CHECK(throws([&] { ix.apply(tx({add("Qd", "d")}), {5, 1}); }));  // the two-argument apply is term 0
			CHECK(head_of(ix) == pair_t({4, 1}, 6) && !ix.find_key("Qd") && !ix.uncommitted());
			CHECK(ix.apply(tx({add("Qd", "d")}), {5, 1}, 6).result == verdict::accepted);  // the same term, a later entry
			ix.commit();
			CHECK(!carries_term(last_edit(io)));
			// One log entry has one term: a later position of index 5 with another term refuses.
			CHECK(throws([&] { ix.apply(tx({add("Qe", "e")}), {5, 2}, 7); }));
			CHECK(head_of(ix) == pair_t({5, 1}, 6) && !ix.find_key("Qe"));
			CHECK(ix.apply(tx({add("Qe", "e")}), {5, 2}, 6).result == verdict::accepted);
			ix.commit();
			ix.close();
		}
		auto ix = kv_index::open(io, o);
		CHECK(head_of(ix) == pair_t({5, 2}, 6) && ix.manifest().applied_term == 6);
	}
	// A standalone index writes 0.
	{
		fl::filesystem fs;
		fl::io io(fs);
		{
			auto ix = kv_index::create(io, o, uuid);
			ix.apply(tx({add("Qa", "a")}), {});
			ix.commit();
			ix.apply(tx({add("Qb", "b")}), {});
			ix.commit();
			CHECK(!carries_term(last_edit(io)));
			CHECK(throws([&] { ix.apply(tx({add("Qc", "c")}), {}, 3); }));  // a term with no position
			CHECK(!ix.find_key("Qc"));
		}
		CHECK(kv_index::open(io, o).applied_term() == 0);
	}
	// A logged index records term 0: a term refuses, with a position (a replay's form) or without.
	{
		namespace jr = kronuz::journal;
		fl::filesystem fs, hfs;
		fl::io io(fs);
		jr::TurnLogOptions g;
		g.segment_bytes = 256 << 10;
		g.block_bytes = 4096;
		jr::Identity id{};
		id[0] = 't';
		jr::Host table(std::make_shared<fl::io>(hfs), id, jr::HostOptions{1, g});
		strata::turn_sealer sealer(table, 0, id, g, 32 << 10);
		kv_index::options lo = keyed;
		lo.log = &sealer;
		lo.log_group = 7;
		lo.command_bytes = 32 << 10;
		auto ix = kv_index::create(io, lo, uuid);
		CHECK(ix.logged());
		CHECK(ix.apply(tx({add("Qa", "a")}), {}).result == verdict::accepted);
		const pair_t before = head_of(ix);
		CHECK(before.first != position{} && before.second == 0);
		CHECK(throws([&] { ix.apply(tx({add("Qb", "b")}), {}, 3); }));
		CHECK(throws([&] { ix.apply(tx({add("Qb", "b")}), {before.first.index + 1, 1}, 3); }));
		CHECK(head_of(ix) == before && !ix.find_key("Qb"));
	}
	// Crash recovery of the manifest log: a crash during a commit that moves the position and the
	// term opens either pair, never one's position with the other's term. Odd seeds tear the
	// log first, so the commit rolls over (its snapshot) instead of appending an edit.
	std::size_t reached[2][2] = {};  // [append, rollover][first, second]
	for (std::uint64_t seed = 0; seed < 240; ++seed) {
		fl::filesystem fs;
		fl::io io(fs);
		const pair_t first{{1, 1}, 1}, second{{2, 1}, 3};
		{
			auto ix = kv_index::create(io, o, uuid);
			ix.apply(tx({add("Qa", "a")}), first.first, first.second);
			ix.commit();
			if (seed % 2) {
				ix.close();
				tear(io, index_detail::manifest_name(*index_detail::log_holding(io)));
				ix = kv_index::open(io, o);
			}
			ix.apply(tx({replace("Qa", "a2"), add("Qb", "b")}), second.first, second.second);
			const fl::op steps[] = {fl::op::sync, fl::op::sync_directory, fl::op::replace, fl::op::create, fl::op::write};
			fs.add_fault({steps[(seed / 2) % 5], 1 + (seed / 10) % 3, EIO, true});
			try {
				ix.commit();
			} catch (const std::exception&) {
			}
		}
		fs.crash(seed);
		fs.clear_faults();
		auto ix = kv_index::open(io, o);
		const pair_t now = head_of(ix);
		CHECK(now == first || now == second);
		CHECK(ix.manifest().applied_term == now.second);
		CHECK((now == second) == (ix.find_key("Qb").has_value()));
		++reached[seed % 2][now == second];
	}
	for (const auto& path : reached) { CHECK(path[0] > 0 && path[1] > 0); }  // both pairs on both write paths
	// A merge keeps the term, and writes none.
	{
		fl::filesystem fs;
		fl::io io(fs);
		{
			auto ix = kv_index::create(io, o, uuid);
			for (std::uint64_t k = 1; k <= 3; ++k) {
				ix.apply(tx({add("Qm" + std::to_string(k), "m")}), {k, 1}, k < 3 ? 1 : 2);
				ix.commit();
			}
			CHECK(ix.segments().size() == 3);
			ix.force_merge(1);
			ix.commit();
			CHECK(ix.segments().size() == 1 && head_of(ix) == pair_t({3, 1}, 2) && ix.manifest().applied_term == 2);
			CHECK(!carries_term(last_edit(io)));
		}
		auto ix = kv_index::open(io, o);
		CHECK(head_of(ix) == pair_t({3, 1}, 2) && ix.segments().size() == 1);
	}
	// An install adopts the source generation's term with its position, lower or 0 included.
	for (const std::uint64_t source_term : {std::uint64_t(4), std::uint64_t(0)}) {
		fl::filesystem sfs;
		fl::io sio(sfs);
		auto source = kv_index::create(sio, o, uuid_of("applied-term-source"));
		source.apply(tx({add("Qs", "s")}), {9, 1}, source_term);
		const std::uint64_t cp = source.checkpoint();
		source.apply(tx({add("Qt", "t")}), {10, 1}, 8);  // after the checkpoint: not installed
		source.commit();
		fl::filesystem fs;
		fl::io io(fs);
		{
			auto target = kv_index::create(io, o, uuid);
			target.apply(tx({add("Qx", "x")}), {12, 1}, 7);
			target.commit();
			target.install(sio, cp);
			CHECK(head_of(target) == pair_t({9, 1}, source_term) && target.manifest().applied_term == source_term);
			CHECK(target.apply(tx({add("Qy", "y")}), {10, 1}, source_term).result == verdict::accepted);
			target.commit();
			target.close();
		}
		auto target = kv_index::open(io, o);
		CHECK(head_of(target) == pair_t({10, 1}, source_term));
	}
	// A log of the version before applied-term opens with term 0, and the first commit rolls it
	// over to this version rather than appending to it.
	{
		fl::filesystem fs;
		fl::io io(fs);
		{
			auto ix = kv_index::create(io, o, uuid);
			ix.apply(tx({add("Qa", "a")}), {3, 1});
			ix.commit();
			ix.apply(tx({add("Qb", "b")}), {3, 2});
			ix.commit();
		}
		to_pre_term(io);
		const std::uint64_t old = *index_detail::log_holding(io);
		{
			auto ix = kv_index::open(io, o);
			CHECK(head_of(ix) == pair_t({3, 2}, 0) && ix.find_key("Qb"));
			ix.apply(tx({add("Qc", "c")}), {4, 1}, 2);
			ix.commit();
			const std::uint64_t g = *index_detail::log_holding(io);
			CHECK(g > old);
			CHECK(files::read_log(index_detail::read_all(*io.open_existing(index_detail::manifest_name(g))), g).version == files::version);
		}
		auto ix = kv_index::open(io, o);
		CHECK(head_of(ix) == pair_t({4, 1}, 2) && ix.find_key("Qa") && ix.find_key("Qc"));
	}
	std::printf("  applied term: ok\n");
}

// The packed turn (rocksdb-parity D7): one admission bound per log. N groups write `ack=none` as
// fast as they can beside one `ack=sync` group, on one served log with slow barriers. Every record
// seals in the turn after its admission (seal_lag at most 1), the sync writer waits at most three
// turns a write, and one group alone packs several records into a turn. Without the per-log bound
// (one record a group a turn, or a bound per group) records wait turns past their admission.
static void packed_turn_cases() {
	namespace jr = kronuz::journal;
	constexpr std::uint64_t command = 32 << 10;
	jr::TurnLogOptions g;
	g.segment_bytes = 256 << 10;
	g.block_bytes = 4096;
	jr::Identity id{};
	id[0] = 'p';
	for (const int writers : {1, 8}) {
		fl::filesystem hfs;
		jr::Host table(std::make_shared<fl::io>(hfs), id, jr::HostOptions{1, g});
		strata::turn_sealer sealer(table, 0, id, g, command);
		std::vector<std::unique_ptr<fl::filesystem>> fss;
		std::vector<std::unique_ptr<fl::io>> ios;
		std::vector<kv_index> ixs;
		ixs.reserve(std::size_t(writers) + 1);
		for (int i = 0; i <= writers; ++i) {  // the last one is the sync writer's
			fss.push_back(std::make_unique<fl::filesystem>());
			ios.push_back(std::make_unique<fl::io>(*fss.back()));
			kv_index::options o;
			o.keyed = true;
			o.log = &sealer;
			o.log_group = std::uint64_t(i) + 1;
			o.command_bytes = command;
			o.auto_merge = false;
			ixs.push_back(kv_index::create(*ios.back(), o, uuid_of(("packed-" + std::to_string(i)).c_str())));
		}
		while (sealer.turn()) {}  // the joins' records
		hfs.sync_latency(std::chrono::milliseconds(8));
		sealer.served(true);
		std::thread loop([&] { sealer.serve(); });
		const std::uint64_t turn0 = sealer.turns_written(), seq0 = ixs[0].log_synced();
		std::atomic<bool> stop{false};
		std::vector<std::thread> ts;
		std::vector<std::uint64_t> puts(std::size_t(writers), 0);
		const std::string value(1000, 'v');
		for (int w = 0; w < writers; ++w) {
			ts.emplace_back([&, w] {
				for (std::uint64_t n = 0; !stop.load(std::memory_order_relaxed); ++n) {
					CHECK(ixs[std::size_t(w)].apply(tx({add("k" + std::to_string(n), value)}), {}).result == verdict::accepted);
					++puts[std::size_t(w)];
				}
			});
		}
		// The sync writer: each write durable within three turns of its apply, behind the bound's
		// queue (D7: in arrival order, then the next turn).
		std::uint64_t worst = 0;
		kv_index& sync_ix = ixs.back();
		for (int r = 0; r < 24; ++r) {
			const std::uint64_t before = sealer.turns_written();
			CHECK(sync_ix.apply(tx({add("s" + std::to_string(r), "x")}), {}).result == verdict::accepted);
			sync_ix.await_durable(sync_ix.applied());
			worst = std::max(worst, strata::turn_sealer::last_ack().turn - before);
		}
		stop = true;
		for (auto& t : ts) { t.join(); }
		const std::uint64_t turns = sealer.turns_written() - turn0, records = ixs[0].log_synced() - seq0;
		for (auto& ix : ixs) { ix.await_durable(ix.applied()); }
		ixs.clear();  // their leaves, while the loop serves
		sealer.stop();
		loop.join();
		std::printf("packed turn, %d writers: %llu turns, seal lag %llu, sync worst %llu turns, group 1 %llu records (%llu puts)\n", writers,
			(unsigned long long)turns, (unsigned long long)sealer.seal_lag(), (unsigned long long)worst, (unsigned long long)records, (unsigned long long)puts[0]);
		CHECK(sealer.seal_lag() <= 1);
		CHECK(worst <= 3);
		CHECK(sealer.admitted() == 0);  // every charge left with its seal
		if (writers == 1) { CHECK(turns > 0 && records >= 2 * turns); }  // several records a turn, not one
	}
}

int main(int argc, char** argv) {
	kv_index::options keyed;
	keyed.keyed = true;
	applied_term_cases(keyed);
	if (argc > 1 && std::string_view(argv[1]) == "applied-term") { return failures ? EXIT_FAILURE : EXIT_SUCCESS; }  // the mutants' run
	packed_turn_cases();
	if (argc > 1 && std::string_view(argv[1]) == "packed-turn") { return failures ? EXIT_FAILURE : EXIT_SUCCESS; }
	flush_spill();
	// The version map's table against std::map: inserts, finds, and removals (which shift
	// entries back) with hashes narrowed so many values share one.
	for (std::uint32_t narrow : {~std::uint32_t(0), std::uint32_t(7), std::uint32_t(0)}) {
		std::mt19937_64 r(narrow);
		strata::index_detail::hash_slots t;
		std::map<std::uint32_t, std::uint32_t> model;  // value -> its hash
		for (int step = 0; step < 20000; ++step) {
			const std::uint32_t v = std::uint32_t(r() % 3000);
			const std::uint32_t h = std::uint32_t((std::uint64_t(v) * 0x9E3779B97F4A7C15ull) >> 32) & narrow;
			auto same = [&](std::uint32_t x) { return x == v; };
			const bool there = model.count(v) != 0;
			CHECK((t.find(h, same) != nullptr) == there);
			if (r() % 3 == 0) {
				CHECK(t.erase(h, same) == there);
				model.erase(v);
			} else if (!there) {
				t.insert(h, v);
				model[v] = h;
			}
			CHECK(t.size() == model.size());
		}
		for (const auto& [v, h] : model) { CHECK(t.find(h, [&](std::uint32_t x) { return x == v; }) != nullptr); }
	}
	// A seeded index's reopen draws identities no segment of its log holds (I13): each open
	// commits a new segment, and every open reads the log back.
	{
		fl::filesystem fs;
		fl::io io(fs);
		kv_index::options o = keyed;
		o.identity_seed = 7;
		o.auto_merge = false;
		kv_index::create(io, o, uuid).close();
		for (int k = 0; k < 3; ++k) {
			auto ix = kv_index::open(io, o);
			ix.apply(tx({add("Qs" + std::to_string(k), "s")}), {});
			CHECK(!throws([&] { ix.commit(); }));
			ix.close();
		}
		CHECK(kv_index::open(io, o).segments().size() == 3);
	}
	// T4 case 10 (D6.6): a rollover stops between its rename and its directory sync (the rename
	// failing after its effect, or the directory sync failing); a reopen in the same boot, then a
	// commit that writes no file, then a power loss: the acknowledged commit survives every seed.
	for (int kind = 0; kind < 2; ++kind) {
		for (int post = 0; post < 2; ++post) {
			std::size_t lost = 0;
			for (std::uint64_t seed = 0; seed < 64; ++seed) {
				fl::filesystem fs;
				fl::io io(fs);
				kv_index::options o = keyed;
				o.auto_merge = false;
				{
					auto ix = kv_index::create(io, o, uuid);
					ix.apply(tx({add("Qa", "alpha"), add("Qb", "beta")}), {});
					ix.commit();
				}
				tear(io, index_detail::manifest_name(*index_detail::log_holding(io)));  // the next commit rolls over
				{
					auto ix = kv_index::open(io, o);
					ix.apply(tx({set_meta("a", "1")}), {});
					fs.add_fault(kind == 0 ? fl::fault{fl::op::replace, 1, EIO, true} : fl::fault{fl::op::sync_directory, 2, EIO, false});
					CHECK(throws([&] { ix.commit(); }));  // fenced
					fs.clear_faults();
				}
				std::uint64_t acked = 0;
				{
					auto ix = kv_index::open(io, o);
					ix.apply(tx({post == 0 ? set_meta("b", "2") : erase("Qb")}), {});
					ix.commit();
					acked = ix.manifest().generation;
				}
				fs.crash(seed);
				try {
					auto ix = kv_index::open(io, o);
					const bool kept = post == 0 ? ix.metadata().count("b") == 1 : !ix.get("Qb").has_value();
					lost += !kept || ix.manifest().generation < acked;
				} catch (const std::exception&) {
					++lost;
				}
			}
			CHECK(lost == 0);
		}
	}
	// T4 case 11 (D4): an edit's sync fails and its pages stay readable, clean but not durable
	// (Linux after a writeback error); a reopen in the same boot, a commit, then a power loss: the
	// reopen reports the head before the failed edit, and the acknowledged commit survives.
	{
		std::size_t lost = 0;
		for (std::uint64_t seed = 0; seed < 16; ++seed) {
			fl::filesystem fs;
			fl::io io(fs);
			kv_index::options o = keyed;
			o.auto_merge = false;
			std::uint64_t head = 0;
			{
				auto ix = kv_index::create(io, o, uuid);
				ix.apply(tx({add("Qa", "alpha")}), {});
				ix.commit();
				head = ix.manifest().generation;
				ix.apply(tx({set_meta("a", std::string(9000, 'x'))}), {});  // spans whole pages
				fs.add_fault({fl::op::sync, 1, EIO, false, true});  // the log's sync_data: no file to order
				CHECK(throws([&] { ix.commit(); }));                   // fenced
				fs.clear_faults();
			}
			std::uint64_t acked = 0;
			{
				auto ix = kv_index::open(io, o);
				CHECK(ix.manifest().generation == head && !ix.metadata().count("a"));
				ix.apply(tx({set_meta("b", "2")}), {});
				ix.commit();
				acked = ix.manifest().generation;
			}
			fs.crash(seed);
			try {
				auto ix = kv_index::open(io, o);
				lost += ix.manifest().generation < acked || !ix.metadata().count("b");
			} catch (const std::exception&) {
				++lost;
			}
		}
		CHECK(lost == 0);
	}
	// sync-at-first-commit A2: an open syncs nothing, nor do reads and a reclaim() with nothing
	// inherited to remove, over a clean index, an unsynced tail and a `.tmp` orphan. Over inherited
	// garbage (a segment the unsynced head dropped, and case 10's predecessor log) the open's
	// removal pays one sync of the log and the directory (D4), and a reclaim() after it none.
	for (int state = 0; state < 4; ++state) {
		fl::filesystem fs;
		fl::io io(fs);
		kv_index::options o = keyed;
		o.auto_merge = false;
		if (state == 0 || state == 1) {
			if (state == 0) {
				auto ix = kv_index::create(io, o, uuid);
				ix.apply(tx({add("Qk", "v")}), {});
				ix.commit();
			} else {
				unsynced_tail(fs, io, o);
			}
			auto f = io.create_exclusive(index_detail::manifest_name(*index_detail::log_holding(io) + 7) + ".tmp");
			f->write_at(0, "x");
		} else if (state == 2) {
			o.identity_seed = 7;
			dropped_segment(fs, io, o);
		} else {
			unsynced_rename(fs, io, o);
		}
		const std::uint64_t before = fs.syncs();
		auto ix = kv_index::open(io, o);
		{
			auto r = ix.reader();
			(void)ix.get(state == 2 || state == 3 ? "Qa" : "Qk");
		}
		CHECK(fs.syncs() - before == (state >= 2 ? 2u : 0u));
		ix.reclaim();
		CHECK(fs.syncs() - before == (state >= 2 ? 2u : 0u));
		ix.reclaim();
		CHECK(fs.syncs() - before == (state >= 2 ? 2u : 0u));
	}
	// merges-settle-at-stop A2: an open whose head names the whole directory issues no sync and
	// reads no log for retention: keeping two predecessors opens the head's log no more often.
	{
		std::size_t opens[2] = {};
		for (int keep = 0; keep < 2; ++keep) {
			fl::filesystem fs;
			fl::io io(fs);
			kv_index::options o = keyed;
			o.auto_merge = false;
			o.retained_predecessors = keep ? 2 : 0;
			{
				auto ix = kv_index::create(io, o, uuid);
				for (int i = 0; i < 4; ++i) {
					ix.apply(tx({add("Q" + std::to_string(i), "v")}), {});
					ix.commit();
				}
			}
			const auto files = fs.list();
			flaky_io f(io);
			f.watch(index_detail::manifest_name(*index_detail::log_holding(io)));
			const std::uint64_t before = fs.syncs();
			auto ix = kv_index::open(f, o);
			(void)ix.get("Q0");
			opens[keep] = f.opens();
			CHECK(fs.syncs() == before && fs.list() == files && !ix.retention_blocked() && ix.segments().size() + 1 == files.size());
		}
		CHECK(opens[0] > 0 && opens[1] == opens[0]);
	}
	// A3: a power loss at each mutation of the first commit after an open, at 128 seeds each, over
	// an unsynced tail and an unsynced rename, with the commit appending no file, appending a
	// segment, or rolling over: every reopen succeeds (no torn inherited edit under a whole new
	// one), and an acknowledged commit survives with the state it built on.
	for (int state = 0; state < 2; ++state) {
		for (int shape = 0; shape < 3; ++shape) {
			std::uint64_t points = 0;
			for (std::uint64_t n = 0; n < 64; ++n) {
				bool completed = false, rolled = false;
				std::size_t lost = 0, broken = 0;
				for (std::uint64_t seed = 0; seed < 128; ++seed) {
					fl::filesystem fs;
					fl::io io(fs);
					kv_index::options o = keyed;
					o.auto_merge = false;
					(state == 0 ? unsynced_tail : unsynced_rename)(fs, io, o);
					const std::uint64_t g0 = *index_detail::log_holding(io);
					if (shape == 2) { tear_unsynced(io, index_detail::manifest_name(g0)); }
					std::uint64_t acked = 0;
					{
						auto ix = kv_index::open(io, o);
						ix.apply(tx({shape == 1 ? add("Qn", "new") : set_meta("n", "1")}), {});
						fs.power_off_after(n);
						completed = !throws([&] { ix.commit(); });
						if (completed) {
							acked = ix.manifest().generation;
							rolled = *index_detail::log_holding(io) != g0;
						}
					}
					fs.crash(seed);
					try {
						auto ix = kv_index::open(io, o);
						const bool mine = shape == 1 ? ix.get("Qn").has_value() : ix.metadata().count("n") == 1;
						const bool theirs = ix.metadata().count(state == 0 ? "m" : "a") == 1;
						if (acked) { lost += !mine || !theirs || ix.manifest().generation < acked; }
					} catch (const std::exception&) {
						++broken;
					}
				}
				CHECK(lost == 0);
				CHECK(broken == 0);
				if (completed) {
					CHECK(rolled == (shape == 2));
					break;
				}
				++points;
			}
			CHECK(points >= 3);
		}
	}
	// A3, D4: a removal waits for the inherited sync. The unsynced head dropped Qb's segment; a
	// power loss at each mutation of the open, at 128 seeds each, until one removes the segment:
	// every reopen reads.
	{
		kv_index::options o = keyed;
		o.auto_merge = false;
		o.identity_seed = 7;
		bool removed = false;
		for (std::uint64_t n = 0; n < 64 && !removed; ++n) {
			std::size_t broken = 0;
			for (std::uint64_t seed = 0; seed < 128; ++seed) {
				fl::filesystem fs;
				fl::io io(fs);
				dropped_segment(fs, io, o);
				{
					const std::size_t files = fs.list().size();
					fs.power_off_after(n);
					(void)throws([&] {
						auto ix = kv_index::open(io, o);
						CHECK(!ix.get("Qb"));
					});
					removed = fs.list().size() < files;
				}
				fs.crash(seed);
				try {
					auto ix = kv_index::open(io, o);
					(void)ix.get("Qa");
					(void)ix.get("Qb");
				} catch (const std::exception&) {
					++broken;
				}
			}
			CHECK(broken == 0);
		}
		CHECK(removed);
	}
	// A3, review F4: the open's removal gate, its sync failing, fences the open and removes
	// nothing. The failed sync lost the unsynced head that dropped Qb, so the next open needs
	// Qb's segment, and its head names every file.
	{
		fl::filesystem fs;
		fl::io io(fs);
		kv_index::options o = keyed;
		o.auto_merge = false;
		o.identity_seed = 7;
		dropped_segment(fs, io, o);
		const std::size_t files = fs.list().size();
		fs.add_fault({fl::op::sync, 1, EIO});
		CHECK(fenced_by([&] { (void)kv_index::open(io, o); }));
		fs.clear_faults();
		CHECK(fs.list().size() == files);
		auto ix = kv_index::open(io, o);
		CHECK(ix.reclaim_pending() == 0 && fs.list().size() == files && ix.segments().size() + 1 == files);
		CHECK(ix.get("Qa") && ix.get("Qb"));
	}
	// A3, review F1: no directory sync outside a commit takes a writeback error while the inherited
	// sync is owed: the drain after the open removed a `.tmp` orphan, and a failed flush's cleanup,
	// each under a directory sync failure, leave the next commit fenced.
	for (int where = 0; where < 2; ++where) {
		fl::filesystem fs;
		fl::io io(fs);
		kv_index::options o = keyed;
		o.auto_merge = false;
		{
			auto ix = kv_index::create(io, o, uuid);
			ix.apply(tx({add("Qk", "v")}), {});
			ix.commit();
		}
		if (where == 0) {
			auto f = io.create_exclusive(index_detail::manifest_name(*index_detail::log_holding(io) + 7) + ".tmp");
			f->write_at(0, "x");
			io.sync_directory();
		}
		auto ix = kv_index::open(io, o);
		fs.add_fault({fl::op::sync_directory, 1, EIO});
		if (where == 0) {
			(void)throws([&] { ix.reclaim_for_space(); });
		} else {
			std::uint64_t used = 0;
			for (const auto& n : fs.list()) { used += fs.view(n).size(); }
			fs.set_capacity(used + 64);
			ix.apply(tx({add("Qz", std::string(8192, 'z'))}), {});
			(void)throws([&] { ix.commit(); });  // ENOSPC
			fs.set_capacity(~std::uint64_t(0));
		}
		fs.clear_faults();
		const auto next_commit = [&] {
			ix.apply(tx({set_meta("b", "1")}), {});
			ix.commit();
		};
		CHECK(fenced_by(next_commit));
	}
	// A3, durability review B1: a background merge's failed output leaves its directory sync to the
	// writer, so a merge the first commit schedules never takes the commit's writeback error.
	{
		fl::filesystem fs;
		fl::io io(fs);
		eager_executor ex;
		kv_index::options o = keyed;
		{
			kv_index::options plain = o;
			plain.auto_merge = false;
			auto ix = kv_index::create(io, plain, uuid);
			for (const char* q : {"Qa", "Qc", "Qd"}) {
				ix.apply(tx(incompressible(q, 60)), {});
				ix.commit();  // a segment each: with the first commit's, four for a tier of two
			}
		}
		o.auto_merge = true;
		o.background = &ex;
		o.policy.segments_per_tier = 2;
		o.policy.floor_bytes = 1;
		auto ix = kv_index::open(io, o);
		ix.apply(tx(incompressible("Qb", 60)), {});
		std::uint64_t used = 0, seg = 0;
		for (const auto& n : fs.list()) {
			used += fs.view(n).size();
			const auto p = index_detail::parse_name(n);
			if (p && p->type == index_detail::parsed_name::segment) { seg = std::max<std::uint64_t>(seg, fs.view(n).size()); }
		}
		fs.set_capacity(used + seg + seg / 2 + 4096);  // the flush fits; a merge of two does not
		fs.add_fault({fl::op::sync_directory, 1, EIO});
		CHECK(fenced_by([&] { ix.commit(); }));
		fs.clear_faults();
		fs.set_capacity(~std::uint64_t(0));
	}
	// T4 case 7, sustained (D8): room for an edit but never for a snapshot. The first commit past
	// D7's bound appends and owes the rollover; the next ones report ENOSPC with the index as it
	// was; a plain open reads the last acknowledged generation.
	{
		fl::filesystem fs;
		fl::io io(fs);
		kv_index::options o = keyed;
		o.auto_merge = false;
		auto ix = kv_index::create(io, o, uuid);
		ix.apply(tx({add("Q1", "a")}), {});
		ix.commit();
		std::uint64_t acked = 0, digest = 0;
		int refused = 0;
		for (int i = 0; i < 400; ++i) {
			fs.set_capacity(fs.used() + files::frame_snapshot(ix.manifest()).size() - 8);
			ix.apply(tx({set_meta("k", "v" + std::to_string(i))}), {});
			try {
				ix.commit();
				acked = ix.manifest().generation;
				digest = ix.digest();
			} catch (const std::system_error& e) {
				CHECK(e.code().value() == ENOSPC);
				++refused;
			}
		}
		CHECK(refused > 200 && acked > 128);
		fs.set_capacity(~std::uint64_t(0));
		ix.close();
		auto back = kv_index::open(io, o);
		CHECK(back.manifest().generation == acked && back.digest() == digest);
		back.apply(tx({set_meta("k", "after")}), {});
		CHECK(!throws([&] { back.commit(); }));  // space returned: the owed rollover runs
	}
	// T4 case 7 (ML-R5, C5): with a rollover owed (a torn tail), the allowance holds a snapshot, so
	// buffered transactions admitted up to no_space on a disk the budget's size leave room for the
	// commit's snapshot: the commit succeeds and the reopen reads every accepted document.
	{
		const std::uint64_t capacity = 512 * 1024;
		fl::filesystem fs(capacity);
		fl::io io(fs);
		byte_budget storage(capacity);
		kv_index::options o = keyed;
		o.storage = &storage;
		o.auto_merge = false;
		{
			auto ix = kv_index::create(io, o, uuid);
			std::vector<operation> ops;
			for (int k = 0; k < 600; ++k) { ops.push_back(set_meta("meta" + std::to_string(k), std::string(200, char('a' + k % 26)))); }
			ops.push_back(add("Qbig", std::string(30000, 'b')));
			ix.apply(tx(ops), {});
			ix.commit();
		}
		tear(io, index_detail::manifest_name(*index_detail::log_holding(io)));
		auto ix = kv_index::open(io, o);
		int accepted = 0;
		std::mt19937_64 noise(9);
		for (int i = 0; i < 1000; ++i) {
			std::string body(1000, '\0');
			for (auto& c : body) { c = char(noise()); }  // incompressible: the segment is near the estimate
			if (ix.apply(tx({add("Qf" + std::to_string(i), body)}), {}).result == verdict::no_space) { break; }
			++accepted;
		}
		const bool erased = ix.apply(tx({erase("Qbig")}), {}).result == verdict::accepted;
		CHECK(accepted > 10 && accepted < 1000);
		CHECK(!throws([&] { ix.commit(); }));  // the rollover's snapshot fits in what the allowance held
		ix.close();
		auto back = kv_index::open(io, o);
		CHECK(back.get("Qf" + std::to_string(accepted - 1)).has_value() && back.metadata().size() == 600 && back.get("Qbig").has_value() != erased);
	}
	// Keys, versions, replace, delete, and reopening.
	{
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, keyed, uuid);
		auto v = ix.apply(tx({add("Qa", "alpha"), add("Qb", "beta"), add("", "anonymous")}), {});
		// A document without a key has version 0 (F9).
		CHECK(v.result == verdict::accepted && v.docids == std::vector<std::uint64_t>({1, 2, 3}) && v.versions == std::vector<std::uint64_t>({1, 1, 0}));
		CHECK(ix.find_key("Qa") == kv(1, 1));  // from the version map
		CHECK(ix.get("Qa") == "alpha" && !ix.get("Qz"));  // the buffered record
		ix.refresh();
		CHECK(ix.find_key("Qa") == kv(1, 1));  // from the segment
		CHECK(ix.get("Qa") == "alpha" && ix.get("Qb") == "beta");
		v = ix.apply(tx({replace("Qa", "alpha2")}), {});
		CHECK(v.result == verdict::accepted && v.docids[0] == 1 && v.versions[0] == 2);
		v = ix.apply(tx({erase("Qb")}), {});
		CHECK(v.result == verdict::accepted && v.docids[0] == 2);
		CHECK(!ix.find_key("Qb"));
		ix.commit();
		auto c = contents(ix);
		CHECK(c.size() == 2 && c[1] == std::make_pair(std::uint64_t(2), std::string("alpha2")) && c[3].second == "anonymous");
		// Re-adding a deleted key takes a new docid and version 1.
		v = ix.apply(tx({add("Qb", "beta again")}), {});
		CHECK(v.docids[0] == 4 && v.versions[0] == 1);
		ix.commit();
		const auto before = contents(ix);
		ix.close();
		ix = kv_index::open(io, keyed);
		CHECK(contents(ix) == before);
		CHECK(ix.last_docid() == 4 && ix.find_key("Qa") == kv(1, 2));
	}
	// Version checks and atomicity: a rejected transaction leaves no trace.
	{
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, keyed, uuid);
		ix.apply(tx({add("Qa", "a")}), {});
		auto v = ix.apply(tx({replace("Qa", "a2", 0)}), {});  // 0: must be absent
		CHECK(v.result == verdict::version_conflict && v.current_version == 1);
		v = ix.apply(tx({replace("Qa", "a2", 7)}), {});
		CHECK(v.result == verdict::version_conflict && v.current_version == 1);
		v = ix.apply(tx({replace("Qa", "a2", 1)}), {});
		CHECK(v.result == verdict::accepted && v.versions[0] == 2);
		const auto last = ix.last_docid();
		v = ix.apply(tx({add("Qx", "x"), erase("Qa"), replace("Qa", "never", 5)}), {});
		CHECK(v.result == verdict::version_conflict && v.op == 2);
		CHECK(!ix.find_key("Qx") && ix.find_key("Qa") == kv(1, 2) && ix.last_docid() == last);
		CHECK(ix.buffered_count() == 2);  // the original and its replacement; nothing of the rejected one
		// A key is any bytes (no prefix rule, nothing reserved): a former prefix byte, 0xff and a
		// leading NUL are keys, found and replaced by exact bytes.
		for (const std::string k : {std::string("Zy"), std::string("\xff", 1), std::string("\0z", 2), std::string("Q")}) {
			CHECK(ix.apply(tx({add(k, "any bytes")}), {}).result == verdict::accepted && ix.find_key(k));
			CHECK(ix.apply(tx({replace(k, "again", 1)}), {}).result == verdict::accepted && ix.get(k) == "again");
		}
		// An empty key addresses nothing, whatever its position in the transaction.
		CHECK(ix.apply(tx({erase("")}), {}).result == verdict::invalid);
		CHECK(ix.apply(tx({add("Qy", "ok"), erase("")}), {}).result == verdict::invalid && !ix.find_key("Qy"));
		// A keyless index refuses a document that carries a key (F13-R39).
		{
			fl::filesystem kfs;
			fl::io kio(kfs);
			auto keyless = kv_index::create(kio, {}, uuid);
			CHECK(keyless.apply(tx({add("Qk", "keyed")}), {}).result == verdict::invalid);
			CHECK(keyless.apply(tx({add("", "anonymous")}), {}).result == verdict::accepted);
			CHECK(keyless.apply(tx({erase("Qk")}), {}).result == verdict::invalid);  // nothing is addressed by key
			CHECK(keyless.apply(tx({replace("Qk", "x")}), {}).result == verdict::invalid);
		}
		CHECK(ix.apply(tx({add("Qa", "again")}), {}).result == verdict::version_conflict);
		// The reserved metadata prefix is the engine's (F20, F13-R49): a host's set_meta or
		// delete_meta under it is invalid and undoes the transaction's earlier steps.
		auto meta = [](operation::kind k, const char* key) {
			operation m;
			m.type = k;
			m.meta_key = key;
			m.meta_value = "host";
			return m;
		};
		v = ix.apply(tx({meta(operation::set_meta, "m"), meta(operation::set_meta, "strata.order_preset")}), {});
		CHECK(v.result == verdict::invalid && v.op == 1);
		CHECK(ix.apply(tx({meta(operation::delete_meta, "strata.order_preset")}), {}).result == verdict::invalid);
		CHECK(ix.apply(tx({meta(operation::set_meta, "strata"), meta(operation::set_meta, "stratum.x")}), {}).result == verdict::accepted);
		ix.commit();
		CHECK(!ix.metadata().count("m") && !ix.metadata().count("strata.order_preset") && ix.metadata().count("strata") == 1);
	}
	// F3: a keyed index is one created keyed; its keys are any bytes, with no prefix rule and
	// nothing reserved. Every first byte (a former prefix included) is found buffered, flushed,
	// reopened (the flag comes from the manifest) and merged, replaced and erased with versions,
	// scanned in byte order, and the segments check().
	{
		fl::filesystem fs;
		fl::io io(fs);
		std::vector<std::string> keys;
		for (int b = 0; b < 256; ++b) { keys.push_back(std::string(1, char(b)) + (b % 3 ? "" : "tail")); }
		keys.push_back(std::string("\0\0", 2));
		keys.push_back("Q" + std::string(40, 'q'));
		auto ix = kv_index::create(io, keyed, uuid);
		auto put_all = [&](const char* body, std::uint64_t expected) {
			for (const auto& k : keys) {
				const auto v = ix.apply(tx({expected ? replace(k, body, expected) : add(k, body)}), {});
				CHECK(v.result == verdict::accepted && v.versions[0] == expected + 1);
			}
		};
		put_all("one", 0);
		for (const auto& k : keys) { CHECK(ix.find_key(k) && ix.get(k) == "one"); }
		ix.commit();
		ix.close();
		kv_index::options plain;  // the flag is the manifest's, not the caller's
		ix = kv_index::open(io, plain);
		for (const auto& k : keys) { CHECK(ix.find_key(k) && ix.get(k) == "one"); }
		put_all("two", 1);
		ix.commit();
		ix.force_merge(1);
		CHECK(ix.segments().size() == 1);
		for (const auto& k : keys) { CHECK(ix.get(k) == "two" && ix.find_key(k)->second == 2); }
		CHECK(ix.apply(tx({erase(keys[0xff]), erase(keys[0x51])}), {}).result == verdict::accepted);
		CHECK(!ix.find_key(keys[0xff]) && !ix.find_key(keys[0x51]) && ix.find_key(keys[0x50]));
		std::vector<std::string> seen;
		ix.scan({}, [&](std::string_view k, std::string_view, std::uint64_t) { seen.emplace_back(k); });
		std::vector<std::string> expected;
		for (const auto& k : keys) { if (k != keys[0xff] && k != keys[0x51]) { expected.push_back(k); } }
		std::sort(expected.begin(), expected.end());
		CHECK(seen == expected);
		ix.commit();
		(void)ix.check();
		// A keyed request on a keyless index is a mismatch; a keyless one opens whatever the manifest says.
		fl::filesystem fs2;
		fl::io io2(fs2);
		kv_index::create(io2, {}, uuid).close();
		CHECK(throws([&] { (void)kv_index::open(io2, keyed); }));
		CHECK(!(kv_index::open(io2, plain).configured_structures() & format::bit::keys));
	}
	// Keys at the term limit and stored records past a block are found buffered, flushed,
	// reopened, and merged.
	{
		fl::filesystem fs;
		fl::io io(fs);
		const std::string key = "Q" + std::string(std::size_t(1) << 20, 'k'), body = std::string(65531, 'b');
		auto ix = kv_index::create(io, keyed, uuid);
		ix.apply(tx({add(key, body), add("Qs", body + "x")}), {});
		CHECK(ix.find_key(key) == kv(1, 1) && ix.find_key("Qs") == kv(2, 1));
		CHECK(ix.get(key) == body && ix.get("Qs") == body + "x");
		ix.commit();
		ix.apply(tx({add("Qt", body)}), {});
		ix.commit();
		ix.close();
		ix = kv_index::open(io, keyed);
		CHECK(ix.find_key(key) == kv(1, 1) && ix.segments().size() == 2 && ix.get("Qt") == body);
		ix.force_merge(1);
		CHECK(ix.segments().size() == 1 && ix.find_key(key) == kv(1, 1) && ix.get(key) == body);
		CHECK(contents(ix).at(1).second == body);
	}
	// A conditional operation without a key is invalid, whatever the expected version: a
	// keyless document has no version to compare (Phase 4 review, M3).
	{
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, keyed, uuid);
		auto v = ix.apply(tx({add("", "keyless")}), {});
		const auto docid = v.docids[0];
		for (std::uint64_t expected : {0u, 1u, 5u}) {
			operation o; o.type = operation::delete_docid; o.docid = docid; o.expected_version = expected;
			CHECK(ix.apply(tx({o}), {}).result == verdict::invalid);
			o.type = operation::replace_docid; o.doc = doc("", "again");
			CHECK(ix.apply(tx({o}), {}).result == verdict::invalid);
		}
		operation keyed_replace; keyed_replace.type = operation::replace_docid; keyed_replace.docid = 999; keyed_replace.doc = doc("Qn", "named");
		keyed_replace.expected_version = 0;
		CHECK(ix.apply(tx({keyed_replace}), {}).result == verdict::accepted);  // names its key: stays conditional
	}
	// Explicit docids, the key/docid agreement, and replayed positions.
	{
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, keyed, uuid);
		operation o;
		o.type = operation::replace_docid;
		o.docid = 100;
		o.doc = doc("Qd", "d");
		auto v = ix.apply(tx({o}), {1, 1});
		CHECK(v.result == verdict::accepted && v.docids[0] == 100 && ix.last_docid() == 100);
		CHECK(ix.apply(tx({add("Qe", "e")}), {2, 1}).docids[0] == 101);
		o.docid = 50;  // Qd lives at 100, not 50
		CHECK(ix.apply(tx({o}), {3, 1}).result == verdict::invalid);
		CHECK(ix.apply(tx({add("Qf", "f")}), {2, 1}).result == verdict::skipped);
		CHECK(ix.apply(tx({add("Qf", "f")}), {3, 1}).result == verdict::skipped);  // applied at (3, 1) even rejected
		CHECK(ix.apply(tx({add("Qf", "f")}), {3, 2}).result == verdict::accepted);
		ix.commit();
		CHECK(ix.applied() == files::position({3, 2}));
		ix.close();
		ix = kv_index::open(io, keyed);
		CHECK(ix.applied() == files::position({3, 2}) && ix.has_docid(100) && ix.has_docid(101));
	}
	// Commits survive crashes; uncommitted work does not, and nothing half-applied appears.
	for (std::uint64_t seed = 0; seed < 200; ++seed) {
		fl::filesystem fs;
		fl::io io(fs);
		std::map<std::uint64_t, std::pair<std::uint64_t, std::string>> committed;
		{
			auto ix = kv_index::create(io, keyed, uuid);
			ix.apply(tx({add("Qa", "a"), add("Qb", "b")}), {});
			ix.commit();
			ix.apply(tx({replace("Qa", "a2")}), {});
			ix.refresh();
			ix.apply(tx({erase("Qb")}), {});
			ix.commit();
			committed = contents(ix);
			ix.apply(tx({add("Qc", "c"), replace("Qa", "a3")}), {});
			if (seed % 2) { ix.refresh(); }
		}
		fs.crash(seed);
		auto ix = kv_index::open(io, keyed);
		CHECK(contents(ix) == committed);
	}
	// A crash during commit opens either the previous commit or the new one.
	for (std::uint64_t seed = 0; seed < 300; ++seed) {
		fl::filesystem fs;
		fl::io io(fs);
		std::map<std::uint64_t, std::pair<std::uint64_t, std::string>> first, second;
		{
			auto ix = kv_index::create(io, keyed, uuid);
			ix.apply(tx({add("Qa", "a"), add("Qb", "b")}), {});
			ix.commit();
			first = contents(ix);
			ix.apply(tx({replace("Qa", "a2"), erase("Qb"), add("Qc", "c")}), {});
			// Stop the commit at a seeded step with a failure after its effect, as power loss would.
			const fl::op steps[] = {fl::op::sync, fl::op::sync_directory, fl::op::replace, fl::op::create};
			fs.add_fault({steps[seed % 4], 1 + (seed / 4) % 3, EIO, true});
			try {
				ix.commit();
			} catch (const index_fenced&) {
			}
			second = contents(ix);  // what the commit meant to make durable
		}
		fs.crash(seed);
		fs.clear_faults();  // a rule the commit's steps did not reach (an append renames nothing) stays out of the open
		auto ix = kv_index::open(io, keyed);
		const auto now = contents(ix);
		CHECK(now == first || now == second);
	}
	// A failed sync fences; reopening recovers the last commit.
	{
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, keyed, uuid);
		ix.apply(tx({add("Qa", "a")}), {});
		ix.commit();
		const auto good = contents(ix);
		ix.apply(tx({add("Qb", "b")}), {});
		fs.add_fault({fl::op::sync, 1, EIO, false});
		CHECK(throws([&] { ix.commit(); }));
		CHECK(throws([&] { ix.apply(tx({add("Qc", "c")}), {}); }));  // fenced
		fs.clear_faults();
		ix.close();
		ix = kv_index(kv_index::open(io, keyed));
		CHECK(contents(ix) == good);
	}
	// ENOSPC while flushing keeps the buffer; the same commit succeeds once space returns.
	{
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, keyed, uuid);
		operation big = add("Qa", "a");
		std::mt19937_64 r(9);
		big.doc.stored = random_bytes(r, 20000);  // incompressible
		CHECK(ix.apply(tx({big}), {}).result == verdict::accepted);
		fs.set_capacity(fs.used() + 100);
		bool space = false;
		try {
			ix.commit();
		} catch (const std::system_error& e) {
			space = e.code().value() == ENOSPC;
		}
		CHECK(space);
		fs.set_capacity(~std::uint64_t(0));
		ix.commit();
		CHECK(contents(ix).size() == 1);
	}
	// ENOSPC on a later run of a parallel flush publishes no run, so the retry once space
	// returns leaves one live copy of each document.
	{
		fl::filesystem fs;
		fl::io io(fs);
		auto parallel = keyed; parallel.flush_threads = 2; parallel.flush_min_docs = 1;
		auto ix = kv_index::create(io, parallel, uuid);
		std::mt19937_64 r(10);
		for (const char* key : {"Qa", "Qb"}) {
			operation big = add(key, key + 1);  // the body term without the key prefix
			big.doc.stored = random_bytes(r, 20000);  // incompressible
			CHECK(ix.apply(tx({big}), {}).result == verdict::accepted);
		}
		fs.set_capacity(fs.used() + 30000);  // room for one run's segment, not two
		bool space = false;
		try {
			ix.commit();
		} catch (const std::system_error& e) {
			space = e.code().value() == ENOSPC;
		}
		CHECK(space);
		fs.set_capacity(~std::uint64_t(0));
		ix.commit();
		std::size_t live = 0;
		for (const auto& s : ix.segments()) { for (ordinal_t o = 0; o < s.seg()->core().doc_count(); ++o) { live += s.live(o); } }
		CHECK(live == 2 && contents(ix).size() == 2);
	}
	// Merges under faults: ENOSPC leaves the index as it was and the merge succeeds once
	// space returns; any other write failure fences, and reopening recovers the last commit.
	for (int fault = 0; fault < 2; ++fault) {
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, keyed, uuid);
		std::mt19937_64 r(10);
		for (int i = 0; i < 4; ++i) {
			operation o = add("Q" + std::to_string(i), "body");
			o.doc.stored = random_bytes(r, 5000);
			CHECK(ix.apply(tx({o}), {}).result == verdict::accepted);
			if (i != 0) { ix.refresh(); }  // Q0 and Q1 share a segment, so the delete leaves it
		}
		ix.apply(tx({erase("Q1")}), {});
		ix.commit();
		const auto good = contents(ix);
		const auto digest = ix.digest();
		std::vector<std::uint64_t> ids;
		for (const auto& v : ix.segments()) { ids.push_back(v.id); }
		CHECK(ids.size() == 3);
		if (fault == 0) {
			fs.set_capacity(fs.used() + 100);
			bool space = false;
			try {
				ix.merge(ids);
			} catch (const std::system_error& e) {
				space = e.code().value() == ENOSPC;
			}
			CHECK(space);
			CHECK(ix.segments().size() == ids.size() && ix.digest() == digest && contents(ix) == good);
			fs.set_capacity(~std::uint64_t(0));
			ix.merge(ids);
			CHECK(ix.segments().size() == 1 && ix.digest() == digest);
			ix.commit();
			ix.close();
			ix = kv_index(kv_index::open(io, keyed));
			CHECK(contents(ix) == good && ix.segments().size() == 1);
		} else {
			fs.add_fault({fl::op::create, 1, EIO, false});
			CHECK(throws([&] { ix.merge(ids); }));
			CHECK(throws([&] { ix.commit(); }));  // fenced
			fs.clear_faults();
			ix.close();
			ix = kv_index(kv_index::open(io, keyed));
			CHECK(contents(ix) == good && ix.digest() == digest);
		}
	}
	// Storage admission (T5). The index holds its files' bytes and the standing allowance
	// for its next commit's files: after a commit, the budget's use is the bytes on disk
	// plus a small allowance (a manifest and nothing pending), across reopens too.
	{
		auto on_disk = [](const fl::filesystem& fs) {
			std::uint64_t n = 0;
			for (const auto& name : fs.list()) {
				if (strata::index_detail::parse_name(name)) { n += fs.view(name).size(); }
			}
			return n;
		};
		fl::filesystem fs;
		fl::io io(fs);
		byte_budget storage(~std::uint64_t(0) >> 1);
		kv_index::options o = keyed;
		o.storage = &storage;
		o.auto_merge = true;
		{
			auto ix = kv_index::create(io, o, uuid);
			for (int i = 0; i < 300; ++i) {
				ix.apply(tx({add("Q" + std::to_string(i % 120), "body " + std::to_string(i))}), {});
				if (i % 40 == 39) { ix.commit(); }
			}
			ix.commit();
			CHECK(storage.used() > on_disk(fs) && storage.used() - on_disk(fs) < 4096);
		}
		CHECK(storage.used() == 0);
		auto ix = kv_index::open(io, o);
		CHECK(storage.used() > on_disk(fs) && storage.used() - on_disk(fs) < 4096);
	}
	// A failed truncation round (condition 18): a truncate or the file's sync fails mid-round,
	// and once reclamation finishes the permit holds what a fault-free run holds.
	{
		auto beyond = [&](fl::op kind, std::uint64_t nth, bool fault) {
			fl::filesystem fs;
			fl::io io(fs);
			byte_budget storage(1ull << 40);
			kv_index::options o = keyed;
			o.storage = &storage;
			o.reclaim_step = 4096;
			o.reclaim_slice = 0;
			o.retained_predecessors = 0;
			o.identity_seed = 1;  // runs compare sizes: the manifest holds each footer CRC as LEB128 (F13-R41)
			auto ix = kv_index::create(io, o, uuid);
			std::mt19937_64 r(9);
			std::string body(40000, '\0');
			for (auto& c : body) { c = char(r()); }
			operation old;
			old.type = operation::add;
			old.doc.key = "Qold";
			old.doc.stored = body;
			ix.apply(tx({old}), {});
			ix.commit();
			ix.apply(tx({erase("Qold")}), {});
			ix.commit();
			if (fault) { fs.add_fault({kind, nth, EIO, false}); }
			try {
				ix.reclaim(8192);
			} catch (const std::exception&) {
			}
			fs.clear_faults();
			while (ix.reclaim_pending()) { ix.reclaim(8192); }
			ix.apply(tx({add("Qa", "a")}), {});
			ix.commit();
			ix.commit();
			std::uint64_t bytes = 0;
			for (const auto& n : fs.list()) {
				if (strata::index_detail::parse_name(n)) { bytes += fs.view(n).size(); }
			}
			return (long long)storage.used() - (long long)bytes;
		};
		const auto control = beyond(fl::op::truncate, 1, false);
		CHECK(beyond(fl::op::truncate, 1, true) == control);
		CHECK(beyond(fl::op::truncate, 2, true) == control);
		CHECK(beyond(fl::op::sync, 1, true) == control);
	}
	// Admission rejects with no_space and changes nothing; what it admitted commits without
	// ENOSPC on a disk of the budget's size; merges wait for room; once another index on
	// the same storage is dropped, work continues and the content holds.
	{
		fl::filesystem fs, other_fs;
		fl::io io(fs), other_io(other_fs);
		const std::uint64_t capacity = 256 * 1024;
		byte_budget storage(capacity);
		kv_index::options o = keyed;
		o.storage = &storage;
		std::mt19937_64 r(21);
		auto doc_of = [&](const std::string& key) {
			operation op = add(key, "body");
			op.doc.stored = random_bytes(r, 3000);
			return op;
		};
		auto other = kv_index::create(other_io, o, uuid);
		for (int i = 0; i < 30; ++i) { CHECK(other.apply(tx({doc_of("Qo" + std::to_string(i))}), {}).result == verdict::accepted); }
		other.commit();
		fs.set_capacity(capacity - storage.used());  // the disk this index has left
		auto ix = kv_index::create(io, o, uuid);
		int accepted = 0;
		for (int i = 0; i < 200; ++i) {
			const auto v = ix.apply(tx({doc_of("Q" + std::to_string(i))}), {});
			if (v.result == verdict::no_space) { break; }
			CHECK(v.result == verdict::accepted);
			++accepted;
			if (i % 10 == 9) { ix.commit(); }
		}
		CHECK(accepted > 10 && accepted < 200);
		ix.commit();  // no ENOSPC: admission reserved it
		const auto before = contents(ix);
		const auto digest = ix.digest();
		CHECK(int(before.size()) == accepted);
		CHECK(ix.apply(tx({doc_of("Qx")}), {}).result == verdict::no_space);
		CHECK(contents(ix) == before && ix.digest() == digest);
		std::vector<std::uint64_t> ids;
		for (const auto& v : ix.segments()) { ids.push_back(v.id); }
		bool space = false;
		try {
			ix.merge(ids);
		} catch (const std::system_error& e) {
			space = e.code().value() == ENOSPC;
		}
		CHECK(space && ix.segments().size() == ids.size() && ix.digest() == digest);
		ix.maybe_merge();  // waits for room instead of failing
		CHECK(ix.digest() == digest);
		// The other index is dropped: its files leave and its bytes return.
		other.close();
		for (const auto& name : other_fs.list()) { other_io.remove(name); }
		fs.set_capacity(capacity);
		CHECK(ix.apply(tx({doc_of("Qx")}), {}).result == verdict::accepted);
		ix.merge({ids[0], ids[1]});  // a merge needs room for its output beside its sources
		ix.commit();
		CHECK(contents(ix).size() == before.size() + 1 && ix.segments().size() == ids.size());
		ix.close();
		ix = kv_index::open(io, o);
		CHECK(contents(ix).size() == before.size() + 1);
	}
	// Admission covers what it admits (review findings 9-11): on a disk exactly the budget's
	// size, one-document commits run until admission says no_space and the disk never does;
	// a merge of segments with distant docids is refused by admission or fits.
	{
		const std::uint64_t capacity = 64 * 1024;
		fl::filesystem fs(capacity);
		fl::io io(fs);
		byte_budget storage(capacity);
		kv_index::options o = keyed;
		o.storage = &storage;
		auto ix = kv_index::create(io, o, uuid);
		int accepted = 0;
		bool disk_full = false;
		for (int i = 0; i < 1000; ++i) {
			const auto v = ix.apply(tx({add("Q" + std::to_string(i), "b" + std::to_string(i))}), {});
			if (v.result == verdict::no_space) { break; }
			++accepted;
			try {
				ix.commit();
			} catch (const std::system_error&) {
				disk_full = true;
				break;
			}
		}
		CHECK(!disk_full && accepted > 5 && accepted < 1000);
		std::printf("  admission: %d one-document commits on a 64 KiB disk\n", accepted);
	}
	// A merge on a budget with `room` to spare, the disk holding what the budget holds:
	// it completes, or admission refuses it; the disk never does.
	// With `queued` bytes, an obsolete segment of one incompressible record of that size
	// waits in the reclaim queue (reclaim_slice 0 keeps it there across the reopen), so
	// admission drains it during the merge.
	auto merge_rooms = [&](const kv_index::options& base, const std::function<void(kv_index&)>& build, std::uint64_t first, std::uint64_t last, std::uint64_t step,
						   std::uint64_t queued = 0) {
		std::size_t merged = 0, refused = 0;
		for (std::uint64_t room = first; room <= last; room += step) {
			fl::filesystem fs;
			fl::io io(fs);
			byte_budget storage(1ull << 40);
			kv_index::options o = base;
			o.storage = &storage;
			if (queued) {
				o.reclaim_slice = 0;
				o.retained_predecessors = 0;
			}
			auto ix = kv_index::create(io, o, uuid);
			if (queued) {
				std::mt19937_64 r(queued);
				operation big;
				big.type = operation::replace_docid;
				big.docid = 1ull << 50;
				big.doc.stored = random_bytes(r, queued);
				ix.apply(tx({big}), {});
				ix.commit();
				operation gone;
				gone.type = operation::delete_docid;
				gone.docid = 1ull << 50;
				ix.apply(tx({gone}), {});
				ix.commit();
				CHECK(ix.reclaim_pending() == 1);
			}
			build(ix);
			ix.commit();
			std::vector<std::uint64_t> ids;
			for (const auto& v : ix.segments()) { ids.push_back(v.id); }
			byte_budget tight(storage.used() + room);  // the same index, reopened on a budget this tight
			ix.close();
			o.storage = &tight;
			// A merge streams its output, drawing on the budget before each chunk (review L5,
			// as background merges do): with the disk holding just what the budget has, a write
			// past the reservation would meet the disk's ENOSPC, not admission's refusal.
			ix = kv_index::open(io, o);
			fs.set_capacity(fs.used() + (tight.capacity() - tight.used()));  // the disk has what the budget has
			try {
				ix.merge(ids);
				CHECK(ix.segments().size() == 1);
				++merged;
			} catch (const std::system_error& e) {
				CHECK(std::string(e.what()).find("no storage reserved") != std::string::npos);  // admission, not the disk
				++refused;
			}
			ix.close();  // before `tight`, which its permit draws on, leaves scope
		}
		CHECK(merged > 0 && (refused > 0 || queued));
		if (!merged || (!refused && !queued)) { std::fprintf(stderr, "  merge rooms: %zu merged, %zu refused\n", merged, refused); }
	};
	// Two segments with docids far apart: admission reserves their live bytes (about 100 KB in
	// 4 KiB LZ4 blocks) for the merge, so rooms around that fit some merges and refuse others.
	const std::function<void(kv_index&)> distant = [&](kv_index& ix) {
		for (std::uint64_t base : {1ull, 1ull << 40}) {
			for (std::uint64_t d = 0; d < 2000; ++d) {
				operation op;
				op.type = operation::replace_docid;
				op.docid = base + d;
				op.doc = doc("", "w" + std::to_string(d % 7) + std::string(d % 50, 'p'));
				ix.apply(tx({op}), {});
			}
			ix.refresh();
		}
	};
	merge_rooms(keyed, distant, 95000, 120000, 500);
	// A transaction admitted by draining a queued obsolete file commits at once on a disk of
	// the budget's size: the drain frees the file's bytes durably before they count (L8).
	{
		fl::filesystem fs;
		fl::io io(fs);
		byte_budget storage(1ull << 40);
		kv_index::options o = keyed;
		o.storage = &storage;
		o.reclaim_slice = 0;
		o.retained_predecessors = 0;
		std::mt19937_64 r(35);
		auto record = [&](const std::string& key, std::size_t bytes) {
			operation op = add(key, "x");
			op.doc.stored = random_bytes(r, bytes);
			return op;
		};
		auto ix = kv_index::create(io, o, uuid);
		ix.apply(tx({record("Qold", 31000)}), {});
		ix.commit();
		ix.apply(tx({erase("Qold")}), {});
		ix.commit();
		CHECK(ix.reclaim_pending() == 1);
		byte_budget tight(storage.used() + 2000);
		ix.close();
		o.storage = &tight;
		ix = kv_index::open(io, o);
		fs.set_capacity(fs.used() + (tight.capacity() - tight.used()));
		CHECK(ix.apply(tx({record("Qnew", 10000)}), {}).result == verdict::accepted);
		CHECK(!throws([&] { ix.commit(); }));
		ix.close();
	}
	// L8, truncation: reclaim's truncation steps count as free once the truncated file is
	// synced. A budget and a disk of 80,000 bytes, an obsolete 40,000-byte segment truncated
	// in 4,096-byte steps 8,192 bytes per commit, then one record of each size: every
	// admitted commit succeeds.
	{
		std::size_t admitted = 0;
		for (std::size_t n = 500; n <= 40000; n += 500) {
			fl::filesystem fs(80000);
			fl::io io(fs);
			byte_budget storage(80000);
			kv_index::options o = keyed;
			o.storage = &storage;
			o.reclaim_step = 4096;
			o.reclaim_slice = 8192;
			o.retained_predecessors = 0;
			std::mt19937_64 r(43);
			auto big = [&](const std::string& key, std::size_t bytes) {
				operation op = add(key, "x");
				op.doc.stored = random_bytes(r, bytes);
				return op;
			};
			auto ix = kv_index::create(io, o, uuid);
			ix.apply(tx({big("Qold", 40000)}), {});
			ix.commit();
			ix.apply(tx({erase("Qold")}), {});
			ix.commit();
			if (ix.apply(tx({big("Qnew", n)}), {}).result != verdict::accepted) { continue; }
			++admitted;
			CHECK(!throws([&] { ix.commit(); }));
			ix.close();
		}
		CHECK(admitted > 40);
	}
	// L8, partial files: a file removed after ENOSPC mid-write frees its bytes once its
	// removal is durable, so the commit succeeds as space returns.
	{
		fl::filesystem fs;
		fl::io io(fs);
		byte_budget storage(1ull << 40);
		kv_index::options o = keyed;
		o.storage = &storage;
		auto ix = kv_index::create(io, o, uuid);
		fs.set_capacity(fs.used() + 3000);
		fs.short_writes(97);
		std::mt19937_64 r(44);
		operation op = add("Qa", "x");
		op.doc.stored = random_bytes(r, 10000);
		CHECK(ix.apply(tx({op}), {}).result == verdict::accepted);
		std::uint64_t capacity = fs.used() + 3000;
		int attempts = 0;
		bool committed = false;
		for (; attempts <= 30 && !committed; ++attempts) {
			try {
				ix.commit();
				committed = true;
			} catch (const std::system_error&) {
				fs.set_capacity(capacity += 1000);
			}
		}
		CHECK(committed && attempts <= 12);
		ix.close();
	}
	// The same merges with an obsolete segment queued: the drain inside admission keeps the
	// merge's reservation, and counts the freed bytes once their removal is durable
	// (review L5, L8), so the disk never refuses.
	// The drain frees the queued file's bytes, so the same threshold sits that much lower.
	for (std::uint64_t queued : {20000u, 50000u, 300000u}) {
		merge_rooms(keyed, distant, queued < 95000 ? 95000 - queued : 0, queued < 107000 ? 117000 - queued : 10000, 500, queued);
	}
	// ENOSPC strikes mid-file under short writes: the partial file is removed, and the same
	// commit succeeds once space returns.
	std::size_t mid_file = 0;
	for (std::uint64_t room = 0; room < 3000; room += 211) {
		fl::filesystem fs;
		fl::io io(fs);
		fs.short_writes(97);
		auto ix = kv_index::create(io, keyed, uuid);
		operation big = add("Qb", "b");
		std::mt19937_64 r(room);
		big.doc.stored = random_bytes(r, 2500);  // incompressible
		ix.apply(tx({big, add("Qc", "c")}), {});
		fs.set_capacity(fs.used() + room);
		try {
			ix.commit();
		} catch (const std::system_error& e) {
			CHECK(e.code().value() == ENOSPC);
			++mid_file;
			// The partial file is gone: every segment file left is whole.
			for (const auto& name : fs.list()) {
				if (name.starts_with("seg-")) { CHECK(!throws([&] { (void)strata::format::decode_footer(fs.view(name)); })); }
			}
			fs.set_capacity(~std::uint64_t(0));
			ix.commit();
		}
		ix.close();
		ix = kv_index::open(io, keyed);
		CHECK(contents(ix).size() == 2);
	}
	CHECK(mid_file > 3);
	// ENOSPC at every point of a commit's files (segment, live docs, metadata, manifest):
	// the commit fails without fencing, and succeeds as a reference commit does once space
	// returns.
	{
		auto run = [&](fl::filesystem& fs, fl::io& io, std::optional<std::uint64_t> room) {
			auto ix = kv_index::create(io, keyed, uuid);
			ix.apply(tx({add("Qa", "a"), add("Qb", "b"), add("Qc", "c")}), {});
			ix.commit();
			operation big = add("Qd", "d");
			big.doc.stored = kept(std::string(1500, 'd'));
			transaction t = tx({erase("Qa"), replace("Qb", "b2"), big});
			operation meta;
			meta.type = operation::set_meta;
			meta.meta_key = "m";
			meta.meta_value = kept(std::string(1500, 'm'));
			t.ops.push_back(meta);
			CHECK(ix.apply(t, {}).result == verdict::accepted);
			bool failed = false;
			if (room) { fs.set_capacity(fs.used() + *room); }
			try {
				ix.commit();
			} catch (const std::system_error& e) {
				CHECK(e.code().value() == ENOSPC);
				failed = true;
				fs.set_capacity(~std::uint64_t(0));
				ix.commit();
			}
			return std::pair{failed, std::move(ix)};
		};
		fl::filesystem ref_fs;
		fl::io ref_io(ref_fs);
		auto [_, ref] = run(ref_fs, ref_io, std::nullopt);
		const auto want = contents(ref);
		const auto digest = ref.digest();
		std::size_t failed = 0;
		for (std::uint64_t room = 0; room < 6000; room += 97) {
			fl::filesystem fs;
			fl::io io(fs);
			auto [f, ix] = run(fs, io, room);
			failed += f;
			CHECK(contents(ix) == want && ix.digest() == digest && ix.metadata().at("m").size() == 1500);
			ix.close();
			ix = kv_index::open(io, keyed);
			CHECK(contents(ix) == want && ix.digest() == digest && ix.metadata().at("m").size() == 1500);
		}
		CHECK(failed > 20);
	}
	// install holds a checkpoint to what an open holds its head to: a checkpoint whose
	// files disagree with their entries, or that cannot be read, is refused before the
	// target changes, and the target stays unfenced.
	{
		auto build_source = [&](fl::filesystem& fs, fl::io& io) {
			auto ix = kv_index::create(io, keyed, uuid);
			for (int i = 0; i < 10; ++i) { ix.apply(tx({add("Q" + std::to_string(i), "s" + std::to_string(i))}), {}); }
			ix.refresh();
			for (int i = 10; i < 20; ++i) { ix.apply(tx({add("Q" + std::to_string(i), "s" + std::to_string(i))}), {}); }
			ix.apply(tx({erase("Q3"), erase("Q12")}), {});
			operation meta;
			meta.type = operation::set_meta;
			meta.meta_key = "m";
			meta.meta_value = "v";
			ix.apply(tx({meta}), {});
			const std::uint64_t cp = ix.checkpoint();
			(void)fs;
			return std::pair{std::move(ix), cp};
		};
		auto rewrite = [](fl::io& io, const std::string& name, const std::string& bytes) {
			io.remove(name);
			auto f = io.create_exclusive(name);
			f->write_at(0, bytes);
			f->sync();
		};
		// The checkpoint's state as its log replays it, written back as a fresh log at its generation.
		auto state_of = [](fl::io& io, std::uint64_t g) { return strata::index_detail::read_state(io, g); };
		auto reseal = [&](fl::io& io, strata::files::log_state s, std::uint64_t g) {
			strata::files::recount(s);
			rewrite(io, strata::index_detail::manifest_name(g), strata::files::frame_snapshot(s));
		};
		// One damage per case, applied to the source; the target must refuse it unchanged.
		const std::function<void(fl::filesystem&, fl::io&, std::uint64_t)> damages[] = {
			[&](fl::filesystem&, fl::io& io, std::uint64_t g) {  // deleted ordinals past their segment's document count
				auto m = state_of(io, g);
				for (auto& [id, r] : m.segments) {
					if (r.deleted.empty()) { continue; }
					auto deleted = r.deleted.ordinals();
					deleted.push_back(4000);
					r.deleted = strata::files::log_deleted::of(deleted, 4096);
					m.doc_count += 4096 - r.doc_count;
					m.live_count -= r.live_count;
					r.doc_count = 4096;
					r.live_count = 4096 - deleted.size();
					m.live_count += r.live_count;
				}
				reseal(io, m, g);
			},
			[&](fl::filesystem&, fl::io& io, std::uint64_t g) {  // a live count unlike its deleted set, totals in step
				auto m = state_of(io, g);
				for (auto& [id, r] : m.segments) {
					if (!r.deleted.empty()) {
						--r.live_count;
						--m.live_count;
					}
				}
				reseal(io, m, g);
			},
			[&](fl::filesystem&, fl::io& io, std::uint64_t g) {  // a flipped byte in the snapshot
				const auto name = strata::index_detail::manifest_name(g);
				reseal(io, state_of(io, g), g);
				std::string bytes = strata::index_detail::read_all(*io.open_existing(name));
				bytes[bytes.size() / 3] ^= 1;
				rewrite(io, name, bytes);
			},
			[&](fl::filesystem&, fl::io& io, std::uint64_t g) {  // a snapshot under another generation's name
				auto m = state_of(io, g);
				m.generation = g + 5;
				reseal(io, m, g);
			},
			[&](fl::filesystem&, fl::io& io, std::uint64_t g) {  // a segment's document count unlike its file, the entry consistent
				auto m = state_of(io, g);
				auto& r = m.segments.begin()->second;
				++r.doc_count;
				++r.live_count;
				++m.doc_count;
				++m.live_count;
				reseal(io, m, g);
			},
			[&](fl::filesystem& fs, fl::io& io, std::uint64_t g) {  // a damaged stored region
				const auto name = strata::index_detail::segment_name(state_of(io, g).segments.begin()->first);
				std::string bytes(fs.view(name));
				for (const auto& e : strata::format::decode_toc(bytes, strata::format::decode_footer(bytes))) {
					if (e.kind == strata::format::section::stored) { bytes[e.offset + e.length / 2] ^= 1; }
				}
				rewrite(io, name, bytes);
			},
			[&](fl::filesystem&, fl::io& io, std::uint64_t g) {  // a file missing from the source
				io.remove(strata::index_detail::segment_name(state_of(io, g).segments.begin()->first));
			},
		};
		for (const auto& damage : damages) {
			fl::filesystem sfs, tfs;
			fl::io sio(sfs), tio(tfs);
			auto [source, cp] = build_source(sfs, sio);
			auto target = kv_index::create(tio, keyed, uuid);
			target.apply(tx({add("Qt", "t")}), {});
			target.commit();
			const auto before = target.digest();
			const auto generation = target.manifest().generation;
			damage(sfs, sio, cp);
			bool refused = false;
			try {
				target.install(sio, cp);
			} catch (const strata::corrupt_index&) {
				refused = true;
			} catch (const strata::corrupt_segment&) {
				refused = true;
			}
			CHECK(refused && target.digest() == before && target.manifest().generation == generation);
			CHECK(target.apply(tx({add("Qu", "u")}), {}).result == verdict::accepted);  // not fenced
			target.commit();
			target.close();
			target = kv_index::open(tio, keyed);
			CHECK(contents(target).size() == 2);
		}
		// The same checkpoint, undamaged, installs and reopens.
		fl::filesystem sfs, tfs;
		fl::io sio(sfs), tio(tfs);
		auto [source, cp] = build_source(sfs, sio);
		auto target = kv_index::create(tio, keyed, uuid);
		target.install(sio, cp);
		CHECK(target.digest() == source.digest() && target.metadata().at("m") == "v");
		target.close();
		target = kv_index::open(tio, keyed);
		CHECK(target.digest() == source.digest());
	}
	// install's admission covers its commit's metadata file and manifest: on a disk of the
	// budget's size, an install completes or admission refuses it; the disk never does.
	{
		fl::filesystem sfs;
		fl::io sio(sfs);
		auto source = kv_index::create(sio, keyed, uuid);
		for (int s = 0; s < 3; ++s) {
			std::vector<operation> ops;
			for (int i = 0; i < 20; ++i) { ops.push_back(add("Q" + std::to_string(s * 20 + i), "x")); }
			source.apply(tx(ops), {});
			source.refresh();
		}
		source.apply(tx({erase("Q5")}), {});
		for (int k = 0; k < 32; ++k) {
			operation m;
			m.type = operation::set_meta;
			m.meta_key = kept("schema" + std::to_string(k));
			m.meta_value = kept(std::string(1024, char('a' + k % 26)));
			source.apply(tx({m}), {});
		}
		const std::uint64_t cp = source.checkpoint();
		std::uint64_t copy = 0;
		for (const auto& [id, r] : source.manifest().segments) { copy += r.size; }
		std::size_t installed = 0, refused = 0;
		for (std::uint64_t slack = 0; slack <= 48000; slack += 1000) {
			std::uint64_t capacity;
			{
				fl::filesystem fs;
				fl::io io(fs);
				byte_budget big(1ull << 40);
				auto o = keyed;
				o.storage = &big;
				auto t = kv_index::create(io, o, uuid);
				t.apply(tx({add("Qt", "t")}), {});
				t.commit();
				capacity = big.used() + copy + slack;
			}
			fl::filesystem tfs(capacity);
			fl::io tio(tfs);
			byte_budget storage(capacity);
			auto o = keyed;
			o.storage = &storage;
			auto target = kv_index::create(tio, o, uuid);
			target.apply(tx({add("Qt", "t")}), {});
			target.commit();
			try {
				target.install(sio, cp);
				CHECK(target.digest() == source.digest());
				++installed;
			} catch (const std::system_error& e) {
				CHECK(std::string(e.what()).find("no storage reserved") != std::string::npos);  // admission, not the disk
				++refused;
			}
			target.close();
		}
		CHECK(installed > 0 && refused > 0);
	}
	// Retention keeps the current manifest and two predecessors; orphans leave at open.
	{
		const auto keyed_default = keyed;  // this block recovers from a predecessor
		const kv_index::options keyed = [&] { auto o = keyed_default; o.retained_predecessors = 2; return o; }();
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, keyed, uuid);
		for (int i = 0; i < 6; ++i) {
			ix.apply(tx({add("Q" + std::to_string(i), "x")}), {});
			ix.commit();
		}
		ix.reclaim(UINT64_MAX);
		std::size_t manifests = 0;
		for (const auto& n : fs.list()) { manifests += n.starts_with("manifest-"); }
		CHECK(manifests == 1);  // the predecessors are edits of the head's log
		io.create_exclusive("seg-999.sx")->write_at(0, "orphan");
		io.create_exclusive("manifest-1.tmp");
		ix.close();
		ix = kv_index(kv_index::open(io, keyed));
		for (const auto& n : fs.list()) { CHECK(n != "manifest-1.tmp"); }  // the open removes temporaries
		ix.reclaim();  // and leaves orphans to retention (D6.6)
		for (const auto& n : fs.list()) { CHECK(n != "seg-999.sx"); }
		CHECK(contents(ix).size() == 6);
		// recover --to an older retained manifest commits its content as a newer
		// generation, so the rollback holds when the index reopens.
		const std::uint64_t current = ix.manifest().generation;
		ix.close();
		ix = kv_index(kv_index::open(io, keyed, current - 2));
		CHECK(contents(ix).size() == 4 && ix.manifest().generation > current);
		ix.close();
		ix = kv_index(kv_index::open(io, keyed));
		CHECK(contents(ix).size() == 4);
	}
	// A missing or changed file fails the open and changes nothing.
	{
		fl::filesystem fs;
		fl::io io(fs);
		{
			auto ix = kv_index::create(io, keyed, uuid);
			ix.apply(tx({add("Qa", "a")}), {});
			ix.commit();
		}
		const auto names = fs.list();
		std::string seg;
		for (const auto& n : names) {
			if (n.starts_with("seg-")) { seg = n; }
		}
		const std::string kept(fs.view(seg));
		io.remove(seg);
		CHECK(throws([&] { kv_index::open(io, keyed); }));
		CHECK(fs.list().size() == names.size() - 1);
		auto f = io.create_exclusive(seg);
		std::string changed = kept;
		changed[changed.size() - 30] ^= 1;  // in the footer the manifest's CRC covers
		f->write_at(0, changed);
		auto eager = keyed;
		eager.eager_segments = true;  // a lazy open checks a segment's content at its first map (cold-tier D11)
		CHECK(throws([&] { kv_index::open(io, eager); }));
	}
	// The memory budget: permits draw and return bytes; two indexes sharing a small budget
	// stay within it plus one transaction, flush into several segments, and reach the same
	// digest as unbudgeted runs.
	{
		byte_budget b(1000);
		auto p = b.open();
		CHECK(p.try_grow(600) && b.used() == 600);
		CHECK(!p.try_grow(500) && b.used() == 600);  // refused, nothing drawn
		p.grow(500);                                  // forced: allocated memory is real
		CHECK(b.used() == 1100 && b.pressure());
		p.shrink(700);
		CHECK(b.used() == 400 && !b.pressure());
		{
			auto q = std::move(p);
			CHECK(b.used() == 400 && q.bytes() == 400 && p.bytes() == 0);
		}
		CHECK(b.used() == 0);  // the moved-to permit settled when it ended
	}
	{
		byte_budget budget(128 * 1024);
		kv_index::options opts = keyed;
		opts.budget = &budget;
		fl::filesystem fa, fb, fc, fd;
		fl::io ia(fa), ib(fb), ic(fc), id(fd);
		auto a = kv_index::create(ia, opts, uuid), b = kv_index::create(ib, opts, uuid);
		auto ra = kv_index::create(ic, keyed, uuid), rb = kv_index::create(id, keyed, uuid);  // unbudgeted
		std::mt19937_64 r(4);
		std::uint64_t worst = 0, largest = 0;
		for (int i = 0; i < 16000; ++i) {  // enough to flush several times at the records' real size
			const std::string key = "Q" + std::to_string(r() % 3000);
			const auto t = tx({replace(key, "body" + std::to_string(r() % 50))});
			auto& ix = i % 2 ? a : b;
			auto& ref = i % 2 ? ra : rb;
			const auto before = budget.used();
			ix.apply(t, {});
			ref.apply(t, {});
			largest = std::max(largest, budget.used() > before ? budget.used() - before : 0);
			worst = std::max(worst, budget.used());
		}
		CHECK(worst <= budget.capacity() + largest);
		CHECK(a.segments().size() > 2 && b.segments().size() > 2);
		CHECK(a.digest() == ra.digest() && b.digest() == rb.digest());
		a.commit();
		b.commit();
		CHECK(budget.used() == 0);  // committed buffers return their bytes
	}
	// The flush's memory (D17): a writer charges its buffers to one permit per run, past the
	// capacity if it must, and writes the same bytes as an uncharged one.
	{
		flush_charge none;
		none.grow(1 << 20);
		CHECK(!none && none.bytes() == 0);
		byte_budget tiny(4096);
		flush_charge c(&tiny);
		basic_segment_writer<document_layout> w, plain;
		w.memory = &c;
		std::uint64_t total = 0;
		for (std::uint32_t i = 0; i < 3000; ++i) {
			char k[16];
			std::snprintf(k, sizeof k, "Q%05u", unsigned(i));  // in key order, as the document layout's segments are
			const std::string key = k, stored = "stored " + std::to_string(i * 7919) + std::string(i % 97, 's');
			const doc_fields f{i + 1, 1, key};
			document d;
			d.stored = stored;
			w.add(f, d, false);
			plain.add(f, d, false);
			total += stored.size();
		}
		CHECK(tiny.used() == c.bytes() && c.bytes() >= c.held() && c.held() >= total);  // the stored records and the keys held
		const std::uint64_t buffers = c.held();
		const std::string bytes = w.flush({}), same = plain.flush({});
		CHECK(bytes == same);
		CHECK(c.held() >= buffers + bytes.size() && tiny.used() == c.bytes() && tiny.used() > tiny.capacity() && tiny.pressure());
		c.settle();
		CHECK(tiny.used() == 0 && !tiny.pressure() && tiny.peak() >= buffers + bytes.size());
	}
	// In an index, each run's charge draws above the buffer's own bytes during the flush and
	// settles when its segment is published, on one thread or four; segments are the bytes
	// an unbudgeted index writes for the same input.
	{
		auto rich = [](int i) {
			std::string body = "body " + std::to_string(i * 7919);
			for (int j = 0; j < 100; ++j) { body += " field" + std::to_string((i + 37 * j) % 1000); }
			return replace("Q" + std::to_string(i), body);
		};
		auto seg_files = [](const fl::filesystem& fs) {
			std::map<std::string, std::string> out;
			for (const auto& n : fs.list()) {
				if (n.starts_with("seg-")) { out[n] = std::string(fs.view(n)); }
			}
			return out;
		};
		for (std::size_t threads : {std::size_t(1), std::size_t(4)}) {
			byte_budget budget(1ull << 40);
			kv_index::options opts = keyed, plain = keyed;
			opts.identity_seed = plain.identity_seed = 13;  // the files compare byte for byte (F13-R41)
			opts.budget = &budget;
			opts.flush_threads = plain.flush_threads = threads;
			opts.flush_min_docs = plain.flush_min_docs = 500;
			fl::filesystem fa, fb;
			fl::io ia(fa), ib(fb);
			auto a = kv_index::create(ia, opts, uuid), ref = kv_index::create(ib, plain, uuid);
			for (int i = 0; i < 6000; ++i) {
				CHECK(a.apply(tx({rich(i)}), {}).result == verdict::accepted);
				ref.apply(tx({rich(i)}), {});
			}
			const std::uint64_t buffered = budget.used(), before = budget.peak();
			CHECK(buffered > 0 && a.segments().empty());
			a.refresh();
			ref.refresh();
			CHECK(a.segments().size() == threads);
			if (threads == 1) {
				// The buffer is the writer: its segment's bytes drew on top of it.
				std::uint64_t bytes = 0;
				for (const auto& [_, f] : seg_files(fa)) { bytes += f.size(); }
				CHECK(budget.peak() > before && budget.peak() >= buffered + bytes);
			} else {
				// At least one run's builders and output drew on top of the buffer.
				CHECK(budget.peak() > before && budget.peak() >= buffered + 4096);
			}
			CHECK(budget.used() == 0);  // every run's permit and the buffer's settled
			CHECK(a.digest() == ref.digest() && contents(a) == contents(ref));
			const auto files = seg_files(fa);
			CHECK(files.size() == threads && files == seg_files(fb));
		}
		// A budget smaller than any flush: every transaction flushes, each flush draws past
		// the capacity and completes, and the content is what an unbudgeted index holds.
		byte_budget tiny(1024);
		kv_index::options opts = keyed;
		opts.budget = &tiny;
		fl::filesystem fa, fb;
		fl::io ia(fa), ib(fb);
		auto a = kv_index::create(ia, opts, uuid), ref = kv_index::create(ib, keyed, uuid);
		for (int i = 0; i < 200; ++i) {
			CHECK(a.apply(tx({rich(i)}), {}).result == verdict::accepted);
			ref.apply(tx({rich(i)}), {});
		}
		a.refresh();
		ref.refresh();
		CHECK(a.segments().size() > 100 && tiny.peak() > tiny.capacity());
		CHECK(tiny.used() == 0 && !tiny.pressure());
		CHECK(a.digest() == ref.digest() && contents(a) == contents(ref));
	}
	// The offline check: a healthy index passes and reports what it read; a byte changed
	// inside a section (which opening the index does not read) fails it.
	{
		fl::filesystem fs;
		fl::io io(fs);
		std::string seg_name;
		{
			auto ix = kv_index::create(io, keyed, uuid);
			for (int i = 0; i < 400; ++i) { ix.apply(tx({replace("Q" + std::to_string(i % 150), "w" + std::to_string(i % 17))}), {}); }
			ix.commit();
			const auto r = ix.check();
			CHECK(r.segments == 1 && r.documents == 150 && r.keys == 150 && r.stored_bytes > 0 && r.deleted == 0);
			// Deleted documents are counted, not skipped.
			for (int i = 0; i < 10; ++i) { ix.apply(tx({erase("Q" + std::to_string(i))}), {}); }
			ix.commit();
			const auto d = ix.check();
			CHECK(d.documents == 150 && d.deleted == 10 && d.keys == r.keys && d.stored_bytes == r.stored_bytes);
			for (const auto& n : fs.list()) {
				if (n.starts_with("seg-") && n.ends_with(".sx")) { seg_name = n; }
			}
		}
		const std::string bytes(fs.view(seg_name));
		auto f = io.open_existing(seg_name);
		std::string changed = bytes;
		// The middle of the largest section the reader verifies on first read.
		std::uint64_t at = 0, longest = 0;
		for (const auto& e : strata::format::decode_toc(bytes, strata::format::decode_footer(bytes))) {
			const bool lazy = e.kind == strata::format::section::stored;
			if (lazy && e.length > longest) {
				longest = e.length;
				at = e.offset + e.length / 2;
			}
		}
		CHECK(longest > 0);
		changed[at] = char(changed[at] ^ 0x10);
		f->write_at(0, changed);
		f->sync();
		auto ix = kv_index::open(io, keyed);
		CHECK(throws([&] { ix.check(); }));
	}
	// With auto_merge, a commit merges what its flush adds, so an index driven only by
	// commits stays within the policy's tiers and its run cap: each one-key segment is a run
	// (D9), and past max_runs adjacent runs merge.
	for (const std::size_t cap : {std::size_t(64), std::size_t(8)}) {
		fl::filesystem fs;
		fl::io io(fs);
		auto o = keyed;
		o.auto_merge = true;
		o.policy.max_runs = cap;
		auto ix = kv_index::create(io, o, uuid);
		for (int i = 0; i < 40; ++i) {
			CHECK(ix.apply(tx({add("Q" + std::to_string(i), "body")}), {}).result == verdict::accepted);
			ix.commit();
		}
		// Under the cap all 40 one-key segments stay; at 8 the merged runs' spans take later keys
		// ("Q10" sorts inside "Q0".."Q7"), whose segments then merge in the tiers.
		CHECK((cap == 64 ? ix.segments().size() == 40 : ix.segments().size() < 20) && contents(ix).size() == 40);
	}
	// The run cap is the layout's: run_cap for the document layout, whose gets probe one run; none
	// for a layout on the default segment policy (the search layout's, whose queries visit every
	// segment); an explicit max_runs overrides either.
	{
		using narrow_index = basic_index<layout<keys_plugin>>;
		static_assert(segment_policy<document_layout>::max_runs == merge_policy::run_cap && segment_policy<layout<keys_plugin>>::max_runs == 0);
		CHECK(kv_index::options{}.policy.max_runs == 64 && narrow_index::options{}.policy.max_runs == 0);
		// Loaded in key order, one key a commit: the document layout keeps 40 runs, the other
		// merges by the tiers.
		const auto load = [&](auto ix) {
			using index_t = decltype(ix);
			for (int i = 0; i < 40; ++i) {
				typename index_t::transaction t;
				t.ops.emplace_back();
				t.ops.back().type = index_t::operation::add;
				char k[8];
				std::snprintf(k, sizeof k, "Q%02d", i);
				t.ops.back().doc.key = k;
				CHECK(ix.apply(t, {}).result == verdict::accepted);
				ix.commit();
			}
			return ix.segments().size();
		};
		fl::filesystem fs;
		fl::io io(fs);
		auto o = keyed;
		o.auto_merge = true;
		CHECK(load(kv_index::create(io, o, uuid)) == 40);
		fl::filesystem nfs;
		fl::io nio(nfs);
		narrow_index::options n;
		n.keyed = true;
		n.auto_merge = true;
		CHECK(load(narrow_index::create(nio, n, uuid)) < 20);
		n.policy.max_runs = 64;
		fl::filesystem rfs;
		fl::io rio(rfs);
		CHECK(load(narrow_index::create(rio, n, uuid)) == 40);
	}
	// Reclamation: a segment whose documents are all deleted leaves at the commit without a
	// merge, and obsolete files leave reclaim_step bytes at a time, about reclaim_slice per
	// commit; power lost at any point of it leaves the commit's content and no file that
	// the next open does not reclaim.
	{
		auto o = keyed;
		o.retained_predecessors = 0;
		o.reclaim_step = 4096;
		o.reclaim_slice = 8192;
		std::mt19937_64 r(11);
		auto big = [&](const std::string& key) {
			operation op = add(key, "body");
			op.doc.stored = random_bytes(r, 40000);
			return op;
		};
		auto ids = [](const kv_index& ix) {
			std::set<std::uint64_t> out;
			for (const auto& v : ix.segments()) { out.insert(v.id); }
			return out;
		};
		// Builds a committed index with a big segment (Q0, Q1) and a small one (Q2), then
		// deletes Q0 and Q1; returns the big segment's file name and size.
		auto setup = [&](fl::io& io, kv_index& ix) {
			CHECK(ix.apply(tx({big("Q0"), big("Q1")}), {}).result == verdict::accepted);
			ix.refresh();
			const auto first = ids(ix);
			CHECK(ix.apply(tx({add("Q2", "kept")}), {}).result == verdict::accepted);
			ix.commit();
			const std::string dead = "seg-" + std::to_string(*first.begin()) + ".sx";
			const std::uint64_t size = io.open_existing(dead)->size();
			CHECK(ix.apply(tx({erase("Q0"), erase("Q1")}), {}).result == verdict::accepted);
			return std::pair{dead, size};
		};
		{
			fl::filesystem fs;
			fl::io io(fs);
			auto ix = kv_index::create(io, o, uuid);
			const auto [dead, size] = setup(io, ix);
			CHECK(size > 80000);
			const auto kept = ids(ix);
			ix.commit();
			std::set<std::uint64_t> left = ids(ix);
			CHECK(left.size() == 1 && kept.count(*left.begin()));  // dropped, nothing merged
			CHECK(contents(ix).size() == 1);
			CHECK(ix.reclaim_pending() == 1 && io.open_existing(dead)->size() == size - 8192);
			CHECK(ix.reclaim(4096) == 4096 && io.open_existing(dead)->size() == size - 12288);
			ix.reclaim();
			CHECK(ix.reclaim_pending() == 0 && throws([&] { io.open_existing(dead); }));
		}
		// Admission drains queued files when space is short.
		{
			fl::filesystem fs;
			fl::io io(fs);
			strata::byte_budget storage(1 << 30);
			auto so = o;
			so.storage = &storage;
			so.reclaim_slice = 0;
			auto ix = kv_index::create(io, so, uuid);
			const auto [dead, size] = setup(io, ix);
			ix.commit();
			CHECK(ix.reclaim_pending() == 1);
			strata::byte_budget tight(storage.used() - size / 2);  // holds what is live, not the queued file
			ix.close();
			so.storage = &tight;
			ix = kv_index::open(io, so);
			CHECK(ix.reclaim_pending() == 0);  // the open's retention waits for the drain (D6.6)
			CHECK(ix.apply(tx({add("Q5", "new")}), {}).result == verdict::accepted);
			CHECK(ix.reclaim_pending() == 0 && throws([&] { io.open_existing(dead); }));
			ix.close();
		}
		// Power lost after every mutation of the commit and its reclamation.
		std::uint64_t points = 0;
		{
			fl::filesystem fs;
			fl::io io(fs);
			auto ix = kv_index::create(io, o, uuid);
			setup(io, ix);
			const auto from = fs.mutations();
			ix.commit();
			ix.reclaim();
			points = fs.mutations() - from;
		}
		CHECK(points > 20);
		for (std::uint64_t n = 0; n < points; ++n) {
			fl::filesystem fs;
			fl::io io(fs);
			std::map<std::uint64_t, std::pair<std::uint64_t, std::string>> before, after;
			{
				auto ix = kv_index::create(io, o, uuid);
				setup(io, ix);
				before = contents(ix);  // the deletes are applied, not committed
				fs.power_off_after(n);
				try {
					ix.commit();
					ix.reclaim();
				} catch (const std::exception&) {
				}
			}
			fs.crash(n);
			auto ix = kv_index::open(io, o);
			const auto now = contents(ix);
			CHECK(now.size() == 3 || now == before);
			ix.reclaim();
			ix.commit();
			std::set<std::string> named;
			for (const auto& f : fs.list()) {
				if (f.starts_with("manifest-")) { named.insert(f); }
			}
			std::size_t data = 0;
			for (const auto& f : fs.list()) { data += !named.count(f); }
			CHECK(data == ix.segments().size());  // each segment beside the logs
			if (failures) {
				std::fprintf(stderr, "  power lost after mutation %llu of %llu\n", (unsigned long long)n, (unsigned long long)points);
				break;
			}
		}
		std::printf("  reclamation: %llu crash points\n", (unsigned long long)points);
	}
	// Retention removes nothing in a round where a kept generation's log cannot be read: a
	// transient EIO or EMFILE on a pinned checkpoint's log during the open's round leaves the
	// checkpoint whole and the open whole, and a later round reclaims what is obsolete.
	for (int error : {EIO, EMFILE}) {
		fl::filesystem fs;
		fl::io io(fs);
		std::uint64_t pinned, digest;
		{
			auto ix = kv_index::create(io, keyed, uuid);
			ix.apply(tx({add("Qa", "a"), add("Qb", "b")}), {});
			pinned = ix.checkpoint();
			digest = ix.digest();
			ix.apply(tx({erase("Qa"), add("Qc", "c")}), {});
			ix.force_merge(1);
			for (int i = 0; i < 4; ++i) { ix.commit(); }
		}
		const std::string name = strata::index_detail::manifest_name(*strata::index_detail::log_holding(io, pinned));
		auto on_disk = [&] {
			const auto names = fs.list();
			return std::find(names.begin(), names.end(), name) != names.end();
		};
		flaky_io f(io);
		f.arm(name, 4, error);  // the open's retention read of the pinned generation, after its size, replay and log handle
		auto ix = kv_index::open(f, keyed);
		CHECK(ix.manifest().pins == std::vector<std::uint64_t>{pinned});
		CHECK(f.fired() && on_disk() && ix.retention_blocked() == pinned);
		ix.apply(tx({add("Qd", "d")}), {});
		ix.commit();
		ix.apply(tx({add("Qe", "e")}), {});
		ix.commit();  // reads it, and reclaims what no kept generation names
		ix.reclaim(UINT64_MAX);
		std::uint64_t manifests = 0;
		for (const auto& n : fs.list()) {
			if (auto p = strata::index_detail::parse_name(n); p && p->type == strata::index_detail::parsed_name::manifest) { ++manifests; }
		}
		const bool head_log = name == strata::index_detail::manifest_name(*strata::index_detail::log_holding(io));
		CHECK(on_disk() && !ix.retention_blocked() && manifests == (head_log ? 1u : 2u) && ix.reclaim_pending() == 0);
		fl::filesystem tfs;
		fl::io tio(tfs);
		auto target = kv_index::create(tio, keyed, uuid);
		target.install(io, pinned);
		CHECK(target.digest() == digest);
	}
	// Condition 15: only an EIO that survives the retry reads as damage; a lack of file
	// descriptors or memory, or a refused permission, stays what it is.
	for (int error : {EMFILE, ENFILE, ENOMEM, EACCES, EIO}) {
		fl::filesystem fs;
		fl::io io(fs);
		std::string segment;
		{
			auto ix = kv_index::create(io, keyed, uuid);
			ix.apply(tx({add("Qa", "a")}), {});
			ix.commit();
			segment = strata::index_detail::segment_name(ix.segments().at(0).id);
		}
		flaky_io f(io);
		f.arm(segment, 2, error, 2);  // the open's size check passes; both loading reads fail
		std::string first = "none";  // the open's size check itself fails twice (condition 15)
		{
			flaky_io g(io);
			g.arm(segment, 1, error, 2);
			try {
				kv_index::open(g, keyed);
			} catch (const strata::corrupt_index&) {
				first = "corrupt";
			} catch (const std::system_error& e) {
				first = e.code().value() == error ? "itself" : "another error";
			}
		}
		CHECK(first == (error == EIO ? "corrupt" : "itself"));
		std::string what = "none";
		auto eager = keyed;
		eager.eager_segments = true;  // the loading reads are an eager open's
		try {
			kv_index::open(f, eager);
		} catch (const strata::corrupt_index&) {
			what = "corrupt";
		} catch (const std::system_error& e) {
			what = e.code().value() == error ? "itself" : "another error";
		}
		CHECK(what == (error == EIO ? "corrupt" : "itself"));
	}
	// A kept generation that never reads (a damaged pinned checkpoint in an older log) stops
	// retention, which the index reports; releasing the pin resumes it (condition 13).
	{
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, keyed, uuid);
		ix.apply(tx({add("Qa", "a")}), {});
		const std::uint64_t pinned = ix.checkpoint();
		ix.close();
		const auto name = strata::index_detail::manifest_name(*strata::index_detail::log_holding(io, pinned));
		const std::uint64_t size = fs.view(name).size();
		tear(io, name);  // the reopen owes a rollover: later commits go to a newer log
		ix = kv_index::open(io, keyed);
		ix.apply(tx({replace("Qa", "a-")}), {});
		ix.commit();
		CHECK(strata::index_detail::manifest_name(*strata::index_detail::log_holding(io)) != name);
		std::string bytes(fs.view(name));
		bytes[size / 2] ^= 1;
		io.remove(name);
		{
			auto f = io.create_exclusive(name);
			strata::index_detail::write_all(*f, bytes);
			f->sync();
		}
		io.sync_directory();
		ix.close();
		ix = kv_index::open(io, keyed);  // a fresh index reads the damaged log at its first commit
		auto strata_files = [&] {
			std::size_t n = 0;
			for (const auto& f : fs.list()) { n += strata::index_detail::parse_name(f).has_value(); }
			return n;
		};
		for (int i = 0; i < 30; ++i) {
			ix.apply(tx({replace("Qa", "a" + std::to_string(i))}), {});
			ix.commit();
		}
		CHECK(ix.retention_blocked() == pinned && strata_files() > 30);
		ix.release(pinned);
		ix.commit();
		ix.reclaim(UINT64_MAX);
		CHECK(!ix.retention_blocked() && strata_files() < 12);
	}
	// A head that pins a checkpoint whose log retention already removed (recover --to a
	// generation from before the release): retention skips it and keeps reclaiming
	// (condition 14).
	{
		const auto keyed_default = keyed;  // this block recovers from a predecessor
		const kv_index::options keyed = [&] { auto o = keyed_default; o.retained_predecessors = 2; return o; }();
		fl::filesystem fs;
		fl::io io(fs);
		std::uint64_t listing;
		{
			auto ix = kv_index::create(io, keyed, uuid);
			ix.apply(tx({add("Qa", "a")}), {});
			const std::uint64_t pinned = ix.checkpoint();
			ix.close();
			const auto pinned_log = strata::index_detail::manifest_name(*strata::index_detail::log_holding(io, pinned));
			tear(io, pinned_log);  // later commits go to a newer log
			ix = kv_index::open(io, keyed);
			for (int i = 0; i < 4; ++i) {
				ix.apply(tx({replace("Qa", "b" + std::to_string(i))}), {});
				ix.commit();
			}
			listing = ix.manifest().generation;  // a retained predecessor that still lists the pin
			ix.release(pinned);
			ix.commit();
			ix.reclaim(UINT64_MAX);
			CHECK(strata::index_detail::read_state(io, listing).pins == std::vector<std::uint64_t>{pinned});
			for (const auto& n : fs.list()) { CHECK(n != pinned_log); }
		}
		auto ix = kv_index::open(io, keyed, listing);
		for (int i = 0; i < 50; ++i) {
			ix.apply(tx({replace("Qa", "c" + std::to_string(i))}), {});
			ix.commit();
		}
		ix.reclaim(UINT64_MAX);
		std::size_t n = 0;
		for (const auto& f : fs.list()) { n += strata::index_detail::parse_name(f).has_value(); }
		CHECK(!ix.retention_blocked() && n < 20);
	}
	// A merge whose admission drains through a failing truncate or unlink is not fenced; the
	// file stays queued (condition 14, condition 10's merge half).
	for (fl::op kind : {fl::op::truncate, fl::op::remove}) {
		fl::filesystem fs;
		fl::io io(fs);
		byte_budget storage(1ull << 40);
		kv_index::options o = keyed;
		o.storage = &storage;
		o.reclaim_slice = 0;
		o.reclaim_step = 4096;
		o.retained_predecessors = 0;
		std::mt19937_64 r(14);
		auto ix = kv_index::create(io, o, uuid);
		operation big = add("Qold", "x");
		big.doc.stored = random_bytes(r, 40000);
		ix.apply(tx({big}), {});
		ix.commit();
		ix.apply(tx({erase("Qold")}), {});
		ix.commit();
		for (int s = 0; s < 2; ++s) {
			std::vector<operation> ops;
			for (int i = 0; i < 20; ++i) { ops.push_back(add("Q" + std::to_string(s * 20 + i), "y")); }
			ix.apply(tx(ops), {});
			ix.refresh();
		}
		ix.commit();
		CHECK(ix.reclaim_pending() == 1);
		std::vector<std::uint64_t> ids;
		for (const auto& v : ix.segments()) { ids.push_back(v.id); }
		byte_budget tight(storage.used() + 1000);  // the merge needs the drain
		ix.close();
		o.storage = &tight;
		fs.add_fault({kind, 1, EIO, false});
		ix = kv_index::open(io, o);
		fs.clear_faults();
		CHECK(ix.reclaim_pending() == 1);  // the open's failed removal stays queued
		fs.add_fault({kind, 1, EIO, false});  // and the merge's drain fails it again
		try {
			ix.merge(ids);
		} catch (const std::system_error& e) {
			CHECK(std::string(e.what()).find("no storage reserved") != std::string::npos);
		}
		fs.clear_faults();
		CHECK(ix.reclaim_pending() == 1);  // the failed removal stays queued
		(void)ix.apply(tx({add("Qz", "z")}), {});  // accepted or no_space, never fenced
		CHECK(!throws([&] { ix.commit(); }));  // not fenced
		ix.close();
	}
	// A queued file that is gone before its truncation opens it is forgotten, not an error.
	{
		fl::filesystem fs;
		fl::io io(fs);
		kv_index::options o = keyed;
		o.reclaim_slice = 0;
		o.reclaim_step = 4096;
		o.retained_predecessors = 0;
		std::mt19937_64 r(15);
		auto ix = kv_index::create(io, o, uuid);
		operation big = add("Qold", "x");
		big.doc.stored = random_bytes(r, 40000);
		ix.apply(tx({big}), {});
		ix.commit();
		const auto gone = strata::index_detail::segment_name(ix.segments().at(0).id);
		ix.apply(tx({erase("Qold")}), {});
		ix.commit();
		CHECK(ix.reclaim_pending() == 1);
		io.remove(gone);
		CHECK(!throws([&] { ix.reclaim(UINT64_MAX); }) && ix.reclaim_pending() == 0);
	}
	// A failed truncate, unlink, or directory sync after the commit point neither fails
	// commit() nor loses the commit; the file stays queued and a later round reclaims it.
	for (fl::op kind : {fl::op::truncate, fl::op::remove, fl::op::sync_directory}) {
		std::size_t returned = 0;
		for (std::uint64_t nth = 1; nth <= 6; ++nth) {
			kv_index::options o = keyed;
			o.retained_predecessors = 0;
			o.reclaim_step = 4096;
			fl::filesystem fs;
			fl::io io(fs);
			auto ix = kv_index::create(io, o, uuid);
			ix.apply(tx({add("Qa", std::string(40000, 'a'))}), {});
			ix.commit();
			ix.apply(tx({erase("Qa"), add("Qb", "b")}), {1, 1});
			fs.add_fault({kind, nth, EIO, false});
			try {
				ix.commit();
				++returned;
			} catch (const strata::index_fenced&) {
				fs.clear_faults();
				continue;  // a failure before the commit point
			}
			fs.clear_faults();
			ix.apply(tx({add("Qc", "c")}), {2, 1});
			ix.commit();
			ix.reclaim(UINT64_MAX);
			CHECK(ix.reclaim_pending() == 0);
			std::uint64_t bytes = 0;
			for (const auto& n : fs.list()) { bytes += fs.view(n).size(); }
			CHECK(bytes < 20000);  // the 40,000-byte segment is gone
			ix.close();
			fs.crash(nth);
			auto again = kv_index::open(io, o);
			CHECK(again.find_key("Qb") && !again.find_key("Qa"));
		}
		CHECK(returned > 0);
	}
	// ENOSPC on the commit's append, then a successful retry, then power loss: the retry makes
	// every file the log names durable.
	for (std::uint64_t seed = 0; seed < 20; ++seed) {
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, keyed, uuid);
		for (int s = 0; s < 3; ++s) {
			std::vector<operation> ops;
			for (int i = 0; i < 4; ++i) { ops.push_back(add("Q" + std::to_string(s * 4 + i), "x")); }
			ix.apply(tx(ops), {});
			ix.refresh();
		}
		ix.commit();
		ix.apply(tx({erase("Q0"), erase("Q4"), erase("Q8")}), {});  // deletes in each segment: the edit's only write
		const auto want = contents(ix);
		fs.add_fault({fl::op::write, 1, ENOSPC, false});
		CHECK(throws([&] { ix.commit(); }));
		fs.clear_faults();
		ix.commit();
		ix.close();
		fs.crash(seed);
		CHECK(contents(kv_index::open(io, keyed)) == want);
	}
	// Binding checks (review condition 4): an intact file from another generation or another
	// index under a name the manifest gives, or a manifest resealed with entries its files
	// do not match, fails the open with that check's error and changes nothing on disk.
	{
		// An index of keys Q0..Q9 with bodies of `letter`: two commits, so a segment carries
		// two live-docs generations and the metadata two, all retained.
		auto build = [&](fl::io& io, char letter, const std::array<char, 16>& id, int first_deleted) {
			auto kept = keyed;  // the fixture needs older generations retained
			kept.retained_predecessors = 2;
			auto ix = kv_index::create(io, kept, id);
			std::vector<operation> ops;
			for (int i = 0; i < 10; ++i) { ops.push_back(add("Q" + std::to_string(i), std::string(4, letter))); }
			CHECK(ix.apply(tx(ops), {}).result == verdict::accepted);
			operation m;
			m.type = operation::set_meta;
			m.meta_key = "m";
			m.meta_value = "v1";
			ix.apply(tx({m}), {});
			ix.commit();
			ix.apply(tx({erase("Q" + std::to_string(first_deleted))}), {});
			m.meta_value = "v2";
			ix.apply(tx({m}), {});
			ix.commit();
			ix.apply(tx({erase("Q" + std::to_string(first_deleted + 1))}), {});
			m.meta_value = "v3";
			ix.apply(tx({m}), {});
			ix.commit();
		};
		auto put = [](fl::io& io, const std::string& name, std::string_view bytes) {
			try {
				io.remove(name);
			} catch (const std::exception&) {
			}
			auto f = io.create_exclusive(name);
			strata::index_detail::write_all(*f, bytes);
			f->sync();
			io.sync_directory();
		};
		auto head = [](fl::filesystem& fs) {
			std::string best;
			std::uint64_t top = 0;
			for (const auto& n : fs.list()) {
				if (auto p = strata::index_detail::parse_name(n); p && p->type == strata::index_detail::parsed_name::manifest && p->a >= top) {
					top = p->a;
					best = n;
				}
			}
			return best;
		};
		auto snapshot_of = [](fl::filesystem& fs) {
			std::map<std::string, std::string> out;
			for (const auto& n : fs.list()) { out[n] = std::string(fs.view(n)); }
			return out;
		};
		const std::array<char, 16> other = {'o', 't', 'h', 'e', 'r'};
		// Each case: damage, then the open must fail with `want` and leave every file as it was.
		auto expect = [&](const char* what, const std::function<void(fl::filesystem&, fl::io&, fl::filesystem&)>& damage, const std::string& want) {
			fl::filesystem fs, ofs;
			fl::io io(fs), oio(ofs);
			build(io, 'a', uuid, 1);
			build(oio, 'b', other, 3);
			damage(fs, io, ofs);
			const auto before = snapshot_of(fs);
			std::string got;
			auto eager = keyed;
			eager.eager_segments = true;  // a lazy open leaves a segment's content to its first map (cold-tier D11)
			try {
				kv_index::open(io, eager);
			} catch (const std::exception& e) {
				got = e.what();
			}
			CHECK(got.find(want) != std::string::npos);
			CHECK(snapshot_of(fs) == before);
			if (got.find(want) == std::string::npos) { std::fprintf(stderr, "  %s: got \"%s\"\n", what, got.c_str()); }
		};
		// The head state as the newest log replays it, and a fresh log holding a changed state.
		auto state_of = [](fl::filesystem& fs) {
			fl::io io(fs);
			return strata::index_detail::read_state(io);
		};
		auto reseal = [&](fl::io& io, strata::files::log_state m) {
			strata::files::recount(m);
			put(io, strata::index_detail::manifest_name(m.generation), strata::files::frame_snapshot(m));
		};
		expect("segment of another size", [&](auto& fs, auto& io, auto&) {
			const auto mine = state_of(fs);
			const auto& r = mine.segments.begin()->second;
			put(io, strata::index_detail::segment_name(r.id), std::string(fs.view(strata::index_detail::segment_name(r.id))) + std::string(8, '\0'));
		}, "file size differs from the manifest");
		expect("another index's segment of the same size", [&](auto& fs, auto& io, auto& ofs) {
			const auto mine = state_of(fs);
			const auto& r = mine.segments.begin()->second;
			const auto theirs_m = state_of(ofs);
			const auto theirs = std::string(ofs.view(strata::index_detail::segment_name(theirs_m.segments.begin()->first)));
			CHECK(theirs.size() == r.size);
			put(io, strata::index_detail::segment_name(r.id), theirs);
		}, "segment differs from its manifest entry");
		expect("a resealed document count", [&](auto& fs, auto& io, auto&) {
			auto m = state_of(fs);
			auto& r = m.segments.begin()->second;
			++r.doc_count;
			++r.live_count;
			++m.doc_count;  // the snapshot's own totals still agree
			++m.live_count;
			reseal(io, m);
		}, "segment document count");
		expect("a resealed live count, totals in step", [&](auto& fs, auto& io, auto&) {
			auto m = state_of(fs);
			--m.segments.begin()->second.live_count;
			--m.live_count;
			reseal(io, m);
		}, "live count");
		// The document layout has no length statistic: every live_length is 0, so a resealed
		// one is refused by the snapshot's own totals.
		expect("a resealed live length, totals in step", [&](auto& fs, auto& io, auto&) {
			auto m = state_of(fs);
			--m.segments.begin()->second.live_length;
			--m.live_length;
			reseal(io, m);
		}, "totals");
		expect("a log under a newer name", [&](auto& fs, auto& io, auto&) {
			const auto name = head(fs);
			const auto p = strata::index_detail::parse_name(name);
			put(io, strata::index_detail::manifest_name(p->a + 5), std::string(fs.view(name)));
		}, "no whole snapshot");  // its blocks name their log's generation
	}
	// get by key on the search layout, through the inverting buffer at one flush thread and the
	// whole-document buffer at two: buffered and flushed copies, replaces, deletes, merges, and
	// reopens, against a model.
	for (std::size_t flush_threads : {1, 2}) {
		for (std::uint64_t seed = 1; seed <= 3; ++seed) {
			fl::filesystem fs;
			fl::io io(fs);
			kv_index::options opts;
			opts.keyed = true;
			opts.flush_threads = flush_threads;
			auto ix = kv_index::create(io, opts, uuid);
			std::mt19937_64 rng(seed);
			std::map<std::string, std::string> model;
			auto key_of = [](std::uint64_t n) { return "Q" + std::to_string(1000 + n); };
			for (int step = 0; step < 300; ++step) {
				const std::string key = key_of(rng() % 60), value = "v" + std::to_string(step) + std::string(rng() % 40, 'x');
				switch (rng() % 8) {
					case 0: case 1: case 2: case 3:
						CHECK(ix.apply(tx({replace(key, value)}), {}).result == verdict::accepted);
						model[key] = value;
						break;
					case 4: case 5:
						CHECK(ix.apply(tx({erase(key)}), {}).result == verdict::accepted);
						model.erase(key);
						break;
					case 6: ix.refresh(); break;
					default:
						if (step % 4 == 0) { ix.force_merge(1 + rng() % 3); }
						ix.commit();
						if (step % 7 == 0) {
							ix.close();
							ix = kv_index::open(io, opts);
						}
				}
				for (const std::string& k : {key, key_of(rng() % 60), key_of(9999)}) {
					const auto want = model.find(k);
					const auto have = ix.get(k);
					CHECK(have.has_value() == (want != model.end()));
					if (have && want != model.end()) { CHECK(*have == want->second); }
				}
			}
		}
	}
	// An index opened as a layout that cannot read a structure its manifest lists fails closed:
	// a document-layout index (keys and stored) opened as a keys-only layout is refused, never
	// misread; the layout it was made with opens it.
	{
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = kv_index::create(io, keyed, uuid);
		CHECK(ix.apply(tx({add("Qa", "alpha")}), {}).result == verdict::accepted);
		ix.commit();
		ix.close();
		bool refused = false;
		try {
			basic_index<layout<keys_plugin>>::options narrow;
			narrow.keyed = true;
			(void)basic_index<layout<keys_plugin>>::open(io, narrow);
		} catch (const unsupported_index&) {
			refused = true;
		}
		CHECK(refused);
		CHECK(kv_index::open(io, keyed).get("Qa") == "alpha");
	}
	std::printf("index: %s\n", failures ? "FAILED" : "ok");
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
