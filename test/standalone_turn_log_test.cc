// Standalone durability through the turn log (docs/design/standalone-turn-log.md): the command
// codec and its fixtures (T9), RFTW0001's checkpoint rule (T11), the position taken with the
// append (T12), V and flushes held at the barrier (T4), a power-off sweep with checkpoints and
// recycled segments (T1), a process crash at every mutation (T2), a failed barrier (T3), log
// damage below the head (T5), double damage past it (T5d), a bounded group (T5b), no_space and owed
// verdicts at replay (T7, T7b), chunks past the command limit and the turn budget (T8), runtime refusals (T10), joining
// and leaving (T6; t6w: a waiter across a close and reopen, and recovery over the retired
// sequence), one write and one sync per acknowledgement (M1), a served loop with group commit, a
// checkpointing writer and a reader (the TSan case), a writer outrunning slow barriers (lag: D4's
// window), room a drop or a join's retry frees waking the bound's waiters (wake, wake_retry), and
// another build's record failing the open (t9o).
// Usage: standalone_turn_log_test [--seeds N] [codec|t9o|t11|t12|t4|t1|t1r|t2|t3|t5|t5d|t5b|t6|t6w|t7|t7b|t8|t10|m1|served|lag|wake|wake_retry|views]...;
// none runs every case. --seeds sets T1's power-loss seeds per crash point (default 8).
#include "kv_test.hh"
#include "strata/core/command.hh"
#include "strata/core/turn_seal.hh"

#include "journal/turn_driver.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <thread>

namespace {

namespace jr = kronuz::journal;
using strata::turn_sealer;

constexpr std::uint64_t group = 7;

// Whether f throws an E (and not some other exception).
template <class E, class F>
bool throws_as(F&& f) {
	try {
		f();
	} catch (const E&) {
		return true;
	} catch (...) {
		return false;
	}
	return false;
}
constexpr std::uint64_t small_command = 32 << 10;

jr::Identity host_identity() {
	jr::Identity id{};
	const char name[] = "turn-log-host";
	std::copy(name, name + sizeof name - 1, id.begin());
	return id;
}
jr::TurnLogOptions geometry() {
	jr::TurnLogOptions g;
	g.segment_bytes = 256 << 10;
	g.block_bytes = 4096;
	return g;
}

// A journal host's directory as the names under "host-" in the index's own faultfs directory, so
// one cut orders both; none is strata's. Its owner lock is a token: the index holds the directory.
class host_view final : public jr::IO {
public:
	static constexpr std::string_view prefix = "host-";
	explicit host_view(fl::io& io) : io_(io) {}
	jr::FilesystemClass directory_filesystem() const override { return io_.directory_filesystem(); }
	jr::DirectoryTrust directory_trust() const override { return io_.directory_trust(); }
	std::unique_ptr<jr::OwnerLock> acquire_owner(bool) override { return std::make_unique<jr::OwnerLock>(); }
	std::unique_ptr<jr::OwnerLock> lock_owner(const jr::OwnerLockOptions&) override { return std::make_unique<jr::OwnerLock>(); }
	std::unique_ptr<jr::File> open_existing(std::string_view n) override { return io_.open_existing(path(n)); }
	std::unique_ptr<jr::File> open_existing_read_only(std::string_view n) override { return io_.open_existing_read_only(path(n)); }
	std::unique_ptr<jr::File> open_reclaim_candidate_read_only(std::string_view n) override { return io_.open_reclaim_candidate_read_only(path(n)); }
	void open_existing_read_only_into(std::string_view n, jr::File& f) override { io_.open_existing_read_only_into(path(n), f); }
	bool open_reclaim_candidate_read_only_into(std::string_view n, jr::File& f) override { return io_.open_reclaim_candidate_read_only_into(path(n), f); }
	std::unique_ptr<jr::File> create_exclusive(std::string_view n) override { return io_.create_exclusive(path(n)); }
	void replace(std::string_view from, std::string_view to) override { io_.replace(path(from), path(to)); }
	void remove(std::string_view n) override { io_.remove(path(n)); }
	std::optional<jr::EntryFootprint> entry_footprint(std::string_view n) override { return io_.entry_footprint(path(n)); }
	void order_files_and_directory(std::span<jr::File* const> files) override { io_.order_files_and_directory(files); }
	void sync_directory() override { io_.sync_directory(); }
	void flush_device() override { io_.flush_device(); }
	std::unique_ptr<jr::DirectoryCursor> scan_directory() override {
		std::vector<std::string> names;
		for (auto c = io_.scan_directory(); auto n = c->next();) {
			if (n->starts_with(prefix)) { names.push_back(n->substr(prefix.size())); }
		}
		struct cursor final : jr::DirectoryCursor {
			std::vector<std::string> names;
			std::size_t at = 0;
			std::optional<std::string> next() override { return at < names.size() ? std::optional(names[at++]) : std::nullopt; }
		};
		auto c = std::make_unique<cursor>();
		c->names = std::move(names);
		return c;
	}

private:
	static std::string path(std::string_view n) { return std::string(prefix) + std::string(n); }
	fl::io& io_;
};

// A journal host with one loop, and its synchronous loop for the indexes.
struct host {
	jr::Host table;
	jr::TurnDriver& driver;
	turn_sealer sealer;
	explicit host(fl::io& io, const jr::TurnLogOptions& g = geometry(), std::uint64_t command = small_command)
		: table(std::make_shared<host_view>(io), host_identity(), jr::HostOptions{1, g}), driver(table.driver(0)), sealer(table, 0, host_identity(), g, command) {}
};

kv_index::options logged_options(turn_sealer& s, std::uint64_t command = small_command) {
	kv_index::options o;
	o.keyed = true;
	o.log = &s;
	o.log_group = group;
	o.command_bytes = command;
	return o;
}

// An open recovers the group: replay, then release (D6).
kv_index reopen(fl::io& io, host&, const kv_index::options& o) { return kv_index::open(io, o); }

std::string read_file(const std::filesystem::path& p) {
	std::ifstream in(p, std::ios::binary);
	return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

operation set_doc_by_docid(std::uint64_t docid, const std::string& body) {
	operation o;
	o.type = operation::replace_docid;
	o.docid = docid;
	o.doc = doc("", body);
	return o;
}

// --- T9: the codec --------------------------------------------------------------------------

// `bytes` decoded: its views point into `bytes`, which outlives it.
transaction decoded(std::string_view bytes) {
	transaction t;
	command::decode(bytes, t);
	return t;
}

void codec() {
	const transaction kv1 = tx({add("alpha", "one")});
	const transaction kv2 = tx({replace("alpha", "two", 1), erase("beta")});
	transaction all = tx({add("a", "x"), replace("a", "y"), erase("b"), set_doc_by_docid(5, "z")});
	operation del;
	del.type = operation::delete_docid;
	del.docid = 6;
	del.expected_version = 0;
	all.ops.push_back(del);
	all.ops.push_back(set_meta("m", "v"));
	operation unmeta;
	unmeta.type = operation::delete_meta;
	unmeta.meta_key = "m";
	all.ops.push_back(unmeta);
	all.expected_schema = 3;
	all.set_schema = 4;
	all.fields.push_back({"title", field_role::indexed, field_postings::positions, true});
	all.expected_fields = field_mark{2, 0xdeadbeef};

	const auto batch_of = [](std::initializer_list<const transaction*> ts) {
		std::string body;
		for (const auto* t : ts) { command::add_transaction(body, command::encode(*t)); }
		return command::batch_payload(ts.size(), body);
	};
	command::checkpoint_record cp;
	const char uuid[] = "index-uuid-0001";
	std::copy(uuid, uuid + 15, cp.uuid.begin());
	cp.generation = 9;
	cp.at = {12, 3};
	const std::string kv_bytes = command::encode(kv1);
	const std::vector<std::pair<std::string, std::string>> files = {{"batch-kv.bin", batch_of({&kv1, &kv2})}, {"batch-all.bin", batch_of({&all})},
		{"checkpoint.bin", command::encode_checkpoint(cp)}, {"chunk.bin", command::chunk_payload(command::chunk_place::middle, kv_bytes)}};
	const std::filesystem::path dir = std::filesystem::path(STRATA_FIXTURES) / "command";
	if (std::getenv("STRATA_WRITE_FIXTURES")) {
		std::filesystem::create_directories(dir);
		for (const auto& [name, bytes] : files) { std::ofstream(dir / name, std::ios::binary) << bytes; }
	}
	// The fixtures were written by an encoder of their own (the design's D3 table), not this one.
	for (const auto& [name, bytes] : files) {
		const std::string fixed = read_file(dir / name);
		if (fixed != bytes) { std::fprintf(stderr, "fixture %s differs from the encoder's bytes\n", name.c_str()); }
		CHECK(fixed == bytes);
	}
	// Each decodes back to what encoded it: the same bytes again, and the fields as given.
	for (const auto& [name, bytes] : files) {
		if (command::kind_of(bytes) == command::checkpoint) {
			CHECK(command::decode_checkpoint(bytes) == cp);
			continue;
		}
		if (command::kind_of(bytes) == command::chunk) {
			const command::chunk_record c = command::decode_chunk(bytes);
			CHECK(c.place == command::chunk_place::middle && c.bytes == kv_bytes && command::chunk_payload(c.place, c.bytes) == bytes);
			continue;
		}
		std::string body;
		const auto ts = command::decode_batch(bytes);
		for (const auto t : ts) {
			command::add_transaction(body, command::encode(decoded(t)));
		}
		CHECK(command::batch_payload(ts.size(), body) == bytes);
	}
	const transaction back = decoded(command::decode_batch(files[1].second)[0]);
	CHECK(back.ops.size() == all.ops.size() && back.expected_schema == 3 && back.set_schema == 4 && back.fields == all.fields &&
		back.expected_fields == all.expected_fields);
	CHECK(back.ops[3].type == operation::replace_docid && back.ops[3].docid == 5 && back.ops[3].doc.stored == "z" && back.ops[3].doc.key.empty());
	CHECK(back.ops[4].type == operation::delete_docid && back.ops[4].docid == 6 && back.ops[4].expected_version == 0u);
	CHECK(back.ops[1].key == "a" && back.ops[1].doc.key == "a" && back.ops[1].doc.stored == "y" && !back.ops[1].expected_version);
	CHECK(back.ops[5].meta_key == "m" && back.ops[5].meta_value == "v" && back.ops[6].meta_key == "m");
	// Another kind or version is another build's log, never damage.
	for (const auto& [name, bytes] : files) {
		const std::pair<int, int> others[] = {{0, 1}, {4, 1}, {1, 0}, {1, 2}, {2, 2}, {3, 2}};
		for (const auto& [k, v] : others) {
			std::string other = bytes;
			other[0] = char(k);
			other[1] = char(v);
			CHECK(throws_as<unsupported_index>([&] { (void)command::kind_of(other); }));
			CHECK(throws_as<unsupported_index>([&] { (void)command::decode_batch(other); }));
			CHECK(throws_as<unsupported_index>([&] { (void)command::decode_checkpoint(other); }));
			CHECK(throws_as<unsupported_index>([&] { (void)command::decode_chunk(other); }));
		}
	}
	// Every strict prefix, a trailing byte, an overlong integer and an unknown op kind are damage.
	for (const auto& [name, bytes] : files) {
		const std::uint8_t kind = command::kind_of(bytes);
		if (kind == command::chunk) {
			// A chunk's slice is any bytes: only its header and an empty slice are damage here.
			for (std::size_t n = 0; n <= command::chunk_overhead; ++n) { CHECK(throws_as<corrupt_index>([&] { (void)command::decode_chunk(bytes.substr(0, n)); })); }
			for (const char place : {'\0', '\4'}) {
				std::string other = bytes;
				other[2] = place;
				CHECK(throws_as<corrupt_index>([&] { (void)command::decode_chunk(other); }));
			}
			continue;
		}
		const bool batch = kind == command::batch;
		const auto decodes = [&](const std::string& b) {
			if (!batch) {
				(void)command::decode_checkpoint(b);
				return;
			}
			for (const auto t : command::decode_batch(b)) { (void)decoded(t); }
		};
		for (std::size_t n = 0; n < bytes.size(); ++n) { CHECK(throws_as<corrupt_index>([&] { decodes(bytes.substr(0, n)); })); }
		CHECK(throws_as<corrupt_index>([&] { decodes(bytes + '\0'); }));
	}
	std::string overlong = files[0].second;
	overlong.replace(2, 1, "\x82\x00", 2);  // the count 2 in two bytes
	CHECK(throws_as<corrupt_index>([&] { (void)command::decode_batch(overlong); }));
	std::string one = command::encode(kv1);
	CHECK(command::encode(decoded(one)) == one);
	one[1] = 7;  // an op kind past delete_meta
	CHECK(throws_as<corrupt_index>([&] { (void)decoded(one); }));
	std::string masked = command::encode(kv1);
	masked.back() = char(16);  // a mask bit no member names
	CHECK(throws_as<corrupt_index>([&] { (void)decoded(masked); }));
	std::string flagged = command::encode(kv1);
	flagged[2] = 2;  // an op flag past expected_version
	CHECK(throws_as<corrupt_index>([&] { (void)decoded(flagged); }));
	CHECK(throws_as<corrupt_index>([&] { (void)command::decode_batch(command::batch_payload(0, "")); }));
	operation bad;
	bad.type = operation::kind(9);
	CHECK(throws_as<std::invalid_argument>([&] { (void)command::encode(tx({bad})); }));
}

// --- T9 at open: a logged record of another version or kind fails the open --------------------

void t9o() {
	const auto other = [](jr::TurnRecordKind kind, std::uint64_t sequence) {
		jr::TurnRecord r;
		r.group = group;
		r.sequence = sequence;
		r.kind = kind;
		if (kind == jr::TurnRecordKind::Checkpoint) {
			command::checkpoint_record cp;
			cp.uuid = uuid_of("t9o");
			cp.at = {sequence - 1, 1};
			r.payload = command::encode_checkpoint(cp);
			r.covers = sequence - 1;
		} else {
			std::string body;
			command::add_transaction(body, command::encode(tx({replace("k1", "b")})));
			r.payload = command::batch_payload(1, body);
		}
		if (kind != jr::TurnRecordKind::HardState) { r.payload[1] = 2; }  // version 2
		return r;
	};
	for (const auto kind : {jr::TurnRecordKind::Batch, jr::TurnRecordKind::Checkpoint, jr::TurnRecordKind::HardState}) {
		fl::filesystem fs;
		fl::io io(fs);
		{
			host h(io);
			kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("t9o"));
			CHECK(ix.apply(tx({replace("k0", "a")}), {}).result == verdict::accepted);
			while (h.sealer.turn()) {}
		}  // destroyed without close: the group stays in the log
		{
			host h(io);
			h.sealer.stage(other(kind, h.sealer.sequence(group) + 1));
			CHECK(h.sealer.turn());
		}
		// A host recovers its groups when it opens, so the open below reads the staged record.
		host h(io);
		CHECK(throws_as<unsupported_index>([&] { (void)kv_index::open(io, logged_options(h.sealer)); }));
	}
}

// --- T11: RFTW0001's checkpoint rule, as D5 relies on it --------------------------------------

void t11() {
	fl::filesystem fs;
	fl::io io(fs);
	const auto record = [](std::uint64_t seq, jr::TurnRecordKind kind, std::uint64_t covers = 0) {
		jr::TurnRecord r;
		r.group = 1;
		r.sequence = seq;
		r.kind = kind;
		r.covers = covers;
		r.payload = kind == jr::TurnRecordKind::Batch ? "batch" : "checkpoint";
		return r;
	};
	{
		jr::TurnRecovery recovered;
		jr::TurnLog log(io, host_identity(), recovered, geometry());
		const jr::TurnRecord x = record(1, jr::TurnRecordKind::Batch), acked = record(2, jr::TurnRecordKind::Batch);
		log.append(std::span(&x, 1));
		log.append(std::span(&acked, 1));
		for (std::uint64_t seq : {1, 2}) {
			const jr::TurnRecord early = record(seq, jr::TurnRecordKind::Checkpoint);
			CHECK(throws_as<std::invalid_argument>([&] { log.append(std::span(&early, 1)); }));
		}
		// P1's case: a checkpoint whose state covers only sequence 1 would drop the acknowledged 2.
		// The log refuses it now (journal 555b69f's `covers`); D5's lease still keeps it from arising.
		const jr::TurnRecord behind = record(3, jr::TurnRecordKind::Checkpoint, 1);
		CHECK(throws_as<std::invalid_argument>([&] { log.append(std::span(&behind, 1)); }));
		const jr::TurnRecord cp = record(3, jr::TurnRecordKind::Checkpoint, 2);
		log.append(std::span(&cp, 1));
	}
	// The checkpoint at the last sequence plus one drops every earlier record of the group.
	const jr::TurnRecovery r = jr::TurnLog::read(io, host_identity(), geometry());
	CHECK(r.groups.count(1) && r.groups.at(1).size() == 1 && r.groups.at(1)[0].sequence == 3 && r.groups.at(1)[0].kind == jr::TurnRecordKind::Checkpoint);
}

// --- T12: the position is taken with the append ----------------------------------------------

void t12() {
	fl::filesystem fs;
	fl::io io(fs);
	const transaction a = tx({replace("a", "1")}), b = tx({replace("b", "2")}), c = tx({replace("c", "3"), erase("a")}), d = tx({set_meta("m", "4")});
	files::position applied;
	contents_t before;
	std::map<std::string, std::string> meta;
	{
		host h(io);
		kv_index::options o = logged_options(h.sealer);
		int calls = 0;
		// The seam of c's apply seals the open record, which holds a and b: c then opens record 2.
		o.log_seam = [&] {
			if (++calls == 3) { CHECK(h.sealer.turn()); }
		};
		kv_index ix = kv_index::create(io, o, uuid_of("t12"));
		CHECK(h.sealer.turn() && ix.log_synced() == 1 && !h.sealer.turn());  // the join's checkpoint record (D7)
		CHECK(ix.apply(a, {}).result == verdict::accepted && ix.applied() == (files::position{2, 1}));
		CHECK(ix.apply(b, {}).result == verdict::accepted && ix.applied() == (files::position{2, 2}));
		CHECK(ix.apply(c, {}).result == verdict::accepted && ix.applied() == (files::position{3, 1}));
		CHECK(ix.log_synced() == 2);
		CHECK(ix.apply(d, {}).result == verdict::accepted && ix.applied() == (files::position{3, 2}));
		CHECK(h.sealer.turn() && ix.log_synced() == 3 && !h.sealer.turn());
		applied = ix.applied();
		ix.commit();
		before = contents(ix);
		meta = ix.metadata();
		CHECK(meta.count("m") && meta.at("m") == "4");
	}
	// Each transaction sits in the record its position names, as its command, after the join's.
	std::vector<jr::TurnRecord> recs;
	{
		host h(io);
		recs = h.driver.records(group);
	}
	CHECK(recs.size() == 3 && recs[0].kind == jr::TurnRecordKind::Checkpoint);
	if (recs.size() == 3) {
		recs.erase(recs.begin());
		const auto one = command::decode_batch(recs[0].payload), two = command::decode_batch(recs[1].payload);
		CHECK(recs[0].sequence == 2 && one.size() == 2 && one[0] == command::encode(a) && one[1] == command::encode(b));
		CHECK(recs[1].sequence == 3 && two.size() == 2 && two[0] == command::encode(c) && two[1] == command::encode(d));
		// Replayed at those positions into an unlogged index, the log reaches the same state.
		fl::filesystem fs2;
		fl::io io2(fs2);
		kv_index::options plain;
		plain.keyed = true;
		kv_index fresh = kv_index::create(io2, plain, uuid_of("t12"));
		for (const auto& rec : recs) {
			const auto ts = command::decode_batch(rec.payload);
			for (std::size_t i = 0; i < ts.size(); ++i) { CHECK(fresh.apply(decoded(ts[i]), {rec.sequence, i + 1}).result == verdict::accepted); }
		}
		fresh.commit();
		CHECK(fresh.applied() == applied && contents(fresh) == before && fresh.metadata() == meta);
	}
	// The index's own replay skips what its head covers, and continues the numbering after it.
	{
		host h(io);
		kv_index ix = reopen(io, h, logged_options(h.sealer));
		CHECK(ix.applied() == applied && contents(ix) == before);
		CHECK(ix.apply(tx({replace("d", "5")}), {}).result == verdict::accepted && ix.applied() == (files::position{4, 1}));
	}
}

// --- views: replay's documents borrow the decoded entry (doc-views-strata A2) ----------------

// Bytes lent to one apply: overwritten and freed as it returns (ASan reports a later read).
class lent {
public:
	std::string_view put(std::string_view s) { return *held_.emplace_back(std::make_unique<std::string>(s)); }
	void spoil() {
		for (auto& b : held_) { b->assign(b->size(), 'Z'); }
		held_.clear();
	}

private:
	std::vector<std::unique_ptr<std::string>> held_;
};

void views() {
	// A decode's bytes are views of its input.
	{
		const std::string bytes = command::encode(tx({replace("k", "v"), set_meta("m", "x"), erase("e")}));
		transaction t;
		command::decode(bytes, t);
		const auto within = [&](std::string_view v) { return v.data() >= bytes.data() && v.data() + v.size() <= bytes.data() + bytes.size(); };
		CHECK(t.ops.size() == 3 && within(t.ops[0].key) && within(t.ops[0].doc.key) && within(t.ops[0].doc.stored) && within(t.ops[1].meta_key) &&
			within(t.ops[1].meta_value) && within(t.ops[2].key));
	}
	// A logged index's documents, their bytes spoiled after each apply: inline and whole records,
	// one past the command limit (a chunk run), a checkpoint midway; replay after reopen rebuilds
	// them from the decoded entries alone.
	static constexpr std::size_t sizes[] = {0, 5, 900, 3000, small_command + 5000};
	fl::filesystem fs;
	fl::io io(fs);
	std::uint64_t digest = 0;
	contents_t before;
	std::map<std::string, std::string> meta;
	files::position applied;
	{
		host h(io);
		kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("views"));
		CHECK(h.sealer.turn());
		for (int i = 0; i < 30; ++i) {
			lent bytes;
			transaction t;
			for (int k = 0; k < 3; ++k) {
				const std::string key = "Q" + std::to_string((i * 3 + k) % 40);
				std::string body = "v" + std::to_string(i) + "/" + std::to_string(k);
				body.resize(body.size() + sizes[std::size_t(i + k) % std::size(sizes)], char('a' + (i + k) % 26));
				operation o;
				o.type = operation::replace_key;
				o.key = o.doc.key = bytes.put(key);
				o.doc.stored = bytes.put(body);
				t.ops.push_back(o);
			}
			if (i % 4 == 3) {
				operation m;
				m.type = operation::set_meta;
				m.meta_key = bytes.put("m" + std::to_string(i % 3));
				m.meta_value = bytes.put(std::to_string(i));
				t.ops.push_back(m);
				operation e;
				e.type = operation::delete_key;
				e.key = bytes.put("Q" + std::to_string(i % 40));
				t.ops.push_back(e);
			}
			CHECK(ix.apply(t, {}).result == verdict::accepted);
			bytes.spoil();
			h.sealer.turn();
			if (i == 12) { ix.commit(); }
		}
		while (h.sealer.turn()) {}
		applied = ix.applied();
		digest = ix.digest();
		meta = ix.metadata();
		ix.refresh();  // contents() reads segments: every document flushed, uncommitted
		before = contents(ix);
	}
	host h(io);
	kv_index ix = reopen(io, h, logged_options(h.sealer));
	CHECK(ix.applied() == applied && ix.digest() == digest && ix.metadata() == meta);
	ix.refresh();  // the replayed records flush to the same documents
	CHECK(contents(ix) == before && !before.empty());
}

// --- T4: a read and a refresh() between apply and its barrier --------------------------------

void t4() {
	fl::filesystem fs;
	fl::io io(fs);
	host h(io);
	h.sealer.served(true);  // writers wait for turns, which this thread writes
	std::atomic<int> stage{0};
	std::atomic<int> go{0};
	kv_index::reader_handle handle;
	std::thread owner([&] {
		kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("t4"));
		CHECK(ix.apply(tx({replace("a", "0")}), {}).result == verdict::accepted);
		ix.refresh();  // waits for its barrier: "a" = "0" durable and published
		handle = ix.reader();
		stage = 1;
		while (go.load() < 1) { std::this_thread::yield(); }
		// New keys only: no pending delete, so only the flush's own wait holds the refresh (M-k).
		CHECK(ix.apply(tx({replace("b", "1"), replace("c", "2")}), {}).result == verdict::accepted);
		stage = 2;
		while (go.load() < 2) { std::this_thread::yield(); }
		ix.refresh();
		stage = 3;
		while (go.load() < 3) { std::this_thread::yield(); }
	});
	const auto until = [](auto ready, auto each) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (!ready() && std::chrono::steady_clock::now() < deadline) {
			each();
			std::this_thread::yield();
		}
		return ready();
	};
	const auto nothing = [] {};
	CHECK(until([&] { return stage.load() == 1; }, [&] { h.sealer.turn(); }));
	const auto read = [&](const char* key) { return handle.live().at.get(key); };
	const std::uint64_t v = handle.visible();
	go = 1;
	CHECK(until([&] { return stage.load() == 2; }, nothing));
	CHECK(read("a") == std::optional<std::string>("0") && !read("b") && !read("c") && handle.visible() == v);
	go = 2;
	// The refresh waits for the log before it flushes, so nothing it could publish shows the write.
	CHECK(until([&] { return h.sealer.waiting() == 1 || stage.load() == 3; }, nothing));
	CHECK(stage.load() == 2);
	CHECK(read("a") == std::optional<std::string>("0") && !read("b") && !read("c") && handle.visible() == v);
	CHECK(h.sealer.turn());  // the barrier
	CHECK(until([&] { return stage.load() == 3; }, nothing));
	// Acknowledged: V covers it, and live reads and the refreshed segment both show it.
	CHECK(handle.visible() == v + 1 && read("b") == std::optional<std::string>("1") && read("c") == std::optional<std::string>("2"));
	CHECK(handle.acquire()->segments().size() == 2);
	go = 3;
	owner.join();
	handle = {};
}

// --- the crash workloads (T1, T2, T7b) ------------------------------------------------------

const std::vector<std::string>& universe() {
	static const std::vector<std::string> keys = [] {
		std::vector<std::string> k;
		for (int i = 0; i < 11; ++i) { k.push_back("k" + std::to_string(i)); }
		return k;
	}();
	return keys;
}
// Transaction i; `pad` bytes widen its values, so the log's segments fill and recycle.
transaction step(int i, std::size_t pad = 0) {
	const std::string& key = universe()[std::size_t(i * 7) % universe().size()];
	const std::string tail(pad, char('a' + i % 26));
	if (i % 5 == 4) { return tx({erase(key)}); }
	if (i % 6 == 5) { return tx({replace(key, "v" + std::to_string(i) + tail), replace(universe()[std::size_t(i) % universe().size()], "w" + std::to_string(i))}); }
	return tx({replace(key, "v" + std::to_string(i) + tail)});
}
using state_t = std::map<std::string, std::string>;
void apply_to(state_t& s, const transaction& t) {
	for (const auto& o : t.ops) {
		if (o.type == operation::delete_key) {
			s.erase(std::string(o.key));
		} else {
			s[std::string(o.key)] = o.doc.stored;
		}
	}
}
state_t state_of(const kv_index& ix) {
	state_t s;
	for (const auto& k : universe()) {
		if (auto v = ix.get(k)) { s[k] = *v; }
	}
	return s;
}
std::vector<state_t> prefixes_of(int from, int n, std::size_t pad) {
	std::vector<state_t> out(1);
	for (int i = from; i < from + n; ++i) {
		out.push_back(out.back());
		apply_to(out.back(), step(i, pad));
	}
	return out;
}
// The index of the first prefix at or after `from` equal to `got`, or prefixes.size().
std::size_t prefix_of(const std::vector<state_t>& prefixes, std::size_t from, const state_t& got) {
	while (from < prefixes.size() && prefixes[from] != got) { ++from; }
	return from;
}

struct workload {
	int n = 48, more = 12;
	std::size_t pad = 0;
	int turn_every = 3, refresh_every = 9, commit_every = 17;
	int warm = 0;  // commits before the swept run, to bring the manifest log to its rollover
	jr::TurnLogOptions g = geometry();
	std::uint64_t command = small_command;
};

// The workload from step `from`: a turn, a refresh and a commit (a checkpoint) at their
// intervals, each of which waits for the log. `acked` counts the prefix whose records are durable.
void run(kv_index& ix, turn_sealer& s, const workload& w, int from, int n, std::vector<files::position>& positions, std::size_t& acked) {
	const auto ack = [&] {
		const std::uint64_t synced = ix.log_synced();
		while (acked < positions.size() && positions[acked].index <= synced) { ++acked; }
	};
	for (int i = from; i < from + n; ++i) {
		const verdict v = ix.apply(step(i, w.pad), {});
		if (v.result != verdict::accepted) { throw std::runtime_error("not accepted"); }
		positions.push_back(ix.applied());
		if (i % w.turn_every == w.turn_every - 1) { s.turn(); }
		if (i % w.refresh_every == w.refresh_every - 1) { ix.refresh(); }
		if (i % w.commit_every == w.commit_every - 1) { ix.commit(); }
		ack();
	}
	while (s.turn()) {}
	ack();
}

// A fresh index for the sweep, warmed: the mutations it took.
std::uint64_t fresh(fl::filesystem& fs, fl::io& io, const workload& w) {
	host h(io, w.g, w.command);
	kv_index ix = kv_index::create(io, logged_options(h.sealer, w.command), uuid_of("sweep"));
	for (int i = 0; i < w.warm; ++i) {
		CHECK(ix.apply(tx({set_meta("warm", std::to_string(i))}), {}).result == verdict::accepted);
		ix.commit();
	}
	while (h.sealer.turn()) {}
	return fs.mutations();
}

struct sweep_tally {
	std::size_t cuts = 0, partial = 0;
	std::uint64_t total = 0;
};

// One crash point: the run cut at mutation k, then a process crash (no seed) or a power loss
// (crash(seed)); recovery holds every acknowledged transaction and one prefix of the apply order.
// The index writes again, and a second crash (the same kind) and recovery keep all of that.
void crash_case(const workload& w, const std::vector<state_t>& prefixes, std::uint64_t k, std::optional<std::uint64_t> seed, sweep_tally& t) {
	fl::filesystem fs;
	fl::io io(fs);
	fresh(fs, io, w);
	std::vector<files::position> positions;
	std::size_t acked = 0;
	try {
		host h(io, w.g, w.command);
		kv_index ix = kv_index::open(io, logged_options(h.sealer, w.command));
		fs.power_off_after(k);
		run(ix, h.sealer, w, 0, w.n, positions, acked);
	} catch (const std::exception&) {
	}
	const long long label = seed ? (long long)*seed : -1LL;
	const auto cut = [&](std::uint64_t salt) {
		if (seed) {
			fs.crash(*seed * 7919 + salt);
		} else {
			fs.power_on();  // the process died: every byte it wrote stays
		}
	};
	cut(0);
	state_t expected;
	try {
		host h(io, w.g, w.command);
		kv_index ix = kv_index::open(io, logged_options(h.sealer, w.command));
		const state_t got = state_of(ix);
		const std::size_t p = prefix_of(prefixes, acked, got);
		if (p >= prefixes.size()) { std::fprintf(stderr, "cut %llu seed %lld: no prefix from %zu matches\n", (unsigned long long)k, label, acked); }
		CHECK(p < prefixes.size());
		if (p >= prefixes.size()) { return; }
		t.partial += p != acked;
		expected = got;
		std::vector<files::position> again;
		std::size_t acked_again = 0;
		run(ix, h.sealer, w, 1000, w.more, again, acked_again);
		for (int i = 1000; i < 1000 + w.more; ++i) { apply_to(expected, step(i, w.pad)); }
		CHECK(acked_again == std::size_t(w.more));
	} catch (const std::exception& e) {
		std::fprintf(stderr, "cut %llu seed %lld: recovery threw: %s\n", (unsigned long long)k, label, e.what());
		CHECK(!"recovery threw");
		return;
	}
	cut(1);
	try {
		host h(io, w.g, w.command);
		kv_index ix = kv_index::open(io, logged_options(h.sealer, w.command));
		CHECK(state_of(ix) == expected);
	} catch (const std::exception& e) {
		std::fprintf(stderr, "cut %llu seed %lld: second recovery threw: %s\n", (unsigned long long)k, label, e.what());
		CHECK(!"second recovery threw");
		return;
	}
	++t.cuts;
}

// Every mutation of the run (after the warm-up) as a crash point, under `seeds` power-loss seeds
// each, or as a process crash when `seeds` is 0.
sweep_tally sweep(const workload& w, int seeds) {
	const std::vector<state_t> prefixes = prefixes_of(0, w.n, w.pad);
	sweep_tally t;
	{
		fl::filesystem fs;
		fl::io io(fs);
		fresh(fs, io, w);
		host h(io, w.g, w.command);
		kv_index ix = kv_index::open(io, logged_options(h.sealer, w.command));
		const std::uint64_t start = fs.mutations();
		std::vector<files::position> positions;
		std::size_t acked = 0;
		run(ix, h.sealer, w, 0, w.n, positions, acked);
		CHECK(acked == std::size_t(w.n));
		t.total = fs.mutations() - start;
		const auto& stats = h.driver.log().stats();
		if (w.pad) { CHECK(stats.segments_recycled + stats.segments_removed > 0); }
		bool rolled = false;  // a manifest log past the create's
		for (auto c = io.scan_directory(); auto name = c->next();) { rolled = rolled || (name->starts_with("manifest-") && *name != "manifest-1"); }
		if (w.warm) { CHECK(rolled); }
	}
	for (std::uint64_t k = 0; k <= t.total; ++k) {
		if (!seeds) {
			crash_case(w, prefixes, k, std::nullopt, t);
			continue;
		}
		for (int seed = 0; seed < seeds; ++seed) { crash_case(w, prefixes, k, std::uint64_t(seed) + k * 131, t); }
	}
	return t;
}

int t1_seeds = 8;

// --- T1: a power-off sweep: turns, refreshes, checkpoints, recycled 64 KiB segments ----------

jr::TurnLogOptions small_segments() {
	jr::TurnLogOptions g;
	g.segment_bytes = 64 << 10;
	g.block_bytes = 4096;
	return g;
}

void t1() {
	workload w;
	w.n = 40;
	w.more = 6;
	w.pad = 1500;
	w.turn_every = 2;
	w.commit_every = 7;
	w.g = small_segments();
	w.command = 16 << 10;
	const sweep_tally t = sweep(w, t1_seeds);
	std::printf("t1: %zu cases over %llu mutations, %d seeds each, %zu kept unacknowledged writes\n", t.cuts, (unsigned long long)t.total, t1_seeds, t.partial);
}

// T1 across a manifest-log rollover: the warm-up leaves the log a few edits short of it, and the
// run's commits cross it.
void t1r() {
	workload w;
	w.n = 24;
	w.more = 4;
	w.turn_every = 2;
	w.commit_every = 3;
	w.warm = 124;
	const sweep_tally t = sweep(w, t1_seeds);
	std::printf("t1r: %zu cases over %llu mutations, %d seeds each, %zu kept unacknowledged writes\n", t.cuts, (unsigned long long)t.total, t1_seeds, t.partial);
}

// --- T2: a process crash at every mutation ---------------------------------------------------

void t2() {
	const sweep_tally t = sweep(workload{}, 0);
	std::printf("t2: %zu cuts over %llu mutations, %zu kept unacknowledged writes\n", t.cuts, (unsigned long long)t.total, t.partial);
}

// --- T3: a failed barrier --------------------------------------------------------------------

void t3() {
	std::size_t lost = 0, kept = 0, dropped = 0;
	for (const bool keep : {false, true}) {
		for (std::uint64_t seed = 0; seed < 8; ++seed) {
			fl::filesystem fs, fs2;
			fl::io io(fs), io2(fs2);
			state_t before, after;
			{
				host h(io);
				kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("t3"));
				kv_index::options o2 = logged_options(h.sealer);
				o2.log_group = group + 1;
				kv_index mate = kv_index::create(io2, o2, uuid_of("t3-mate"));  // a loop-mate
				CHECK(ix.apply(tx({replace("k0", "a")}), {}).result == verdict::accepted);
				ix.commit();  // the log through it, the edit, then the checkpoint record
				while (h.sealer.turn()) {}
				before = state_of(ix);
				const transaction b = tx({replace("k1", "b")}), c = tx({replace("k2", "c"), erase("k0")});
				CHECK(ix.apply(b, {}).result == verdict::accepted);
				CHECK(ix.apply(c, {}).result == verdict::accepted);
				CHECK(mate.apply(tx({replace("m", "1")}), {}).result == verdict::accepted);
				after = before;
				apply_to(after, b);
				apply_to(after, c);
				const files::position pc = ix.applied();
				fs.add_fault({fl::op::sync, 1, EIO, false, keep});
				CHECK(throws([&] { h.sealer.turn(); }));  // the barrier fails: fail-stop
				fs.clear_faults();
				CHECK(h.sealer.failed());
				CHECK(throws_as<outcome_unknown>([&] { ix.await_durable(pc); }));
				CHECK(ix.logged_visible() == 1);  // no acknowledgement
				// Every index on the loop fences: the writer and its loop-mate.
				CHECK(throws_as<index_fenced>([&] { (void)ix.apply(tx({replace("k3", "d")}), {}); }));
				CHECK(throws_as<index_fenced>([&] { (void)mate.apply(tx({replace("m", "2")}), {}); }));
				CHECK(throws_as<index_fenced>([&] { ix.commit(); }));
			}
			// The reopen, then a power loss: the turn's writes all present or all absent, or log_lost.
			for (int round = 0; round < 2; ++round) {
				if (round == 1) { fs.crash(seed); }
				try {
					host h(io);
					kv_index ix = kv_index::open(io, logged_options(h.sealer));
					const state_t got = state_of(ix);
					CHECK(got == before || got == after);
					(got == after ? kept : dropped) += 1;
					if (got != before && got != after) { std::fprintf(stderr, "t3 keep %d seed %llu round %d: a partial turn\n", int(keep), (unsigned long long)seed, round); }
				} catch (const log_lost&) {
					++lost;
				}
			}
		}
	}
	std::printf("t3: %zu reopens kept the failed turn, %zu dropped it, %zu reported log_lost\n", kept, dropped, lost);
}

// --- T5: log damage below the head ------------------------------------------------------------

void t5() {
	// Each case on its own copy: two applies, each committed (its checkpoint record follows it).
	const auto build = [](fl::io& io) {
		host h(io);
		kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("t5"));  // generation 1
		CHECK(ix.apply(tx({replace("k0", "a")}), {}).result == verdict::accepted);
		ix.commit();
		while (h.sealer.turn()) {}
		CHECK(ix.apply(tx({replace("k1", "b")}), {}).result == verdict::accepted);
		ix.commit();  // the head names record 3, after the checkpoint record at 2
		while (h.sealer.turn()) {}
	};
	// Another index on the same group: its checkpoint record names this one's UUID.
	{
		fl::filesystem fs, other;
		fl::io io(fs), oio(other);
		build(io);
		host h(io);
		CHECK(throws_as<log_mismatch>([&] { (void)kv_index::create(oio, logged_options(h.sealer), uuid_of("t5-other")); }));
	}
	// An index whose attribute names this host and group, joined on a host of the same identity
	// elsewhere: the group's checkpoint record carries another UUID.
	{
		fl::filesystem fs, other;
		fl::io io(fs), oio(other);
		build(io);
		{
			host oh(oio);
			kv_index b = kv_index::create(oio, logged_options(oh.sealer), uuid_of("t5-other"));
			while (oh.sealer.turn()) {}
		}
		host h(io);
		CHECK(throws_as<log_mismatch>([&] { (void)kv_index::open(oio, logged_options(h.sealer)); }));
	}
	// A fallback open at the first generation: its head is older than the log's checkpoint.
	{
		fl::filesystem fs;
		fl::io io(fs);
		build(io);
		host h(io);
		CHECK(throws_as<log_lost>([&] { (void)kv_index::open(io, logged_options(h.sealer), 1); }));
	}
	// The log's turns after the first commit rolled back (the group still stored): the head names
	// records the log lacks, which only the cross-check against the head sees (D6.4, M-d).
	{
		fl::filesystem fs;
		fl::io io(fs);
		std::map<std::string, std::string> snapshot;
		const auto turn_files = [&] {
			std::vector<std::string> names;
			for (auto c = io.scan_directory(); auto name = c->next();) {
				if (name->starts_with(host_view::prefix) && name->find("-turns-") != std::string::npos) { names.push_back(*name); }
			}
			return names;
		};
		{
			host h(io);
			kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("t5"));
			CHECK(ix.apply(tx({replace("k0", "a")}), {}).result == verdict::accepted);
			ix.commit();
			while (h.sealer.turn()) {}
			for (const auto& name : turn_files()) {
				auto f = io.open_existing_read_only(name);
				std::string bytes(f->size(), '\0');
				f->read_at(0, std::span(bytes.data(), bytes.size()));
				snapshot[name] = std::move(bytes);
			}
			CHECK(ix.apply(tx({replace("k1", "b")}), {}).result == verdict::accepted);
			ix.commit();  // the head names the batch after the snapshot
			while (h.sealer.turn()) {}
		}
		CHECK(!snapshot.empty() && turn_files().size() == snapshot.size());
		for (const auto& [name, bytes] : snapshot) {
			auto f = io.open_existing(name);
			f->write_at(0, bytes);
			f->sync();
		}
		host h(io);
		CHECK(h.table.status(group) == jr::GroupStatus::stored);
		CHECK(throws_as<log_lost>([&] { (void)kv_index::open(io, logged_options(h.sealer)); }));
	}
	// The log's segments gone: the head names records the log lacks.
	{
		fl::filesystem fs;
		fl::io io(fs);
		build(io);
		std::vector<std::string> turns;
		for (auto c = io.scan_directory(); auto name = c->next();) {
			if (name->starts_with(host_view::prefix) && name->find("-turns-") != std::string::npos) { turns.push_back(*name); }
		}
		CHECK(!turns.empty());
		for (const auto& name : turns) { io.remove(name); }
		io.sync_directory();
		host h(io);
		CHECK(throws_as<log_lost>([&] { (void)kv_index::open(io, logged_options(h.sealer)); }));
	}
}

// --- T5d: double damage past the head's checkpoint ----------------------------------------------

// A damaged block whose next block's header, its manifest, is damaged too, with acknowledged turns
// after it (journal's double damage): no crash leaves that header, so the reopen keeps every
// acknowledged write or refuses with log_lost, never a silent prefix.
void t5d() {
	fl::filesystem fs;
	fl::io io(fs);
	state_t acked;
	std::uint64_t segment = 0, block = 0, end = 0;
	try {
		host h(io);
		kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("t5d"));
		const auto write = [&](const std::string& key, const std::string& value) {
			CHECK(ix.apply(tx({replace(key, value)}), {}).result == verdict::accepted);
			while (h.sealer.turn()) {}
			acked[key] = value;
		};
		write("k0", "a");
		ix.commit();  // the head names k0's batch; the writes below are only in the log
		while (h.sealer.turn()) {}
		write("big", std::string(6000, 'b'));  // ends in `block`, which later turns share
		block = h.driver.log().position() / 4096;
		end = h.driver.log().position();
		for (int i = 0; h.driver.log().position() / 4096 == block; ++i) { write("s" + std::to_string(i), "c"); }
		segment = h.driver.log().segment();
		CHECK(h.driver.log().position() / 4096 == block + 1);
		fs.power_off_after(0);  // the process dies here: nothing after the last turn reaches the disk
	} catch (const std::exception&) {
	}
	fs.power_on();
	CHECK(end % 4096 > 400);  // the big record's last fragment holds the first flip
	std::string name;
	for (auto c = io.scan_directory(); auto n = c->next();) {
		if (n->starts_with(host_view::prefix) && n->ends_with(jr::turn_log_detail::segment_name(segment))) { name = *n; }
	}
	CHECK(!name.empty());
	{
		auto f = io.open_existing(name);
		for (const std::uint64_t at : {block * 4096 + end % 4096 / 2, (block + 1) * 4096 + 10}) {  // the fragment, the next header
			char byte = 0;
			f->read_at(at, std::span(&byte, 1));
			byte = char(byte ^ 0x10);
			f->write_at(at, std::string_view(&byte, 1));
		}
		f->sync();
	}
	host h(io);
	bool refused = false;
	try {
		kv_index ix = kv_index::open(io, logged_options(h.sealer));
		for (const auto& [key, value] : acked) { CHECK(ix.get(key) == value); }
	} catch (const log_lost&) {
		refused = true;
	}
	std::printf("t5d: %zu acknowledged writes; the reopen %s\n", acked.size(), refused ? "refused the group (log_lost)" : "kept them");
}

// --- T5b: a bounded group -----------------------------------------------------------------------

// Damage to one block of the log leaves the group bounded (journal's lost-bound.md): the bound is the
// highest sequence the block holds of it, and the index continues when its head holds the group through it.

// A log of k0 (committed, with its checkpoint record) and `writes` more batches, each acknowledged by
// its turn, with no checkpoint after them. The head is committed after write `commit_after` (-1:
// stays at k0) and its checkpoint record never reaches the log: the stop of a crash before the turn
// that would carry it. The writes after `commit_after` are not made.
struct bounded_log {
	std::vector<std::uint64_t> start, end;  // the log position before and after each write
	std::uint64_t segment = 0;
	state_t acked;
};
bounded_log bounded_build(fl::filesystem& fs, int writes, int commit_after) {
	fl::io io(fs);
	bounded_log out;
	try {
		host h(io);
		kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("t5b"));
		const auto write = [&](const std::string& key, const std::string& value) {
			out.start.push_back(h.driver.log().position());
			CHECK(ix.apply(tx({replace(key, value)}), {}).result == verdict::accepted);
			while (h.sealer.turn()) {}
			out.end.push_back(h.driver.log().position());
			out.acked[key] = value;
		};
		write("k0", "a");
		ix.commit();
		while (h.sealer.turn()) {}
		for (int i = 0; i < writes; ++i) {
			write("s" + std::to_string(i), std::string(100, 'v'));
			if (i == commit_after) {
				ix.commit();
				break;
			}
		}
		out.segment = h.driver.log().segment();
		fs.power_off_after(0);
	} catch (const std::exception&) {
	}
	fs.power_on();
	return out;
}

// Opens the damaged log and reports whether the index kept every acknowledged write, or refused
// with log_lost. The group's status before the open and after it is checked against `bounded`.
enum class outcome { kept, lost };
outcome bounded_open(fl::filesystem& fs, const bounded_log& log, std::uint64_t block, bool expect_bounded) {
	fl::io io(fs);
	std::string name;
	for (auto c = io.scan_directory(); auto n = c->next();) {
		if (n->starts_with(host_view::prefix) && n->ends_with(jr::turn_log_detail::segment_name(log.segment))) { name = *n; }
	}
	CHECK(!name.empty());
	{
		auto f = io.open_existing(name);
		const std::uint64_t at = block * 4096 + 1700;
		char byte = 0;
		f->read_at(at, std::span(&byte, 1));
		byte = char(byte ^ 0x10);
		f->write_at(at, std::string_view(&byte, 1));
		f->sync();
	}
	host h(io);
	CHECK((h.table.status(group) == jr::GroupStatus::bounded) == expect_bounded);
	try {
		kv_index ix = kv_index::open(io, logged_options(h.sealer));
		for (const auto& [key, value] : log.acked) { CHECK(ix.get(key) == value); }
		return outcome::kept;
	} catch (const log_lost&) {
		CHECK(h.table.status(group) == jr::GroupStatus::lost);
		return outcome::lost;
	}
}

void t5b() {
	constexpr int writes = 120;
	// The writes' positions, from a run that stops nowhere; B is the first block a write straddles
	// (starts in it, ends in the next) past the middle one, and that write's sequence is B's bound.
	fl::filesystem probe;
	const bounded_log plan = bounded_build(probe, writes, writes - 1);
	CHECK(plan.start.size() == std::size_t(writes) + 1);
	int straddle = -1;
	for (int i = writes / 2; i < writes && straddle < 0; ++i) {
		if (plan.start[i + 1] / 4096 + 1 == plan.end[i + 1] / 4096) { straddle = i; }
	}
	CHECK(straddle > 0);
	const std::uint64_t block = plan.start[straddle + 1] / 4096;
	// The head at k0, below the bound: the index loses the group.
	{
		fl::filesystem fs;
		const bounded_log log = bounded_build(fs, writes, -1);
		CHECK(bounded_open(fs, log, block, true) == outcome::lost);
		fl::io io(fs);
		host h(io);
		CHECK(h.table.status(group) == jr::GroupStatus::lost);  // durably
	}
	// The head at the bound's own write holds that record's whole batch (a commit seals it): kept.
	{
		fl::filesystem fs;
		const bounded_log log = bounded_build(fs, writes, straddle);
		CHECK(bounded_open(fs, log, block, true) == outcome::kept);
	}
	// The head one write past the bound: kept, with the record after the bound replayed or skipped.
	{
		fl::filesystem fs;
		const bounded_log log = bounded_build(fs, writes, straddle + 1);
		CHECK(bounded_open(fs, log, block, true) == outcome::kept);
	}
	// The head past the bound: every acknowledged write is there.
	{
		fl::filesystem fs;
		const bounded_log log = bounded_build(fs, writes, writes - 1);
		CHECK(bounded_open(fs, log, block, true) == outcome::kept);
	}
}

// --- T7: no_space at replay ---------------------------------------------------------------------

void t7() {
	fl::filesystem fs;
	fl::io io(fs);
	constexpr int n = 12;
	const std::vector<state_t> prefixes = prefixes_of(0, n, 300);
	{
		host h(io);
		kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("t7"));
		while (h.sealer.turn()) {}
	}
	// What the index's files hold, read by an open with nothing to replay; then the run, never
	// checkpointed, and a capacity just above the files: replay's first flush has no room.
	std::uint64_t held = 0;
	{
		byte_budget probe(~std::uint64_t(0));
		host h(io);
		kv_index::options o = logged_options(h.sealer);
		o.storage = &probe;
		kv_index ix = kv_index::open(io, o);
		held = probe.used();
	}
	{
		host h(io);
		kv_index ix = kv_index::open(io, logged_options(h.sealer));
		for (int i = 0; i < n; ++i) { CHECK(ix.apply(step(i, 300), {}).result == verdict::accepted); }
		while (h.sealer.turn()) {}
		CHECK(ix.logged_visible() == std::uint64_t(n));
	}
	{
		byte_budget tight(held + 64);
		host h(io);
		kv_index::options o = logged_options(h.sealer);
		o.storage = &tight;
		bool full = false;
		try {
			(void)kv_index::open(io, o);
		} catch (const std::system_error& e) {
			full = e.code() == std::errc::no_space_on_device;
		}
		CHECK(full);
	}
	{
		host h(io);
		kv_index ix = kv_index::open(io, logged_options(h.sealer));
		CHECK(state_of(ix) == prefixes[n]);
	}
}

// --- T7b: replay under defer_io into a smaller buffer, owed flushes, a power-off sweep -----------

void t7b() {
	constexpr int n = 30, more = 4;
	constexpr std::size_t pad = 200;
	const std::vector<state_t> prefixes = prefixes_of(0, n + more, pad);
	// The run: a large buffer, every transaction acknowledged, nothing checkpointed.
	const auto build = [&](fl::filesystem& fs, fl::io& io) {
		host h(io);
		kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("t7b"));
		for (int i = 0; i < n; ++i) {
			CHECK(ix.apply(step(i, pad), {}).result == verdict::accepted);
			if (i % 4 == 3) { h.sealer.turn(); }
		}
		while (h.sealer.turn()) {}
		return fs.mutations();
	};
	// The replay meets flush_owed and refreshes; then more writes, answered as a host would.
	std::size_t owed = 0;
	const auto replay = [&](fl::io& io, std::size_t& acked) {
		host h(io);
		kv_index::options o = logged_options(h.sealer);
		o.defer_io = true;
		o.buffer_share = 2048;
		kv_index ix = kv_index::open(io, o);
		acked = n;
		std::vector<files::position> positions;
		for (int i = n; i < n + more; ++i) {
			verdict v = ix.apply(step(i, pad), {});
			for (int round = 0; v.result == verdict::flush_owed && round < 4; ++round) {
				++owed;
				ix.refresh();
				v = ix.apply(step(i, pad), {});
			}
			CHECK(v.result == verdict::accepted);
			positions.push_back(ix.applied());
		}
		while (h.sealer.turn()) {}
		for (const auto& p : positions) { acked += p.index <= ix.log_synced(); }
		ix.check_in();
	};
	std::uint64_t total = 0;
	{
		fl::filesystem fs;
		fl::io io(fs);
		const std::uint64_t start = build(fs, io);
		std::size_t acked = 0;
		replay(io, acked);
		CHECK(acked == std::size_t(n + more));
		total = fs.mutations() - start;
	}
	std::size_t cases = 0;
	for (std::uint64_t k = 0; k <= total; ++k) {
		for (std::uint64_t seed = 0; seed < 2; ++seed) {
			fl::filesystem fs;
			fl::io io(fs);
			build(fs, io);
			std::size_t acked = n;
			fs.power_off_after(k);
			try {
				replay(io, acked);
			} catch (const std::exception&) {
			}
			fs.crash(seed + 17 * k);
			try {
				host h(io);
				kv_index ix = kv_index::open(io, logged_options(h.sealer));
				const std::size_t p = prefix_of(prefixes, acked, state_of(ix));
				if (p >= prefixes.size()) { std::fprintf(stderr, "t7b cut %llu seed %llu: no prefix from %zu\n", (unsigned long long)k, (unsigned long long)seed, acked); }
				CHECK(p < prefixes.size());
			} catch (const std::exception& e) {
				std::fprintf(stderr, "t7b cut %llu seed %llu: recovery threw: %s\n", (unsigned long long)k, (unsigned long long)seed, e.what());
				CHECK(!"t7b recovery threw");
			}
			++cases;
		}
	}
	CHECK(owed > 0);
	std::printf("t7b: %zu cases over %llu mutations, %zu owed flushes\n", cases, (unsigned long long)total, owed);
}

// --- T8: a command past the limit streams as chunks, and the turn budget -----------------------

void t8() {
	// The smallest segment that holds two 32 KiB commands with their framing: 19 blocks.
	jr::TurnLogOptions g = geometry();
	g.segment_bytes = 19 * 4096;
	fl::filesystem fs, fs2;
	fl::io io(fs), io2(fs2);
	host h(io, g);
	kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("t8"));
	kv_index::options o2 = logged_options(h.sealer);
	o2.log_group = group + 1;
	kv_index mate = kv_index::create(io2, o2, uuid_of("t8-mate"));
	while (h.sealer.turn()) {}  // the joins' records
	// Past command_bytes: accepted, as two chunk records of a turn each, the last one its position.
	const std::uint64_t s0 = ix.log_synced();
	CHECK(ix.apply(tx({replace("big", std::string(small_command, 'x'))}), {}).result == verdict::accepted);
	CHECK(ix.applied() == (files::position{s0 + 2, 1}) && ix.get("big"));
	while (h.sealer.turn()) {}
	CHECK(ix.log_synced() == s0 + 2);
	// Two loop-mates each near command_bytes: the log's admission bound (rocksdb-parity D7) holds
	// one turn's room, so the second join waits, writing the first one's turn inline.
	const std::string near(small_command - 64, 'y');
	const auto barriers = [&] { return h.driver.log().stats().barriers; };
	CHECK(ix.apply(tx({replace("a", near)}), {}).result == verdict::accepted);
	const std::uint64_t b0 = barriers();
	CHECK(mate.apply(tx({replace("b", near)}), {}).result == verdict::accepted);
	CHECK(barriers() == b0 + 1 && ix.log_synced() == s0 + 3 && mate.log_synced() == 1);
	CHECK(h.sealer.turn());
	CHECK(barriers() == b0 + 2 && ix.log_synced() == s0 + 3 && mate.log_synced() == 2 && !h.sealer.turn());
}

// --- T10: runtime refusals leave no trace in the log ---------------------------------------------

void t10() {
	fl::filesystem fs;
	fl::io io(fs);
	constexpr int n = 6;
	state_t expected{{"k0", "a"}};
	{
		host h(io);
		kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("t10"));
		CHECK(ix.apply(tx({replace("k0", "a")}), {}).result == verdict::accepted);
		ix.commit();  // k0 in a segment
		while (h.sealer.turn()) {}
	}
	std::vector<std::string> names;
	for (auto c = io.scan_directory(); auto name = c->next();) { names.push_back(*name); }
	std::uint64_t held = 0;
	{
		byte_budget probe(~std::uint64_t(0));
		host h(io);
		kv_index::options o = logged_options(h.sealer);
		o.storage = &probe;
		kv_index ix = kv_index::open(io, o);  // the checkpoint covers the log: the files alone
		held = probe.used();
	}
	{
		byte_budget storage(held + (8 << 10));
		host h(io);
		kv_index::options o = logged_options(h.sealer);
		o.storage = &storage;
		o.eager_segments = false;  // k0's lookup reads its segment inside stage 1
		kv_index ix = kv_index::open(io, o);
		// A stage 1 whose segment read fails (k0's first lookup) throws, rolled back and never logged.
		for (const auto& name : names) {
			if (name.starts_with("seg-")) { fs.add_media_fault(name, fl::media::read_error, 0, ~std::uint64_t(0) >> 1); }
		}
		CHECK(throws([&] { (void)ix.apply(tx({replace("k0", "thrown", 1)}), {}); }));
		CHECK(fs.media_hits() > 0);
		fs.clear_faults();
		CHECK(ix.heal().empty());  // the file reads whole again
		// no_space and a version conflict: refused before the log.
		CHECK(ix.apply(tx({replace("huge", std::string(12000, 'h')), replace("huge2", std::string(12000, 'i'))}), {}).result == verdict::no_space);
		CHECK(ix.apply(tx({replace("k0", "x", 5)}), {}).result == verdict::version_conflict);
		const files::position before = ix.applied();
		for (int i = 0; i < n; ++i) {
			CHECK(ix.apply(step(i), {}).result == verdict::accepted);
			apply_to(expected, step(i));
		}
		CHECK(ix.applied().index > before.index && ix.applied().applied == std::uint64_t(n));  // one record, the refused ones absent
		while (h.sealer.turn()) {}
	}
	fs.crash(3);
	{
		host h(io);
		kv_index ix = kv_index::open(io, logged_options(h.sealer));
		CHECK(state_of(ix) == expected && !ix.get("huge") && !ix.get("huge2"));
	}
}

// --- served: the loop, group commit, a checkpointing writer and a reader (run under TSan) ----

void served() {
	constexpr int writers = 4, n = 600;
	fl::filesystem fs;
	fl::io io(fs);
	host h(io);
	std::thread loop([&] { h.sealer.serve(); });
	{
		kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("served"));
		kv_index::reader_handle handle = ix.reader();
		std::mutex owner;  // the writers take turns as the index's owner; acknowledgements wait outside it
		std::atomic<bool> stop{false};
		std::atomic<std::uint64_t> reads{0};
		std::thread reader([&] {
			std::uint64_t last = 0;
			do {  // at least one read, however late the thread starts
				const std::uint64_t v = handle.visible();
				CHECK(v >= last);
				last = v;
				reads.fetch_add(1);
			} while (!stop.load());
		});
		std::vector<std::thread> ts;
		for (int w = 0; w < writers; ++w) {
			ts.emplace_back([&, w] {
				const std::string key = "w" + std::to_string(w);
				for (int i = 1; i <= n; ++i) {
					files::position at;
					{
						const std::lock_guard lock(owner);
						CHECK(ix.apply(tx({replace(key, std::to_string(i))}), {}).result == verdict::accepted);
						at = ix.applied();
						if (w == 0 && i % 150 == 0) { ix.commit(); }  // a checkpoint among the others' acknowledgements
						if (w == 1 && i % 200 == 0) { ix.refresh(); }
					}
					ix.await_durable(at);
					// Acknowledged: the writer reads its own write.
					const auto got = handle.live().at.get(key);
					CHECK(got && std::stoi(*got) >= i);
				}
			});
		}
		for (auto& t : ts) { t.join(); }
		{
			const std::lock_guard lock(owner);
			ix.commit();
			CHECK(ix.log_synced() >= ix.applied().index && handle.visible() == std::uint64_t(writers * n));
		}
		stop = true;
		reader.join();
		CHECK(reads.load() > 0);
	}
	h.sealer.stop();
	loop.join();
	// After the join: the loop may still write the commit's checkpoint record until then.
	std::printf("served: %llu turns for %d transactions\n", (unsigned long long)h.driver.log().stats().turns, writers * n);
}

// --- rival: a wait whose record another thread's turn wrote ------------------------------------

// No loop serves the turns, and another thread's turn, slowed at its sync, holds the writer's
// record when the writer starts to wait: the writer's own turn then writes nothing, and its wait
// returns once the other turn makes the record durable.
void rival() {
	fl::filesystem fs;
	fl::io io(fs);
	host h(io);
	kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("rival"));
	while (h.sealer.turn()) {}  // the join's records
	for (int round = 0; round < 4; ++round) {
		CHECK(ix.apply(tx({replace("a", std::to_string(round))}), {}).result == verdict::accepted);
		fs.sync_latency(std::chrono::milliseconds(100));
		std::thread other([&] { (void)h.sealer.turn(); });
		std::this_thread::sleep_for(std::chrono::milliseconds(20));  // the other turn is in its sync
		std::string error;
		try {
			ix.await_durable(ix.applied());
		} catch (const std::exception& e) {
			error = e.what();
		}
		other.join();
		fs.sync_latency({});
		if (!error.empty()) {
			std::fprintf(stderr, "rival round %d: %s\n", round, error.c_str());
			++failures;
			break;
		}
		CHECK(ix.log_synced() == ix.applied().index);
	}
}

// --- lag: a writer that outruns slow barriers (D4's window, D107) ------------------------------

// Records close many times per barrier unless apply waits: the log stays within one turn in
// flight and the records its admission bound holds (rocksdb-parity D7), so the ack=none window is
// one barrier plus one turn and the unsealed bytes one turn's room.
void lag() {
	constexpr int n = 4000;
	fl::filesystem fs;
	fl::io io(fs);
	host h(io);
	std::thread loop([&] { h.sealer.serve(); });
	std::uint64_t worst = 0, records = 0;
	{
		kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("lag"));
		fs.sync_latency(std::chrono::milliseconds(2));
		const std::string value(1000, 'v');  // about 30 transactions per 32 KiB record
		for (int i = 0; i < n; ++i) {
			CHECK(ix.apply(tx({replace("k" + std::to_string(i % 64), value)}), {}).result == verdict::accepted);
			const std::uint64_t synced = ix.log_synced(), at = ix.applied().index;
			worst = std::max(worst, at > synced ? at - synced : 0);
		}
		ix.await_durable(ix.applied());
		records = ix.applied().index;
		fs.sync_latency({});
	}
	h.sealer.stop();
	loop.join();
	const std::uint64_t turns = h.driver.log().stats().turns;
	std::printf("lag: %d transactions, %llu records, %llu turns, worst lag %llu records\n", n, (unsigned long long)records, (unsigned long long)turns,
		(unsigned long long)worst);
	CHECK(records > 64);  // the writer closed records throughout
	// In flight and admitted, each at most the bound's records: those a full command closed (over
	// half a command each), one a pass closed, and a turn's first, which may pass the bound.
	CHECK(worst <= 2 * (h.sealer.admission_bound() / jr::turn_log_detail::record_cost(small_command / 2) + 2));
}

// --- wake, wake_retry: room a discharge frees wakes the bound's waiters (rocksdb-parity D7) ---

// Two groups on one loop, the test playing the loop (served, its turns written by hand), so no
// turn wakes a waiter unless the test writes one.
struct loopmates {
	static constexpr std::uint64_t command = 96 << 10;  // 80 KB and 60 KB records: two pass the bound (about 124 KiB)
	fl::filesystem hfs;
	jr::Host table;
	turn_sealer sealer;
	std::vector<std::unique_ptr<fl::filesystem>> fss;
	std::vector<std::unique_ptr<fl::io>> ios;
	loopmates() : table(std::make_shared<fl::io>(hfs), host_identity(), jr::HostOptions{1, geometry()}), sealer(table, 0, host_identity(), geometry(), command) {}
	kv_index make(std::uint64_t g) {
		fss.push_back(std::make_unique<fl::filesystem>());
		ios.push_back(std::make_unique<fl::io>(*fss.back()));
		kv_index::options o;
		o.keyed = true;
		o.log = &sealer;
		o.log_group = g;
		o.command_bytes = command;
		o.auto_merge = false;
		return kv_index::create(*ios.back(), o, uuid_of(("mate-" + std::to_string(g)).c_str()));
	}
};

// Whether `pred` holds before a deadline: the deadline bounds a failure, it orders nothing.
template <class P>
bool within(P pred) {
	const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (!pred()) {
		if (std::chrono::steady_clock::now() > end) { return false; }
		std::this_thread::yield();
	}
	return true;
}

// X (group 1) joins 80 KB and returns (ack none), its record unsealed; A (group 2) joins 60 KB
// past the bound and waits. X's index is destroyed: detach_log drops its charge. No turn is
// written after it, so the drop's discharge is A's only wake.
void wake() {
	loopmates m;
	std::optional<kv_index> x(m.make(1));
	kv_index a = m.make(2);
	while (m.sealer.turn()) {}
	m.sealer.served(true);
	CHECK(x->apply(tx({add("x", std::string(80000, 'x'))}), {}).result == verdict::accepted);
	std::atomic<bool> done{false};
	std::thread t([&] {
		CHECK(a.apply(tx({add("a", std::string(60000, 'a'))}), {}).result == verdict::accepted);
		done = true;
	});
	CHECK(within([&] { return m.sealer.waiting() == 1; }));
	const std::uint64_t turns = m.sealer.turns_written();
	x.reset();  // detach_log: unseal, drop_charges
	const bool returned = within([&] { return done.load(); });
	CHECK(returned);
	CHECK(m.sealer.turns_written() == turns);
	if (!returned) { m.sealer.wake(); }  // frees the writer, so the case fails rather than hangs
	t.join();
	while (m.sealer.turn()) {}
	CHECK(m.sealer.admitted() == 0);
	m.sealer.served(false);
}

// A (group 1) charges 80 KB; between its charge and its pass check (the seam), B (group 2) waits
// for the bound and a pass begins. A's join gives its charge back and retries behind B, and the
// pass has nothing to write, so the retry's discharge is B's only wake. Then A waits for B's
// record to seal, and the test's next turn seals it.
void wake_retry() {
	loopmates m;
	kv_index a = m.make(1), b = m.make(2);
	while (m.sealer.turn()) {}
	m.sealer.served(true);
	std::atomic<bool> armed{true}, a_done{false}, b_done{false};
	std::thread bt, pass;
	const std::uint64_t turns = m.sealer.turns_written();
	m.sealer.admit_seam = [&] {
		if (!armed.exchange(false)) { return; }
		bt = std::thread([&] {
			CHECK(b.apply(tx({add("b", std::string(60000, 'b'))}), {}).result == verdict::accepted);
			b_done = true;
		});
		CHECK(within([&] { return m.sealer.waiting() == 1; }));
		const std::uint64_t p = m.sealer.pass();
		pass = std::thread([&] { (void)m.sealer.turn(); });  // stops at A's sealer, behind A's lock
		CHECK(within([&] { return m.sealer.pass() > p; }));
	};
	std::thread at([&] {
		CHECK(a.apply(tx({add("a", std::string(80000, 'a'))}), {}).result == verdict::accepted);
		a_done = true;
	});
	const bool returned = within([&] { return b_done.load(); });
	CHECK(returned);
	CHECK(m.sealer.turns_written() == turns);
	CHECK(within([&] {
		if (returned) { (void)m.sealer.turn(); }  // seals B's record: A's room
		return a_done.load();
	}));
	// Frees the writers if a wake was lost, so the case fails rather than hangs.
	while (!a_done || !b_done) {
		m.sealer.wake();
		(void)m.sealer.turn();
	}
	at.join();
	bt.join();
	pass.join();
	while (m.sealer.turn()) {}
	CHECK(m.sealer.admitted() == 0);
	m.sealer.served(false);
}

// --- T6: joining and leaving (D7) ---------------------------------------------------------

// An open of the T6 index, or its create when no create was committed (a crash inside it).
kv_index open_t6(fl::io& io, const kv_index::options& o) {
	try {
		return kv_index::open(io, o);
	} catch (const index_not_created&) {
		return kv_index::create(io, o, uuid_of("t6"));
	}
}

// Two lives of one index: created (the join), written and closed (the leave); opened again (the
// reopen of a closed group) from step `from`, written and closed. `acked` counts the prefix
// whose records are durable.
void t6_run(fl::io& io, int from, int n, std::vector<files::position>& positions, std::size_t& acked) {
	const auto ack = [&](const kv_index& ix, bool all) {
		const std::uint64_t synced = ix.log_synced();
		while (acked < positions.size() && (all || positions[acked].index <= synced)) { ++acked; }
	};
	for (int life = 0; life < 2; ++life) {
		host h(io);
		kv_index ix = open_t6(io, logged_options(h.sealer));
		for (int i = from + life * n / 2; i < from + (life + 1) * n / 2; ++i) {
			if (ix.apply(step(i), {}).result != verdict::accepted) { throw std::runtime_error("not accepted"); }
			positions.push_back(ix.applied());
			if (i % 3 == 2) { h.sealer.turn(); }
			ack(ix, false);
		}
		ix.close();  // the leave: every batch durable under the table's record
		ack(ix, true);
	}
}

void t6() {
	constexpr int n = 12, more = 6;
	// The states: the group closed in the table after a leave, open again after a reopen; the
	// attribute names its host and group, so another index, host or group is refused (D6.2, N6).
	{
		fl::filesystem fs, other;
		fl::io io(fs), oio(other);
		std::vector<files::position> positions;
		std::size_t acked = 0;
		t6_run(io, 0, n, positions, acked);
		CHECK(acked == std::size_t(n));
		host h(io);
		CHECK(h.table.status(group) == jr::GroupStatus::closed && h.table.entry(group)->base > 0);
		CHECK(throws_as<log_mismatch>([&] { (void)kv_index::create(oio, logged_options(h.sealer), uuid_of("t6-other")); }));
		kv_index::options moved = logged_options(h.sealer);
		moved.log_group = group + 1;
		CHECK(throws_as<log_mismatch>([&] { (void)kv_index::open(io, moved); }));
		kv_index::options plain;
		plain.keyed = true;
		CHECK(throws_as<log_mismatch>([&] { (void)kv_index::open(io, plain); }));
		const std::uint64_t base = h.table.entry(group)->base;
		kv_index ix = kv_index::open(io, logged_options(h.sealer));
		CHECK(state_of(ix) == prefixes_of(0, n, 0).back());
		// A new host's table retires the close's sequence + 1, so the record restages past it.
		CHECK(h.sealer.retired(group) == base + 1);
		CHECK(h.table.status(group) == jr::GroupStatus::stored && h.sealer.turn() && h.driver.sequence(group) == base + 2);
		CHECK(ix.apply(tx({replace("k0", "z")}), {}).result == verdict::accepted && ix.applied().index == base + 3);
	}
	{
		// Another host: its table and log live elsewhere, and its identity differs.
		fl::filesystem fs, elsewhere;
		fl::io io(fs), eio(elsewhere);
		std::vector<files::position> positions;
		std::size_t acked = 0;
		t6_run(io, 0, 2, positions, acked);
		jr::Identity id = host_identity();
		id[0] ^= 1;
		jr::Host foreign(std::make_shared<host_view>(eio), id, jr::HostOptions{1, geometry()});
		turn_sealer foreign_loop(foreign, 0, id, geometry(), small_command);
		CHECK(throws_as<log_mismatch>([&] { (void)kv_index::open(io, logged_options(foreign_loop)); }));
	}
	// A crash at every mutation of both lives, as a process crash and under power loss: the
	// windows between create_group, the attribute's edit and the first record; between the
	// leave's checkpoint and close_group; and between a reopen and its restaged record's barrier.
	const std::vector<state_t> prefixes = prefixes_of(0, n, 0);
	std::uint64_t total = 0;
	{
		fl::filesystem fs;
		fl::io io(fs);
		std::vector<files::position> positions;
		std::size_t acked = 0;
		t6_run(io, 0, n, positions, acked);
		total = fs.mutations();
	}
	std::size_t cases = 0, seen[4] = {};  // the group's status at each first recovery: none, stored, closed, lost
	for (std::uint64_t k = 0; k <= total; ++k) {
		for (int seed = -1; seed < 2; ++seed) {
			fl::filesystem fs;
			fl::io io(fs);
			std::vector<files::position> positions;
			std::size_t acked = 0;
			fs.power_off_after(k);
			try {
				t6_run(io, 0, n, positions, acked);
			} catch (const std::exception&) {
			}
			const auto cut = [&](std::uint64_t salt) {
				if (seed < 0) {
					fs.power_on();
				} else {
					fs.crash(std::uint64_t(seed) * 7919 + k * 31 + salt);
				}
			};
			cut(0);
			state_t expected;
			try {
				std::vector<files::position> again;
				std::size_t acked_again = 0;
				{
					host h(io);
					++seen[std::size_t(h.table.status(group))];
					kv_index ix = open_t6(io, logged_options(h.sealer));
					const state_t got = state_of(ix);
					const std::size_t p = prefix_of(prefixes, acked, got);
					if (p >= prefixes.size()) { std::fprintf(stderr, "t6 cut %llu seed %d: no prefix from %zu\n", (unsigned long long)k, seed, acked); }
					CHECK(p < prefixes.size());
					if (p >= prefixes.size()) { continue; }
					expected = got;
				}
				t6_run(io, 1000, more, again, acked_again);
				for (int i = 1000; i < 1000 + more; ++i) { apply_to(expected, step(i)); }
				CHECK(acked_again == std::size_t(more));
			} catch (const std::exception& e) {
				std::fprintf(stderr, "t6 cut %llu seed %d: recovery threw: %s\n", (unsigned long long)k, seed, e.what());
				CHECK(!"t6 recovery threw");
				continue;
			}
			cut(1);
			try {
				host h(io);
				kv_index ix = kv_index::open(io, logged_options(h.sealer));
				CHECK(state_of(ix) == expected);
			} catch (const std::exception& e) {
				std::fprintf(stderr, "t6 cut %llu seed %d: second recovery threw: %s\n", (unsigned long long)k, seed, e.what());
				CHECK(!"t6 second recovery threw");
				continue;
			}
			++cases;
		}
	}
	// Every status but lost occurs: the sweep reaches each of D7's windows.
	CHECK(seen[0] && seen[1] && seen[2]);
	std::printf("t6: %zu cases over %llu mutations; recovered none %zu, stored %zu, closed %zu\n", cases, (unsigned long long)total, seen[0], seen[1], seen[2]);
}

// A waiter across a close and a reopen on one host (journal's group_closed), and recovery over
// the sequence the closed life retired.
void t6w() {
	fl::filesystem fs;
	fl::io io(fs);
	const auto until = [](auto ready, auto each) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (!ready() && std::chrono::steady_clock::now() < deadline) {
			each();
			std::this_thread::yield();
		}
		return ready();
	};
	files::position old;
	{
		host h(io);
		std::uint64_t base = 0;
		{
			kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("t6w"));
			while (h.sealer.turn()) {}
			CHECK(ix.apply(tx({replace("k0", "a")}), {}).result == verdict::accepted);
			old = ix.applied();
			// The waiter blocks on turns another thread writes; this thread, the one that touched the
			// host's table first (journal checks it in debug builds), closes the index.
			h.sealer.served(true);
			std::atomic<int> outcome{0};  // 1 returned, 2 index_closed, 3 anything else
			std::atomic<bool> closed{false};
			std::thread waiter([&] {
				try {
					ix.await_durable(old);
					outcome = 1;
				} catch (const index_closed&) {
					outcome = 2;
				} catch (...) {
					outcome = 3;
				}
			});
			CHECK(until([&] { return h.sealer.waiting() == 1; }, [] {}));
			bool turned = false;
			std::thread loop([&] { turned = until([&] { return closed.load(); }, [&] { h.sealer.turn(); }); });
			ix.close();
			closed = true;
			loop.join();
			waiter.join();
			CHECK(turned);
			// Either the barrier returned it first or the close did: never anything else.
			CHECK(outcome == 1 || outcome == 2);
			h.sealer.served(false);
			base = h.table.entry(group)->base;
		}
		// Reopened on the same host: the earlier life's position is retired, so its wait is
		// index_closed, and the table's record restages past the retired sequence.
		kv_index ix = kv_index::open(io, logged_options(h.sealer));
		CHECK(throws_as<index_closed>([&] { ix.await_durable(old); }));
		while (h.sealer.turn()) {}
		CHECK(h.driver.sequence(group) == base + 2);
		CHECK(ix.apply(tx({replace("k1", "b")}), {}).result == verdict::accepted && ix.applied().index == base + 3);
		while (h.sealer.turn()) {}
		ix.await_durable(ix.applied());
	}
	// A new host recovers the reopened life over the gap: the restaged checkpoint, then its batch.
	host h(io);
	kv_index ix = kv_index::open(io, logged_options(h.sealer));
	CHECK((state_of(ix) == state_t{{"k0", "a"}, {"k1", "b"}}));
}

// --- M1: calls per acknowledgement in steady state -------------------------------------------

void m1() {
	fl::filesystem fs;
	fl::io io(fs);
	host h(io);
	kv_index ix = kv_index::create(io, logged_options(h.sealer), uuid_of("m1"));
	for (int i = 0; i < 8; ++i) {
		CHECK(ix.apply(step(i), {}).result == verdict::accepted);
		while (h.sealer.turn()) {}
	}
	using fl::op;
	const auto count = [&](op k) { return fs.operations(k); };
	const std::uint64_t writes = count(op::write), syncs = count(op::sync), dirs = count(op::sync_directory);
	const std::uint64_t names = count(op::create) + count(op::replace) + count(op::remove) + count(op::truncate);
	constexpr int acks = 32;
	int turns = 0;
	for (int i = 8; i < 8 + acks; ++i) {
		const verdict v = ix.apply(step(i), {});
		CHECK(v.result == verdict::accepted);
		while (h.sealer.turn()) { ++turns; }
		ix.await_durable(ix.applied());
	}
	// One turn per acknowledgement here (a closed loop of one writer): one write and one sync
	// each, and no create, rename, unlink, truncate or directory sync.
	CHECK(turns == acks);
	CHECK(count(op::write) - writes == std::uint64_t(acks) && count(op::sync) - syncs == std::uint64_t(acks));
	CHECK(count(op::sync_directory) == dirs && count(op::create) + count(op::replace) + count(op::remove) + count(op::truncate) == names);
	std::printf("m1: %d acknowledgements: %llu writes, %llu syncs, %llu namespace ops\n", acks, (unsigned long long)(count(op::write) - writes),
		(unsigned long long)(count(op::sync) - syncs), (unsigned long long)(count(op::create) + count(op::replace) + count(op::remove) + count(op::truncate) - names));
}

}  // namespace

int main(int argc, char** argv) {
	const std::vector<std::pair<std::string, void (*)()>> cases = {{"codec", codec}, {"t11", t11}, {"t12", t12}, {"t4", t4}, {"t1", t1}, {"t1r", t1r},
		{"t2", t2}, {"t3", t3}, {"t5", t5}, {"t5d", t5d}, {"t5b", t5b}, {"t7", t7}, {"t7b", t7b}, {"t6", t6}, {"t6w", t6w}, {"t8", t8}, {"t10", t10}, {"m1", m1}, {"served", served}, {"rival", rival}, {"lag", lag}, {"wake", wake}, {"wake_retry", wake_retry}, {"t9o", t9o}, {"views", views}};
	std::vector<std::string> wanted;
	for (int i = 1; i < argc; ++i) {
		if (std::string(argv[i]) == "--seeds" && i + 1 < argc) {
			t1_seeds = std::atoi(argv[++i]);
		} else {
			wanted.emplace_back(argv[i]);
		}
	}
	for (const auto& [name, fn] : cases) {
		if (!wanted.empty() && std::find(wanted.begin(), wanted.end(), name) == wanted.end()) { continue; }
		const int before = failures;
		fn();
		if (failures == before) { std::printf("%s: ok\n", name.c_str()); }
	}
	if (failures) { std::fprintf(stderr, "%d failures\n", failures); }
	return failures ? 1 : 0;
}
