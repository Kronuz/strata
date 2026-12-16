// strata::group's re-found through its marker (docs/design/refound.md, design step 2; C4). The
// marker's codec; `refound` on a lone voter, closed at its checkpoint and marked; a `none` write
// racing the close, refused with nothing written and replayed by the reopen; and every refusal
// of R, each leaving the index, the set and the journal byte-equal and the old group serving.
// `refound_test [case]` runs one case (ctest runs them all).
#include "world.hh"

#include "strata/group/refound.hh"

#include "consensus/transport/hello.h"

#include <array>
#include <cstdio>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace strata {
struct index_test_access {
	// The index's next commit rolls its manifest log over: a new log by rename, synced by the
	// directory's sync, which orders nothing on a plain macOS disk.
	template <class Ix>
	static void owe_rollover(Ix& ix) { ix.rollover_owed_ = true; }
};
}  // namespace strata

namespace {

using namespace group_test;

std::uint64_t cases = 0;
unsigned long long ull(std::uint64_t v) { return static_cast<unsigned long long>(v); }

// Every file on a disk, by name: what the process reads back.
std::map<std::string, std::string> bytes_of(fl::filesystem& fs) {
	fl::io io(fs);
	std::vector<std::string> names;
	for (auto c = io.scan_directory(); auto n = c->next();) { names.push_back(*n); }
	std::map<std::string, std::string> out;
	for (const auto& n : names) { out[n] = strata::index_detail::read_all(*io.open_existing(n)); }
	return out;
}

// A new group's target: its own cluster and configuration identities, a lone voter of node 1.
sg::refound_target fresh(cs::GroupId id) {
	strata::byte_budget unused{1};
	auto c = config(1, 1, unused);
	sg::refound_target t{id, std::move(c.options), j::Identity{'R', 'F', char('0' + id)}};
	t.options.configuration.cluster = cs::Identity{'N', 'C'};
	t.options.configuration.configuration = cs::Identity{'N', 'G', char('0' + id)};
	return t;
}

template <class T>
std::string error_of(const std::shared_ptr<started<T>>& s) {
	return s->done ? what(s->error) : "not done";
}
bool refused_error(const std::exception_ptr& e) {
	try {
		if (e) { std::rethrow_exception(e); }
	} catch (const sg::refound_refused&) {
		return true;
	} catch (...) {}
	return false;
}

std::shared_ptr<started<cs::LogBoundary>> refound_at(world& w, node& x, group_type& g, sg::refound_target t) {
	auto s = start(x.p->loop_ref(), sg::refound(g, std::move(t)));
	x.run();
	for (int i = 0; i < 400000 && !s->done; ++i) { w.step(); }
	return s;
}

bool written(world& w, node& x, group_type& g, const std::string& command) {
	auto s = start(x.p->loop_ref(), g.propose(command));
	x.run();
	for (int i = 0; i < 400000 && !s->done; ++i) { w.step(); }
	return check(s->done && !s->error, "the write '" + command + "' is acknowledged: " + error_of(s));
}

bool prepared(world& w, std::mt19937_64& gen, int writes) {
	const auto before = failures;
	if (!check(w.settle(), "the cluster settles")) { return false; }
	write_and_compact(w, gen, writes);
	return failures == before;
}

// A second lone-voter shard on node x's loop, host and chore, over its own directory.
struct shard {
	fl::filesystem dir;
	strata::byte_budget storage{std::uint64_t(1) << 30};
	std::map<std::uint64_t, blob::app::seen_entry> log;
	blob::app app;
	borrowed<group_type> g;

	shard(world& w, node& x, cs::GroupId id) {
		app.seen = &log;
		auto c = config(1, 1, storage);
		c.id = id;
		c.identity = j::Identity{'S', char('0' + id)};
		c.options.configuration.configuration[1] = char('0' + id);
		g.emplace(*x.p->lp, std::move(c), std::make_unique<fl::io>(dir), storage, {'s', 'h', 'a', 'r', 'd', char('0' + id)}, app, task::scheduler_ref::of(x.p->chore_s));
		auto o = start(x.p->loop_ref(), g->open());
		x.run();
		for (int i = 0; i < 400000 && !o->done; ++i) { w.step(); }
		if (!check(o->done && !o->error, "shard " + std::to_string(id) + " opens: " + error_of(o))) { return; }
		for (int i = 0; i < 400000 && !x.p->lp->driver().state(id)->leader; ++i) { w.step(); }
		written(w, x, *g, "P|a|shard" + std::to_string(id));
	}
	void close(world& w, node& x) {
		if (!g) { return; }
		auto s = start(x.p->loop_ref(), g->close());
		x.run();
		for (int i = 0; i < 400000 && !s->done; ++i) { w.step(); }
		g.reset();
	}
};

// --- the codec -------------------------------------------------------------------------------

void codec() {
	context = "codec";
	sg::bundle b;
	b.position = 41;
	b.term = 3;
	b.files["vol-0"] = {12, 0xabcdef01u};
	b.files["vol-1"] = {7, std::nullopt};
	b.state = "state bytes";
	const sg::refound_marker m{5, 2, 9, cs::Identity{'N', 'C'}, cs::Identity{'N', 'G', '9'}, 1, j::Identity{'R', 'F'}, sg::encode(b)};
	const auto bytes = sg::encode(m);
	check(sg::decode_marker(bytes) == m, "a marker decodes to what was encoded");
	check(sg::decode(sg::decode_marker(bytes).bundle) == b, "its bundle decodes to the close's");
	std::size_t refused = 0;
	for (std::size_t n = 0; n < bytes.size(); ++n) {
		try {
			(void)sg::decode_marker(std::string_view(bytes).substr(0, n));
		} catch (const sg::corrupt_refound_marker&) {
			++refused;
		}
	}
	check(refused == bytes.size(), "every truncation is refused: " + std::to_string(refused) + " of " + std::to_string(bytes.size()));
	refused = 0;
	for (std::size_t at = 0; at < bytes.size(); ++at) {
		auto flipped = bytes;
		flipped[at] = char(flipped[at] ^ 0x01);
		try {
			(void)sg::decode_marker(flipped);
		} catch (const sg::corrupt_refound_marker&) {
			++refused;
		} catch (const strata::unsupported&) {
			check(at >= 4 && at < 8, "only a version byte reads as unsupported, not byte " + std::to_string(at));
			++refused;
		}
	}
	check(refused == bytes.size(), "every flipped byte is refused: " + std::to_string(refused) + " of " + std::to_string(bytes.size()));
	auto later = bytes;
	later[4] = 2;
	try {
		(void)sg::decode_marker(later);
		check(false, "version 2 is refused");
	} catch (const strata::unsupported& e) {
		check(std::string(e.what()).find("version 2;") != std::string::npos, std::string("the refusal names version 2: ") + e.what());
	}
	try {
		(void)sg::decode_marker(bytes + "x");
		check(false, "bytes past the CRC32C are refused");
	} catch (const sg::corrupt_refound_marker&) {}

	fl::filesystem fs;
	fl::io io(fs);
	check(!sg::read_marker(io), "no marker reads as none");
	io.create_exclusive("rf.tmp")->write_at(0, std::string(100, 'x'));  // a cut's leftover
	sg::write_marker(io, m);
	check(sg::read_marker(io) == m, "the written marker reads back");
	check(!sg::refound_detail::open_if(io, "rf.tmp"), "rf.tmp is renamed into rf");
	sg::remove_marker(io);
	check(!sg::read_marker(io), "the removed marker reads as none");
	std::printf("refound: codec, %zu bytes: every truncation and flipped byte refused\n", bytes.size());
	++cases;
}

// The bundle's membership field (strata-leave-rows, docs/design/leave-rows.md D7): version 2's
// bytes fixed, absent and present round-trip, `encoded_size` exact, and every truncation, a flag
// past 1, version 1, an unknown membership version and a byte past the membership refused.
void bundle_codec() {
	context = "bundle codec";
	const auto le = [](std::uint64_t v, int n) {
		std::string out;
		for (int i = 0; i < n; ++i) { out.push_back(char((v >> (8 * i)) & 0xff)); }
		return out;
	};
	sg::bundle b;
	b.position = 41;
	b.term = 3;
	b.state = "s";
	cs::Membership m;
	m.members.push_back({1, 1, cs::MemberRole::Voter});
	m.next_incarnation = 2;
	b.membership = m;
	const auto mb = cs::encode_membership(m);
	std::string want("STGBND\0\x02", 8);
	want += le(41, 8) + le(3, 8) + le(0, 4) + le(1, 4) + "s" + le(1, 1) + le(mb.size(), 4) + mb;
	want += le(kronuz::crc32c::crc32c(want), 4);
	const auto bytes = sg::encode(b);
	check(bytes == want, "a bundle with a membership is version 2's bytes");
	check(sg::decode(bytes) == b && sg::encoded_size(b) == bytes.size(), "it round-trips at its encoded size");
	// rf = 2 + witness (D9), and its replacement window 2 + 2 while the witness leaves.
	sg::bundle witness = b;
	witness.membership->members.push_back({2, 2, cs::MemberRole::Voter});
	witness.membership->members.push_back({3, 3, cs::MemberRole::Witness});
	witness.membership->next_incarnation = 4;
	sg::bundle wide = witness;
	wide.files["vol-0"] = {12, 0xabcdef01u};
	wide.membership->members.push_back({4, 4, cs::MemberRole::Learner});
	wide.membership->members.push_back({5, 5, cs::MemberRole::Witness});
	wide.membership->next_incarnation = 6;
	wide.membership->leaving = 3;
	wide.membership->limits = cs::Limits{};
	for (const auto& x : {witness, wide, sg::bundle{}}) {
		try {
			const auto e = sg::encode(x);
			check(sg::decode(e) == x && sg::encoded_size(x) == e.size(), "a bundle (" + std::to_string(x.membership ? x.membership->members.size() : 0) + " members) round-trips at its encoded size");
		} catch (const std::exception& e) {
			check(false, "a bundle (" + std::to_string(x.membership ? x.membership->members.size() : 0) + " members) round-trips: " + e.what());
		}
	}
	// A witness beside one data voter is no membership consensus holds: encode refuses to write
	// it, and decode refuses its bytes.
	sg::bundle lone = b;
	lone.membership->members.push_back({2, 3, cs::MemberRole::Witness});
	lone.membership->next_incarnation = 3;
	try {
		(void)sg::encode(lone);
		check(false, "a witness beside one data voter is refused at encode");
	} catch (const std::invalid_argument&) {}
	{
		const auto lm = cs::encode_membership(*lone.membership);
		std::string x = std::string("STGBND\0\x02", 8) + le(41, 8) + le(3, 8) + le(0, 4) + le(1, 4) + "s" + le(1, 1) + le(lm.size(), 4) + lm;
		x += le(kronuz::crc32c::crc32c(x), 4);
		try {
			(void)sg::decode(x);
			check(false, "a witness beside one data voter is refused at decode");
		} catch (const sg::corrupt_bundle&) {}
	}
	std::size_t refused = 0;
	for (std::size_t n = 0; n < bytes.size(); ++n) {
		try {
			(void)sg::decode(std::string_view(bytes).substr(0, n));
		} catch (const sg::corrupt_bundle&) {
			++refused;
		}
	}
	check(refused == bytes.size(), "every truncation is refused: " + std::to_string(refused) + " of " + std::to_string(bytes.size()));
	const auto resealed = [&](std::string x) {
		x.resize(x.size() - 4);
		return x + le(kronuz::crc32c::crc32c(x), 4);
	};
	const auto flag_at = 8 + 16 + 4 + 4 + 1;
	const auto refuses = [&](std::string x, const std::string& what) {
		try {
			(void)sg::decode(resealed(std::move(x)));
			check(false, what + " is refused");
		} catch (const sg::corrupt_bundle&) {}
	};
	auto flag = bytes;
	flag[flag_at] = 2;
	refuses(flag, "a membership flag of 2");
	auto v1 = bytes;
	v1[7] = 1;
	try {
		(void)sg::decode(resealed(v1));
		check(false, "version 1 is refused");
	} catch (const strata::unsupported&) {}  // outside the window: unsupported, never corrupt (D1)
	auto other = bytes;
	other[flag_at + 1 + 4 + 4] ^= 0x01;  // a byte of the membership's version
	refuses(other, "a membership of an unknown version");
	refuses(std::string("STGBND\0\x02", 8) + le(41, 8) + le(3, 8) + le(0, 4) + le(1, 4) + "s" + le(1, 1) + le(mb.size() + 1, 4) + mb + "x" + le(0, 4),
		"a membership with a byte past its encoding");
	std::printf("refound: bundle codec, %zu bytes with one member\n", bytes.size());
	++cases;
}

// The marker's write under a plain-mode power cut at each of its mutations, over `seeds` crash
// seeds: the restart reads no marker or the whole one, never a torn one (its bytes are ordered
// ahead of its rename), and once the write returns, the whole one.
void marker_cut(std::uint64_t seeds) {
	context = "marker cut";
	sg::bundle b;
	b.position = 41;
	b.term = 3;
	b.state = std::string(3000, 's');  // past one sector
	const sg::refound_marker m{5, 2, 9, cs::Identity{'N', 'C'}, cs::Identity{'N', 'G', '9'}, 1, j::Identity{'R', 'F'}, sg::encode(b)};
	std::uint64_t cuts = 0, whole = 0, none = 0;
	for (std::uint64_t seed = 1; seed <= seeds; ++seed) {
		for (std::uint64_t k = 0;; ++k) {
			fl::filesystem fs;
			fs.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos);
			fl::io io(fs);
			fs.power_off_after(k);
			bool returned = false;
			try {
				sg::write_marker(io, m);
				returned = true;
			} catch (const std::system_error&) {}
			const bool cut = fs.powered_off();
			fs.crash(seed * 1000 + k);
			context = "marker cut at " + std::to_string(k) + ", seed " + std::to_string(seed);
			try {
				const auto r = sg::read_marker(io);
				if (r) {
					check(*r == m, "a marker read after the cut is the one written");
					++whole;
				} else {
					check(!returned, "a returned write leaves the marker");
					++none;
				}
			} catch (const sg::corrupt_refound_marker& e) {
				check(false, std::string("the cut leaves no torn marker: ") + e.what());
			}
			++cuts;
			if (!cut) { break; }
		}
	}
	context = "marker cut";
	check(whole > 0 && none > 0, "both ends are reached: " + std::to_string(whole) + " whole, " + std::to_string(none) + " none");
	std::printf("refound: marker cut, %llu seeds: %llu cuts, %llu whole, %llu none\n", ull(seeds), ull(cuts), ull(whole), ull(none));
	++cases;
}

// --- refound through the marker ----------------------------------------------------------------

void marked(std::uint64_t seed, bool equal_ids) {
	context = std::string("marked, ") + (equal_ids ? "equal ids" : "distinct ids") + ", seed " + std::to_string(seed);
	world w(1, seed);
	std::mt19937_64 gen(seed);
	if (!prepared(w, gen, 12)) { return; }
	auto& x = *w.nodes.at(1);
	if (!written(w, x, *x.p->g, "P|z|past the bundle")) { return; }
	const auto committed = x.p->lp->driver().state(gid)->committed;
	const auto incarnation = x.p->host->entry(gid)->incarnation;
	const cs::GroupId target_id = equal_ids ? gid : 9;
	const auto target = fresh(target_id);
	auto s = refound_at(w, x, *x.p->g, target);
	if (!check(s->done && !s->error, "the re-found completes: " + error_of(s))) { return; }
	auto& g = *x.p->g;
	const auto& b = g.recovered();
	check(*s->value == cs::LogBoundary{b.position, b.term}, "it answers the close checkpoint's (P_b, T_b)");
	check(b.position >= committed, "the bundle covers every committed write: P_b " + std::to_string(b.position) + ", committed " + std::to_string(committed));
	check(g.strata().applied().index == b.position && g.strata().applied_term() == b.term, "strata is at the bundle");
	const auto left = x.p->host->entry(gid);
	check(x.p->host->status(gid) == j::GroupStatus::none, "the old group is left: the host no longer holds it");
	fl::io io(x.dir_disk);
	const auto m = sg::read_marker(io);
	if (!check(m.has_value(), "the marker is written")) { return; }
	const sg::refound_marker expected{gid, incarnation, target_id, target.options.configuration.cluster, target.options.configuration.configuration, 1, target.identity, sg::encode(b)};
	check(*m == expected, "the marker names the old group, the target and the close's bundle");
	check(!sg::refound_detail::open_if(io, "rf.tmp"), "no rf.tmp is left");
	std::printf("refound: %s: base (%llu, term %llu), old incarnation %llu\n", context.c_str(), ull(b.position), ull(b.term), ull(incarnation));
	++cases;
}

// A `none` write placed as the close begins: the close either covers it, or leaves it durable past
// its checkpoint, the group released and the re-found refused with no marker; the reopen
// replays it.
void released(std::uint64_t seed) {
	std::uint64_t refusals = 0, marks = 0;
	for (int delay = 0; delay < 40; ++delay) {
		context = "released, seed " + std::to_string(seed) + ", delay " + std::to_string(delay);
		world w(1, seed + std::uint64_t(delay) * 101);
		std::mt19937_64 gen(seed);
		if (!prepared(w, gen, 4)) { return; }
		auto& x = *w.nodes.at(1);
		const std::string command = "P|q|raced " + std::to_string(delay);
		auto placed = start(x.p->loop_ref(), x.p->g->propose(command, sg::ack::none));
		x.run();
		for (int i = 0; i < delay; ++i) { w.step(); }
		auto s = refound_at(w, x, *x.p->g, fresh(9));
		if (!check(s->done, "the re-found ends")) { return; }
		for (int i = 0; i < 40000 && !placed->done; ++i) { w.step(); }
		fl::io io(x.dir_disk);
		const auto m = sg::read_marker(io);
		if (!s->error) {
			++marks;
			if (!check(m.has_value(), "a re-found that completes leaves the marker")) { return; }
			if (placed->done && !placed->error) {
				check(sg::decode(m->bundle).position >= placed->value->placement.index, "the marker's bundle covers the placed write");
			}
			continue;
		}
		++refusals;
		if (!check(refused_error(s->error), "the re-found is refused, not failed: " + what(s->error))) { return; }
		check(!m && !sg::refound_detail::open_if(io, "rf.tmp"), "the refused re-found writes no marker");
		check(x.p->host->status(gid) != j::GroupStatus::closed, "the group did not close into the table");
		check(placed->done && !placed->error, "the write was placed: " + error_of(placed));
		w.attach(x);
		if (!check(w.settle(), "the old group reopens")) { return; }
		bool replayed = false;
		for (const auto& [i, e] : x.log) { replayed = replayed || e.command == command; }
		check(replayed, "the reopen replays the write durable past the close's checkpoint");
	}
	context = "released, seed " + std::to_string(seed);
	check(refusals > 0 && marks > 0, "both ends are reached: " + std::to_string(refusals) + " refused, " + std::to_string(marks) + " marked");
	std::printf("refound: %s: %llu refused and replayed, %llu marked\n", context.c_str(), ull(refusals), ull(marks));
	++cases;
}

// --- C4: refusals change nothing ---------------------------------------------------------------

// The re-found of `g` at node x is refused naming `reason`; every disk is byte-equal, and g serves.
void refused(world& w, node& x, group_type& g, sg::refound_target target, const std::string& reason, std::vector<fl::filesystem*> disks) {
	disks.push_back(&x.dir_disk);
	disks.push_back(&x.host_disk);
	std::vector<std::map<std::string, std::string>> before;
	for (auto* d : disks) { before.push_back(bytes_of(*d)); }
	auto s = start(x.p->loop_ref(), sg::refound(g, std::move(target)));
	x.run();
	const bool at_once = s->done;
	for (int i = 0; i < 400000 && !s->done; ++i) { w.step(); }  // a re-found R let through runs on
	check(at_once, "the refusal comes before any IO");
	check(refused_error(s->error) && what(s->error).find(reason) != std::string::npos, "refused naming '" + reason + "': " + error_of(s));
	for (std::size_t i = 0; i < disks.size(); ++i) { check(bytes_of(*disks[i]) == before[i], "disk " + std::to_string(i) + " is byte-equal"); }
	if (s->error && !g.fenced() && !g.damaged()) { written(w, x, g, "P|r|after the refusal"); }  // a damaged one stays damaged
	++cases;
}

void two_voters(std::uint64_t seed) {
	context = "two voters, seed " + std::to_string(seed);
	world w(2, seed);
	std::mt19937_64 gen(seed);
	if (!prepared(w, gen, 6)) { return; }
	auto* l = w.leader();
	if (!check(l, "a leader")) { return; }
	refused(w, *l, *l->p->g, fresh(9), "not a lone voter of this node", {});
}

void learner(std::uint64_t seed) {
	context = "a learner, seed " + std::to_string(seed);
	world w(1, seed);
	std::mt19937_64 gen(seed);
	if (!prepared(w, gen, 6)) { return; }
	auto& j2 = w.add_joiner(2);
	if (!change(w, 1, [&](cs::Membership& m) {
		m.members.push_back({j2.id, j2.id, cs::MemberRole::Learner});
		m.next_incarnation = j2.id + 1;
	}, 1)) { return; }
	if (!check(w.settle(), "the learner joins")) { return; }
	auto& x = *w.nodes.at(1);
	refused(w, x, *x.p->g, fresh(9), "not a lone voter of this node", {});
}

void damaged(std::uint64_t seed) {
	context = "damaged, seed " + std::to_string(seed);
	world w(1, seed);
	std::mt19937_64 gen(seed);
	if (!prepared(w, gen, 12)) { return; }
	auto& x = *w.nodes.at(1);
	w.shut(x, false);
	if (!damage(x, kind::manifest, {})) { return; }
	w.boot(x);
	for (int i = 0; i < 40000 && !x.p->opening->done; ++i) { w.step(); }
	if (!check(x.open() && x.p->g->damaged(), "the lone voter opens damaged: " + error_of(x.p->opening))) { return; }
	refused(w, x, *x.p->g, fresh(9), "damaged", {});
}

void stage(std::uint64_t seed) {
	context = "a stage, seed " + std::to_string(seed);
	world w(1, seed);
	std::mt19937_64 gen(seed);
	if (!prepared(w, gen, 6)) { return; }
	auto& x = *w.nodes.at(1);
	{
		fl::io io(x.dir_disk);
		sg::install_pin p;
		p.base.position = x.p->g->recovered().position + 100;
		p.base.term = 1;
		p.generation = 1;
		const auto bytes = sg::encode(p);
		auto f = io.create_exclusive("ip");
		f->write_at(0, bytes);
		f->sync();
		io.sync_directory();
		if (!check(sg::staged(io).has_value(), "a complete stage is held")) { return; }
	}
	refused(w, x, *x.p->g, fresh(9), "holds a stage", {});
}

void other_marker(std::uint64_t seed) {
	context = "a marker naming another target, seed " + std::to_string(seed);
	world w(1, seed);
	std::mt19937_64 gen(seed);
	if (!prepared(w, gen, 6)) { return; }
	auto& x = *w.nodes.at(1);
	{
		fl::io io(x.dir_disk);
		sg::write_marker(io, sg::refound_marker{gid, 1, 11, cs::Identity{'O'}, cs::Identity{'O'}, 1, j::Identity{'O'}, sg::encode(x.p->g->recovered())});
	}
	refused(w, x, *x.p->g, fresh(9), "a marker names another target, group 11", {});
}

void identities(std::uint64_t seed) {
	for (const bool journal : {false, true}) {
		context = std::string(journal ? "the old journal identity" : "the old configuration identity") + ", seed " + std::to_string(seed);
		world w(1, seed);
		std::mt19937_64 gen(seed);
		if (!prepared(w, gen, 6)) { return; }
		auto& x = *w.nodes.at(1);
		auto t = fresh(9);
		if (journal) {
			t.identity = x.p->g->identity();
		} else {
			t.options.configuration.cluster = x.p->g->configuration().cluster;
			t.options.configuration.configuration = x.p->g->configuration().configuration;
		}
		refused(w, x, *x.p->g, std::move(t), journal ? "journal identity is the old group's" : "configuration identity is the old group's", {});
	}
}

void target_voters(std::uint64_t seed) {
	for (int how = 0; how < 3; ++how) {
		context = "a target not a lone voter (" + std::to_string(how) + "), seed " + std::to_string(seed);
		world w(1, seed);
		std::mt19937_64 gen(seed);
		if (!prepared(w, gen, 6)) { return; }
		auto& x = *w.nodes.at(1);
		auto t = fresh(9);
		if (how == 0) {
			t.options.configuration.voters = {1, 2};
		} else if (how == 1) {
			t.options.configuration.voters = {2};
		} else {
			t.options.founding = cs::Membership{{{1, 1, cs::MemberRole::Voter}, {2, 2, cs::MemberRole::Voter}}, 3};
		}
		refused(w, x, *x.p->g, std::move(t), "the target is not a lone voter of its local", {});
	}
}

void held(std::uint64_t seed) {
	context = "the target id held by another group, seed " + std::to_string(seed);
	world w(1, seed);
	std::mt19937_64 gen(seed);
	if (!prepared(w, gen, 6)) { return; }
	auto& x = *w.nodes.at(1);
	shard other(w, x, 7);
	if (other.g && !other.g->fenced()) { refused(w, x, *x.p->g, fresh(7), "id 7 is held by another group", {&other.dir}); }
	other.close(w, x);
}

// Two shards swapping ids (D4): each re-found's target is the other's id, and both are refused.
void swap(std::uint64_t seed) {
	context = "two shards swapping ids, seed " + std::to_string(seed);
	world w(1, seed);
	std::mt19937_64 gen(seed);
	if (!prepared(w, gen, 6)) { return; }
	auto& x = *w.nodes.at(1);
	shard other(w, x, 7);
	if (other.g && !other.g->fenced()) {
		refused(w, x, *x.p->g, fresh(7), "id 7 is held by another group", {&other.dir});
		refused(w, x, *other.g, fresh(gid), "id " + std::to_string(gid) + " is held by another group", {&other.dir});
	}
	other.close(w, x);
}

// --- the target's open, Xapiand's start, and C1 ---------------------------------------------------

const std::array<char, 16> group_uuid{'g', 'r', 'o', 'u', 'p', '1'};

group_type::config target_config(const sg::refound_target& t) { return {t.id, t.options, t.identity, std::nullopt}; }

// The marker each boot found, for the checks after it.
std::optional<sg::refound_marker> booted_marker;

// Xapiand's start over the shard's directory: with a marker, refound_finish and the target's
// open; without, the old group (world's own open) while the host holds its incarnation, else
// the target, whose carry ended.
void carry_on_boot(world& w, const sg::refound_target& target, std::uint64_t old_incarnation) {
	w.opens = [target, old_incarnation](node& x) {
		auto io = x.index_io();
		try {
			booted_marker = sg::read_marker(*io);
		} catch (const sg::corrupt_refound_marker& e) {  // a cut never leaves one: the bytes are ordered ahead of the rename
			check(false, std::string("the restart reads the marker whole: ") + e.what());
			booted_marker.reset();
			return false;
		}
		if (!sg::refound_pending(*io)) {
			const auto e = x.p->host->entry(gid);
			if (x.p->host->status(gid) != j::GroupStatus::none && e && e->incarnation == old_incarnation) { return false; }
		}
		auto& p = *x.p;
		p.g.emplace(*p.lp, target_config(target), x.index_io(), x.storage, group_uuid, x.app, task::scheduler_ref::of(p.chore_s));
		auto work = [](std::unique_ptr<group_io> dir, sg::loop& l, group_type& g) -> task::task<void> {
			co_await sg::refound_finish(*dir, l);
			co_await g.open();
		};
		p.opening = start(p.loop_ref(), work(std::move(io), *p.lp, *p.g));
		return true;
	};
}

// The group opens after a stop. A reopen that comes up damaged is a failure here unless the case
// expects damage: a cut leaves a consistent prefix, never damaged bytes (review F5).
bool opened(world& w, node& x, bool damage_expected = false) {
	for (int i = 0; i < 400000 && !x.p->opening->done; ++i) { w.step(); }
	if (!x.open()) { return false; }
	auto& g = *x.p->g;
	if (!damage_expected && g.damaged()) {  // false: the caller's check names the case
		return check(false, "the reopened replica is not damaged: " + g.damage_reason() + " (restored bundle at " + std::to_string(g.recovered().position) + ", strata's head " +
			std::to_string(g.durable_head().index) + ")");
	}
	return true;
}

// A plain cut may lose the entries past what both devices flushed (`floor`, the applied position
// then), and the reopen reuse their indexes: between the stop and the boot, the node's record of
// what it applied keeps the entries through `floor`, and the rest comes back as `before`.
using applied_log = std::map<std::uint64_t, blob::app::seen_entry>;
applied_log forget_past(node& x, cs::Index floor) {
	auto before = x.log;
	x.log.erase(x.log.upper_bound(floor), x.log.end());
	return before;
}

// The value check after a cut (review F5), right after the reopen: the entries through the restored
// bundle, which the reopen does not apply again, are `before`'s; the replica, settled, holds what
// both devices flushed and records equal to a replay of what it applied.
void replayed(world& w, node& x, cs::Index floor, const applied_log& before) {
	if (!x.open() || x.p->g->damaged()) { return; }
	auto& g = *x.p->g;
	for (auto it = before.upper_bound(floor); it != before.end() && it->first <= g.recovered().position; ++it) { x.log.insert_or_assign(it->first, it->second); }
	if (!check(w.settle(false), "the reopened group settles")) { return; }
	check(g.applied() >= floor, "what both devices flushed survives: applied " + std::to_string(g.applied()) + ", flushed at " + std::to_string(floor));
	check(of(g, x.app) == replay(x.log, g.applied()), "the reopened records equal a replay of the log through " + std::to_string(g.applied()));
}

// The re-found and the target's open, uncut: the node serves the target.
bool carried(world& w, node& x, const sg::refound_target& target) {
	auto s = refound_at(w, x, *x.p->g, target);
	if (!check(s->done && !s->error, "the re-found completes: " + error_of(s))) { return false; }
	x.p->g.reset();
	w.attach(x);
	return check(opened(w, x), "the target opens: " + error_of(x.p->opening)) && check(x.p->g->id() == target.id && x.p->g->identity() == target.identity, "the node serves the target");
}

// Serving new (design, Lifecycle): the target open with its identities, no marker, the old
// incarnation gone, the base the marker's, the hard term past T_b + 2^32, and the records a
// replay of what the node applied.
bool serving_new(node& x, const sg::refound_target& target, cs::GroupId old_id, std::uint64_t old_incarnation, const sg::bundle& base) {
	auto& g = *x.p->g;
	const auto before = failures;
	check(g.id() == target.id && g.identity() == target.identity, "the target serves");
	check(!sg::read_marker(*x.index_io()), "the marker is gone");
	const auto e = x.p->host->entry(old_id);
	check(x.p->host->status(old_id) == j::GroupStatus::none || (e && e->incarnation != old_incarnation), "the old incarnation is gone");
	check(g.recovered().position >= base.position, "the new group's checkpoint is at or past the base");
	const auto st = x.p->lp->driver().state(target.id);
	check(st && st->term > base.term + sg::refound_term_shift, "the hard term is past T_b + 2^32");
	check(of(g, x.app) == replay(x.log, g.applied()), "the records equal a replay of what the node applied");
	return failures == before;
}

// `split`: two devices, and only the cut one loses its cache; the other drive wrote its cache
// out, as a kill keeps it (each drive orders its own cache, never one against the other).
struct c1 {
	bool plain = false, one_disk = false, equal_ids = false, power = false;
	sg::ack level = sg::ack::quorum;
	bool split = false;
	std::string name() const {
		return std::string(plain ? "plain" : "full") + (one_disk ? " one" : " two") + (power ? " power" : " kill") + (equal_ids ? " equal" : " distinct") +
			(level == sg::ack::none ? " none" : " quorum") + (split ? " split" : "");
	}
};

// Mutations a run makes on each disk from the re-found's start to the marker's unlink.
struct span_of {
	std::uint64_t journal = 0, index = 0;
	bool retried = false;  // the first re-found refused, the write in flight past its checkpoint
};

// A restart that does not open: a failure naming the marker and the host's status of both ids.
void restart_refused(node& x, const sg::refound_target& target) {
	const auto e = x.p->host->entry(gid);
	const auto error = error_of(x.p->opening);
	const auto old_status = x.p->host->status(gid), target_status = x.p->host->status(target.id);
	const auto found = "the restart opens: " + error + " [marker " + (booted_marker ? "1" : "0") + ", old id status " + std::to_string(static_cast<int>(old_status)) +
		" incarnation " + (e ? std::to_string(e->incarnation) : std::string("none")) + ", target status " + std::to_string(static_cast<int>(target_status)) + "]";
	check(false, found);
}

// The ends of a power cut once the node serves the target: 1 the journal's drive loses every
// unsynced byte while the index's keeps all it wrote, 2 the reverse, 3 both by the seed's coin.
// On one disk, 1 is that disk losing them.
constexpr std::uint64_t after_run = ~std::uint64_t(0);
const char* const end_names[] = {"", "the journal's drive loses its cache", "the index's drive loses its cache", "both by the coin"};

// A power cut once the node serves the target, then the restart: it serves the target again.
void cut_serving(world& w, node& x, const sg::refound_target& target, std::uint64_t old_incarnation, const sg::bundle& base, int end) {
	constexpr fl::crash_policy lose{fl::epoch_pick::none, fl::name_pick::durable, fl::size_pick::durable, fl::sector_pick::old};
	constexpr fl::crash_policy keep{fl::epoch_pick::all, fl::name_pick::all, fl::size_pick::current, fl::sector_pick::fresh};
	booted_marker.reset();
	if (end == 3) {
		w.shut(x, true);
	} else if (x.one_disk) {
		w.shut(x, true, lose, lose);
	} else {
		w.shut(x, true, end == 1 ? lose : keep, end == 1 ? keep : lose);
	}
	w.boot(x);
	if (!opened(w, x)) { return restart_refused(x, target); }
	if (!check(x.p->g->identity() == target.identity, "a power cut once the target serves keeps the target")) { return; }
	serving_new(x, target, gid, old_incarnation, base);
}

// One C1 run: a lone voter with a write in flight, the re-found and the target's open, `disk`
// (1 the journal's, 2 the index's, 0 none) cut `k` mutations in, then the restart checked. At
// k = after_run the run goes uncut and the power is cut once the target serves, ended `disk`
// (cut_serving). A kill's restart that serves the target then takes a power cut too, the journal's
// drive losing its cache (end 1). Returns false once the cut is past the run's last mutation.
bool crash_run(const c1& c, std::uint64_t seed, int disk, std::uint64_t k, span_of* span = nullptr) {
	world w(1, seed, false, {}, c.one_disk);
	std::mt19937_64 gen(seed);
	auto& x = *w.nodes.at(1);
	if (c.plain) {
		x.host_disk.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos);
		x.dir_disk.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos);
	} else {
		x.name_full();
	}
	if (!prepared(w, gen, 4)) { return false; }
	// The history before the re-found settled on both devices: a plain-mode power cut that loses
	// it is the ordinary checkpoint's hazard, not the re-found's (journal Findings).
	fl::io(x.host_disk).flush_device();
	fl::io(x.dir_disk).flush_device();
	const auto target = fresh(c.equal_ids ? gid : 9);
	const auto old_identity = x.p->g->identity();
	const auto old_incarnation = x.p->host->entry(gid)->incarnation;
	carry_on_boot(w, target, old_incarnation);
	booted_marker.reset();
	auto inflight = start(x.p->loop_ref(), x.p->g->propose("P|w|in flight", c.level));
	x.run();
	const bool after = k == after_run;
	fl::filesystem* cut = after ? nullptr : disk == 1 ? &x.journal_disk() : disk == 2 ? &x.dir_disk : nullptr;
	const auto journal_at = x.journal_disk().mutations(), index_at = x.dir_disk.mutations();
	if (cut) { cut->power_off_after(k); }
	const auto off = [&] { return cut && cut->powered_off(); };
	std::optional<sg::bundle> base;
	bool retried = false;
	auto s = start(x.p->loop_ref(), sg::refound(*x.p->g, target));
	x.run();
	for (int i = 0; i < 400000 && !s->done && !off(); ++i) { w.step(); }
	if (s->done && refused_error(s->error)) {
		// The write in flight landed past the close's checkpoint, the group released (D2): the
		// host reopens the old group and re-founds again, inside the cut window.
		retried = true;
		x.p->g.reset();
		w.attach(x);
		for (int i = 0; i < 400000 && !x.p->opening->done && !off(); ++i) { w.step(); }
		if (!off()) { check(x.open(), "the old group reopens after the refusal: " + error_of(x.p->opening)); }
		if (x.open() && !off()) { w.settle(false); }  // it elects itself and replays the write
		if (x.open() && !off()) {
			s = start(x.p->loop_ref(), sg::refound(*x.p->g, target));
			x.run();
			for (int i = 0; i < 400000 && !s->done && !off(); ++i) { w.step(); }
		}
	}
	if (s->done && !s->error) {
		base = x.p->g->recovered();
		x.p->g.reset();
		w.attach(x);
		for (int i = 0; i < 400000 && !x.p->opening->done && !off(); ++i) { w.step(); }
	}
	if (!off()) {
		if (span) {
			span->journal = c.one_disk ? 0 : x.journal_disk().mutations() - journal_at;
			span->index = x.dir_disk.mutations() - index_at;
			span->retried = retried;
		}
		// Uncut, the run serves the target: the cuts then reach every write to the marker's unlink.
		if (!cut && check(s->done && !s->error, "the uncut re-found completes: " + error_of(s)) &&
			check(x.open() && serving_new(x, target, gid, old_incarnation, *base), "the uncut run serves the target") && after) {
			cut_serving(w, x, target, old_incarnation, *base, disk);
		}
		return after;
	}
	const bool acked = c.level == sg::ack::quorum && inflight->done && !inflight->error;
	if (c.split) {
		w.shut(x, false);
		(cut == &x.dir_disk ? x.journal_disk() : x.dir_disk).power_on();
		cut->crash(seed * 7 + k);
	} else {
		w.shut(x, c.power);
		if (!c.power) {
			x.host_disk.power_on();
			x.dir_disk.power_on();
		}
	}
	w.boot(x);
	if (!opened(w, x)) {
		restart_refused(x, target);
		return true;
	}
	// The acknowledged write is applied: the target's base holds it at the open, while the old
	// group opens at strata's head and applies its log's tail as it settles.
	const auto acked_kept = [&] {
		if (c.plain || !acked) { return; }
		bool kept = false;
		for (const auto& [i, e] : x.log) { kept = kept || (e.command == "P|w|in flight" && i <= x.p->g->applied()); }
		check(kept, "the acknowledged write survives");
	};
	if (x.p->g->identity() == old_identity) {  // Serving old: a second re-found completes
		check(!booted_marker, "the old group opens only without a marker");
		check(of(*x.p->g, x.app) == replay(x.log, x.p->g->applied()), "the old group's records equal a replay");
		if (!check(w.settle(false), "the old group settles")) { return true; }
		acked_kept();
		const auto again = x.p->host->entry(gid)->incarnation;
		carry_on_boot(w, target, again);
		if (!carried(w, x, target)) { return true; }
		const auto at = x.p->g->recovered();
		if (serving_new(x, target, gid, again, at) && !c.power) { cut_serving(w, x, target, again, at, 1); }
		return true;
	}
	if (!check(booted_marker.has_value() || base.has_value(), "the target opens from a marker")) { return true; }
	acked_kept();
	const auto at = booted_marker ? sg::decode(booted_marker->bundle) : *base;
	if (serving_new(x, target, gid, old_incarnation, at) && !c.power) { cut_serving(w, x, target, old_incarnation, at, 1); }
	return true;
}

// C1: every write of the re-found and the target's open, on each disk, cut; `only` filters the
// configurations by the words of their names, and `journal` or `index` the disk cut.
void crash(std::uint64_t seed, std::vector<std::string> only) {
	int disks = 3;  // bit 1 the journal's, bit 2 the index's
	bool cuts = true;  // `after`: only the cuts once the target serves
	if (const auto at = std::find(only.begin(), only.end(), "after"); at != only.end()) {
		cuts = false;
		only.erase(at);
	}
	for (const auto* word : {"journal", "index"}) {
		if (const auto at = std::find(only.begin(), only.end(), word); at != only.end()) {
			disks = std::string(word) == "journal" ? 1 : 2;
			only.erase(at);
		}
	}
	for (const bool plain : {false, true}) {
		for (const bool one_disk : {false, true}) {
			for (const bool power : {false, true}) {
				for (const bool equal_ids : {false, true}) {
					for (const auto level : {sg::ack::none, sg::ack::quorum}) {
						for (const bool split : {false, true}) {
							if (split && (one_disk || !power || !plain)) { continue; }
							const c1 c{plain, one_disk, equal_ids, power, level, split};
							const auto name = " " + c.name() + " ";
							bool wanted = true;
							for (const auto& word : only) { wanted = wanted && name.find(" " + word + " ") != std::string::npos; }
							if (!wanted) { continue; }
							context = "crash " + c.name() + ", seed " + std::to_string(seed) + ", uncut";
							span_of span;
							crash_run(c, seed, 0, 0, &span);
							if (!check(span.index > 0, "the uncut run writes the index (the marker)")) { continue; }
							std::uint64_t runs = 0, afters = 0;
							for (const int disk : {1, 2}) {
								if (!cuts || (disk == 1 && one_disk) || !(disks & disk)) { continue; }
								const auto end = disk == 1 ? span.journal : span.index;
								for (std::uint64_t k = 0; k <= end + 1; ++k) {
									context = "crash " + c.name() + ", seed " + std::to_string(seed) + ", " + (disk == 1 ? "journal" : "index") + " cut at " + std::to_string(k);
									if (!crash_run(c, seed, disk, k)) { break; }
									++runs;
								}
							}
							// The uncut run is the same in every kill, power and split row: its power rows
							// without split take the cuts once the target serves.
							for (const int end : {1, 2, 3}) {
								if (!power || split || (end == 2 && one_disk) || (end != 3 && !(disks & (one_disk ? 3 : end))) || (end == 3 && disks != 3)) { continue; }
								context = "crash " + c.name() + ", seed " + std::to_string(seed) + ", cut once the target serves, " + end_names[end];
								crash_run(c, seed, end, after_run);
								++afters;
							}
							std::printf("refound: crash %s, seed %llu: %llu journal and %llu index writes%s, %llu cuts, %llu once the target serves\n", c.name().c_str(), ull(seed), ull(span.journal),
								ull(span.index), span.retried ? " (the first re-found refused, then again)" : "", ull(runs), ull(afters));
							++cases;
						}
					}
				}
			}
		}
	}
}

// C3 at every event (lifetime's `points`, in the world): writes at alternating ack levels start
// at event 0 and the re-found at event `at`, for each event until the writes alone end. Each run
// ends serving the target with the records a replay through the bundle, every acknowledged write
// under it, and the same after a restart; a re-found refused (a write past the close's checkpoint,
// D2) reopens the old group and re-founds again. Returns the writes' event count when `at` is never.
constexpr std::uint64_t never = ~std::uint64_t(0);
const std::vector<std::string> point_writes = {"P|b|bb", "P|c|cccc", "D|c", "P|e|eeeeeeee", "P|f|ff"};

std::uint64_t point_run(bool equal_ids, std::uint64_t at, std::uint64_t seed, std::uint64_t& refused, std::uint64_t& marked) {
	world w(1, seed);
	std::mt19937_64 gen(seed);
	if (!prepared(w, gen, 4)) { return 0; }
	auto& x = *w.nodes.at(1);
	const auto target = fresh(equal_ids ? gid : 9);
	carry_on_boot(w, target, x.p->host->entry(gid)->incarnation);
	std::vector<std::shared_ptr<started<sg::answer>>> ws;
	for (std::size_t i = 0; i < point_writes.size(); ++i) { ws.push_back(start(x.p->loop_ref(), x.p->g->propose(point_writes[i], i % 2 ? sg::ack::none : sg::ack::quorum))); }
	x.run();
	const auto writes_done = [&] { return std::all_of(ws.begin(), ws.end(), [](const auto& s) { return s->done; }); };
	std::uint64_t events = 0;
	for (; events < 400000 && events != at && !(at == never && writes_done()); ++events) { w.step(); }
	if (at == never) { return events; }
	auto s = start(x.p->loop_ref(), sg::refound(*x.p->g, target));
	x.run();
	for (int i = 0; i < 400000 && !s->done; ++i) { w.step(); }
	if (s->done && refused_error(s->error)) {
		++refused;
		for (int i = 0; i < 400000 && !writes_done(); ++i) { w.step(); }
		x.p->g.reset();
		w.attach(x);
		if (!check(opened(w, x) && w.settle(false), "the old group reopens after the refusal")) { return events; }
		check(of(*x.p->g, x.app) == replay(x.log, x.p->g->applied()), "the reopened old group's records are a replay");
		carry_on_boot(w, target, x.p->host->entry(gid)->incarnation);
		s = refound_at(w, x, *x.p->g, target);
	} else {
		++marked;
	}
	if (!check(s->done && !s->error, "the re-found completes: " + error_of(s))) { return events; }
	const sg::bundle base = x.p->g->recovered();
	for (std::size_t i = 0; i < ws.size(); ++i) {
		if (i % 2 == 0 && ws[i]->done && !ws[i]->error && ws[i]->value) {
			check(ws[i]->value->placement.index <= base.position, "an acknowledged write is under the bundle: " + point_writes[i]);
		}
	}
	x.p->g.reset();
	w.attach(x);
	if (!check(opened(w, x), "the target opens: " + error_of(x.p->opening))) { return events; }
	check(x.p->g->id() == target.id && x.p->g->identity() == target.identity, "the target serves");
	check(of(*x.p->g, x.app) == replay(x.log, base.position), "the target's records are a replay through the bundle");
	w.shut(x, false);
	w.boot(x);
	if (!check(opened(w, x), "the target reopens: " + error_of(x.p->opening))) { return events; }
	check(x.p->g->id() == target.id && x.p->g->recovered().position == base.position, "the restart serves the target at the founded base");
	check(of(*x.p->g, x.app) == replay(x.log, x.p->g->applied()), "after a restart, the records are a replay");
	return events;
}

void points(std::uint64_t seed) {
	for (const bool equal_ids : {false, true}) {
		context = std::string("points, ") + (equal_ids ? "equal" : "distinct") + " ids, seed " + std::to_string(seed) + ", writes alone";
		std::uint64_t refused = 0, marked = 0;
		const auto total = point_run(equal_ids, never, seed, refused, marked);
		if (!check(total > 0, "the writes take events")) { return; }
		for (std::uint64_t at = 0; at <= total; ++at) {
			context = std::string("points, ") + (equal_ids ? "equal" : "distinct") + " ids, seed " + std::to_string(seed) + ", re-found at event " + std::to_string(at);
			point_run(equal_ids, at, seed, refused, marked);
		}
		context = std::string("points, ") + (equal_ids ? "equal" : "distinct") + " ids, seed " + std::to_string(seed);
		check(refused > 0 && marked > 0, "both ends are reached: " + std::to_string(refused) + " refused first, " + std::to_string(marked) + " marked at once");
		std::printf("refound: %s: started at each of %llu events: %llu marked at once, %llu refused then again\n", context.c_str(), ull(total + 1), ull(marked), ull(refused));
		++cases;
	}
}

// The journal's close alone under a plain-mode power cut (msg-684): a lone voter closes, no
// re-found, and the node loses power with the close's writes in the drives' caches. The restart
// must open the group (closed, or stored when the cut lost the close). `settled` flushes both
// devices after the close, as a re-found's marker flush would if it flushed every device.
// `wrote`: a write after the settled history, so the close checkpoints it (a new artifact).
// `checkpointed`: that write checkpointed before the close, so the close is clean over an
// ordinary checkpoint's commit. `deferred`: the close stages its record, no commit_closes.
void close_cut(std::uint64_t seed, bool one_disk, bool settled, bool wrote, bool checkpointed = false, bool deferred = false) {
	context = std::string("close cut, ") + (one_disk ? "one" : "two") + " disk" + (settled ? ", settled" : "") + (wrote ? ", a write" : "") +
		(checkpointed ? ", checkpointed" : "") + (deferred ? ", deferred" : "") + ", seed " + std::to_string(seed);
	world w(1, seed, false, {}, one_disk);
	std::mt19937_64 gen(seed);
	auto& x = *w.nodes.at(1);
	x.host_disk.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos);
	x.dir_disk.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos);
	if (!prepared(w, gen, 4)) { return; }
	fl::io(x.host_disk).flush_device();
	fl::io(x.dir_disk).flush_device();
	auto floor = x.p->g->applied();
	if (wrote && !written(w, x, *x.p->g, "P|w|before the close")) { return; }
	const auto flushes = [](fl::filesystem& d) { return d.operations(fl::op::flush_device); };
	if (checkpointed) {
		const auto host_at = flushes(x.host_disk), dir_at = flushes(x.dir_disk);
		auto c = start(x.p->loop_ref(), x.p->g->checkpoint());
		x.run();
		for (int i = 0; i < 400000 && !c->done; ++i) { w.step(); }
		if (!check(c->done && !c->error, "the checkpoint completes: " + error_of(c))) { return; }
		if (!one_disk) {  // its commit adds an artifact: one flush per device (group-close.md)
			const auto journal = flushes(x.host_disk) - host_at, index = flushes(x.dir_disk) - dir_at;
			check(journal == 1 && index == 1, "the checkpoint flushes each device once: journal " + std::to_string(journal) + ", index " + std::to_string(index));
		}
	}
	const auto host_before = flushes(x.host_disk), dir_before = flushes(x.dir_disk);
	auto s = start(x.p->loop_ref(), x.p->g->close(deferred ? cs::Close::deferred : cs::Close::now));
	x.run();
	for (int i = 0; i < 400000 && !s->done; ++i) { w.step(); }
	if (!check(s->done && !s->error, "the close completes: " + error_of(s))) { return; }
	const auto held = deferred ? j::GroupStatus::stored : j::GroupStatus::closed;
	if (!check(x.p->host->status(gid) == held, std::string("the host holds the group ") + (deferred ? "stored" : "closed"))) { return; }
	if (!one_disk) {  // the minimum (group-close.md): one flush per device for a close that checkpoints, else none
		const auto journal = flushes(x.host_disk) - host_before, index = flushes(x.dir_disk) - dir_before;
		const std::uint64_t want = wrote && !checkpointed ? 1 : 0;
		check(journal == want && index == want, "the close flushes each device " + std::to_string(want) + " times: journal " + std::to_string(journal) + ", index " + std::to_string(index));
		if (!settled && seed == 1) { std::printf("refound: %s: device flushes: journal %llu, index %llu\n", context.c_str(), ull(journal), ull(index)); }
	}
	if (settled) {
		fl::io(x.host_disk).flush_device();
		fl::io(x.dir_disk).flush_device();
		floor = x.p->g->applied();
	}
	w.shut(x, true);
	const auto before = forget_past(x, floor);
	w.boot(x);
	const auto status = x.p->host->status(gid);
	check(status == j::GroupStatus::closed || status == j::GroupStatus::stored, "the power cut leaves the group closed or stored, not lost: status " + std::to_string(static_cast<int>(status)));
	check(opened(w, x), "the group opens after the power cut: " + error_of(x.p->opening));
	replayed(w, x, floor, before);
	++cases;
}

// The two ends of a plain two-disk cut: the journal's drive loses its cache and the index's
// keeps it (the end that refuses "the journal is older than the index"), or the reverse.
constexpr fl::crash_policy cache_lost{fl::epoch_pick::none, fl::name_pick::durable, fl::size_pick::durable, fl::sector_pick::old};
constexpr fl::crash_policy cache_kept{fl::epoch_pick::all, fl::name_pick::all, fl::size_pick::current, fl::sector_pick::fresh};
// End 3: the index's drive (the one drive, on one disk) keeps every ordering point's epoch and every
// name and none of its unflushed bytes, a state faultfs allows (each fixed pick is one).
constexpr fl::crash_policy names_kept{fl::epoch_pick::all, fl::name_pick::all, fl::size_pick::durable, fl::sector_pick::old};
const char* const cut_ends[] = {"journal drive loses its cache", "index drive loses its cache", "both by the coin", "index drive keeps its names, loses its unflushed bytes"};
std::string disks(bool one_disk) { return one_disk ? "one disk" : "two disks"; }
// The power cut at `end`; `between` runs after the stop, before the boot.
void cut_at(world& w, node& x, int end, const std::function<void()>& between = {}) {
	if (end == 0) {
		w.shut(x, true, cache_lost, cache_kept);
	} else if (end == 1) {
		w.shut(x, true, cache_kept, cache_lost);
	} else if (end == 3) {
		w.shut(x, true, cache_kept, names_kept);
	} else {
		w.shut(x, true);
	}
	if (between) { between(); }
	w.boot(x);
}
// The cut at `end` for a case that checks values after it: the node's record forgets past `floor`.
applied_log cut_past(world& w, node& x, int end, cs::Index floor) {
	applied_log before;
	cut_at(w, x, end, [&] { before = forget_past(x, floor); });
	return before;
}
void plain(node& x) {
	x.host_disk.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos);
	x.dir_disk.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos);
}
void flush_both(node& x) {
	fl::io(x.host_disk).flush_device();
	fl::io(x.dir_disk).flush_device();
}

// D196 on a running group (review F2's probe): a write, an ordinary checkpoint with a second write
// placed `k` steps after it starts, a write past the checkpoint, then a power cut with no close,
// plain, one disk and two, each end. The group opens: each plain turn is ordered (D198) and the
// turn log orders a reclaim's rename, so no cut end loses it.
void running_cut(std::uint64_t seed, bool one_disk, int k, int end) {
	context = "running cut, " + disks(one_disk) + ", k " + std::to_string(k) + ", " + cut_ends[end] + ", seed " + std::to_string(seed);
	world w(1, seed, false, {}, one_disk);
	std::mt19937_64 gen(seed);
	auto& x = *w.nodes.at(1);
	plain(x);
	if (!prepared(w, gen, 4)) { return; }
	flush_both(x);
	const auto floor = x.p->g->applied();
	if (!written(w, x, *x.p->g, "P|w|one")) { return; }
	auto c = start(x.p->loop_ref(), x.p->g->checkpoint());
	x.run();
	for (int i = 0; i < k && !c->done; ++i) { w.step(); }
	auto p = start(x.p->loop_ref(), x.p->g->propose("P|w|racing"));
	x.run();
	for (int i = 0; i < 400000 && !(c->done && p->done); ++i) { w.step(); }
	if (!check(c->done && !c->error, "the checkpoint completes: " + error_of(c))) { return; }
	if (!check(p->done && !p->error, "the racing write completes: " + error_of(p))) { return; }
	if (!written(w, x, *x.p->g, "P|w|after")) { return; }
	const auto before = cut_past(w, x, end, floor);
	++cases;
	if (!check(opened(w, x), "the group opens after a running power cut: " + error_of(x.p->opening))) { return; }
	replayed(w, x, floor, before);
}

// A7 (D197, D199): a lone voter and a learner (node 2) that installed the voter's pinned bundle,
// plain, one disk and two; then a release that would move strata's head past the journal's last
// device flush, and a power cut (each end) follows. `how`:
// - superseded: a checkpoint supersedes the pin while a write it does not cover is committed with
//   the voter's chore held, so the write applies before the pin's release;
// - stale: a kill with writes past the pin's checkpoint; the reopen's release of the earlier
//   process's pin runs after replay applied them;
// - install: the learner's activation commits strata at the image's boundary, from a stage the
//   answer `validated` found settled (install-unflushed).
// By value: a release never moves strata's head and issues no device call (D199); one that would
// waits, and the next checkpoint releases the pin at its own head, one journal flush on two disks
// and none on one. Then the cut: the node opens and replays.
bool checkpointed(world& w, node& x, const char* which);
std::uint64_t release_waited = 0;
void release_cut(std::uint64_t seed, bool one_disk, const std::string& how, int end) {
	context = "release cut, " + disks(one_disk) + ", " + how + ", " + cut_ends[end] + ", seed " + std::to_string(seed);
	world w(1, seed, false, {}, one_disk);
	std::mt19937_64 gen(seed);
	auto& x = *w.nodes.at(1);
	plain(x);
	if (!prepared(w, gen, 6)) { return; }
	auto& j = w.add_joiner(2);
	plain(j);
	if (!change(w, 1, [&](cs::Membership& m) {
		m.members.push_back({j.id, j.id, cs::MemberRole::Learner});
		m.next_incarnation = j.id + 1;
	}, 1)) { return; }
	if (!check(w.settle(), "the learner joins") || !check(j.p->g->installs() >= 1, "the learner installs")) { return; }
	if (how == "install") {
		cut_at(w, j, end);
		check(opened(w, j), "the learner opens after a power cut: " + error_of(j.p->opening));
		++cases;
		return;
	}
	auto& g = *x.p->g;
	if (!check(!g.strata().manifest().pins.empty(), "the voter holds the installed bundle's pin")) { return; }
	flush_both(x);
	const auto floor = g.applied();
	const auto pins = g.strata().manifest().pins.size();
	const auto flushes = [&] { return x.journal_disk().operations(fl::op::flush_device); };
	cs::Index checkpoint_at = 0;
	std::uint64_t release_flushes = 0;
	if (how == "superseded") {
		if (!written(w, x, g, "P|w|for the checkpoint")) { return; }
		// The checkpoint's chore item (capture, syncs, commit), then the chore held.
		const auto generation = g.strata().manifest().generation;
		auto c = start(x.p->loop_ref(), g.checkpoint());
		x.run();
		for (int r = 0; r < 4000 && g.strata().manifest().generation == generation; ++r) {
			std::size_t n = 0;
			x.p->chore_s.run_until([&] { return n++ == 1; });
			x.run();
			while (x.p->held.held()) {
				x.p->held.complete(x.p->held.tickets().front());
				x.run();
			}
		}
		checkpoint_at = g.strata().manifest().applied_index;
		if (!check(checkpoint_at == g.strata().applied().index, "the checkpoint committed strata at its applied position")) { return; }
		// A write committed while the chore is held: its apply queues ahead of the release.
		auto p = start(x.p->loop_ref(), g.propose("P|w|past the checkpoint", sg::ack::none));
		const auto committed = [&] {
			auto s = x.p->lp->driver().state(gid);
			return s && s->committed > checkpoint_at;
		};
		for (int r = 0; r < 4000 && !(p->done && committed()); ++r) {
			w.advance(1);
			while (!w.net.empty()) {
				auto e = std::move(w.net.front());
				w.net.pop_front();
				w.deliver(std::move(e));
			}
			for (auto& [id, y] : w.nodes) {
				while (y->p->held.held()) {
					y->p->held.complete(y->p->held.tickets().front());
					y->run();
				}
				if (y.get() != &x) { y->p->chore_s.run(); }
				y->run();
			}
		}
		if (!check(p->done && !p->error && committed(), "the write commits with the chore held: " + error_of(p))) { return; }
		const auto before = flushes();
		for (int i = 0; i < 400000 && !c->done; ++i) { w.step(); }
		if (!check(c->done && !c->error, "the checkpoint publishes: " + error_of(c))) { return; }
		for (int i = 0; i < 2000; ++i) { w.step(); }  // the release's notice
		release_flushes = flushes() - before;
	} else {
		for (int i = 0; i < 2; ++i) {
			if (!written(w, x, g, "P|w|past the pin " + std::to_string(i))) { return; }
		}
		checkpoint_at = g.strata().manifest().applied_index;
		w.shut(x, false);
		const auto before = flushes();
		w.boot(x);
		if (!check(opened(w, x), "the voter reopens after a kill: " + error_of(x.p->opening))) { return; }
		for (int i = 0; i < 2000; ++i) { w.step(); }  // replay, then the stale pin's release
		release_flushes = flushes() - before;
	}
	auto& h = *x.p->g;
	const auto& m = h.strata().manifest();
	check(m.applied_index == checkpoint_at, "no release moves strata's head: " + std::to_string(m.applied_index) + ", the checkpoint's " + std::to_string(checkpoint_at));
	if (how == "superseded") { check(release_flushes == 0, "the publication and the release flush nothing: journal flushes " + std::to_string(release_flushes)); }
	const bool waited = m.pins.size() == pins;
	if (waited) {
		++release_waited;
		if (!check(h.applied() > checkpoint_at, "a release waits only with strata applied past its head")) { return; }
		// The next checkpoint moves the head and releases the pin there.
		const auto f0 = flushes();
		const auto host_at = x.host_disk.operations(fl::op::flush_device), dir_at = x.dir_disk.operations(fl::op::flush_device);
		if (!checkpointed(w, x, "the next")) { return; }
		const auto& after = h.strata().manifest();
		check(after.pins.size() < pins, "the next checkpoint releases the pin: " + std::to_string(after.pins.size()) + " of " + std::to_string(pins) + " left");
		check(after.applied_index == h.strata().applied().index && after.applied_index > checkpoint_at, "the pin goes at the checkpoint's head " + std::to_string(after.applied_index));
		const auto journal = flushes() - f0;
		const auto host = x.host_disk.operations(fl::op::flush_device) - host_at, dir = x.dir_disk.operations(fl::op::flush_device) - dir_at;
		if (one_disk) {
			check(journal == 0, "one disk: the checkpoint that releases flushes nothing: " + std::to_string(journal));
		} else {
			check(host == 1 && dir == 1, "two disks: the checkpoint that releases flushes each device once: journal " + std::to_string(host) + ", index " + std::to_string(dir));
		}
	} else {
		check(m.pins.size() < pins, "the pin is released: " + std::to_string(m.pins.size()) + " of " + std::to_string(pins) + " left");
	}
	if (seed == 1) {
		std::printf("refound: %s: %s; head %llu, the checkpoint at %llu; the release's journal flushes %llu\n", context.c_str(), waited ? "the release waited for the next checkpoint" : "released at the head",
			ull(h.strata().manifest().applied_index), ull(checkpoint_at), ull(release_flushes));
	}
	// The learner leaves before the cut: it applied the voter's writes past `floor`, which a plain
	// cut may take from a lone voter; the cut checks the voter's own reopen.
	w.retire(j.id);
	const auto before = cut_past(w, x, end, floor);
	check(opened(w, x), "the voter opens after a power cut: " + error_of(x.p->opening));
	replayed(w, x, floor, before);
	++cases;
}

// --- the rule table (group-close.md, "The rule table", D199) --------------------------------

// A3: the device calls each commit site issues, by value, for two disks and one, plain and full.
// A site's window counts every flush and ordering point through the journal host's IO and the
// group's directory; the journal and strata core issue their own too, the same in every layout
// (calls, not their effect). The group's share: flushes past the full two-disk run's (the group
// flushes nothing in full mode), ordering points past the plain two-disk run's (it orders nothing
// there). Each site's expected share: `n` journal and index settles, a flush each on two plain
// disks, a barrier each on one plain disk, nothing in full mode.
struct site_calls {
	device_calls journal, index;
};
struct layout_run {
	bool one_disk, full;
	const char* name;
};
constexpr layout_run layouts[] = {{false, false, "plain, two devices"}, {true, false, "plain, one device"}, {false, true, "full, two devices"}, {true, true, "full, one device"}};
const char* const sites[] = {"a checkpoint over a write", "a flight's pin", "a superseded pin's release", "the next checkpoint, releasing it", "a checkpointing close", "a learner's stage and activation"};
constexpr std::size_t site_count = std::size(sites);

std::optional<std::array<site_calls, site_count>> rule_run(const layout_run& l) {
	context = std::string("rule table, ") + l.name;
	world w(1, 1, false, {}, l.one_disk);
	std::mt19937_64 gen(1);
	auto& x = *w.nodes.at(1);
	if (l.full) {
		x.name_full();
	} else {
		plain(x);
	}
	if (!prepared(w, gen, 4)) { return std::nullopt; }
	flush_both(x);
	auto& g = *x.p->g;
	std::array<site_calls, site_count> out{};
	std::size_t at = 0;
	site_calls mark{};
	const auto open_site = [&] { mark = {x.journal_calls, x.index_calls}; };
	const auto close_site = [&](node& y) {
		out[at++] = {{y.journal_calls.flushes - mark.journal.flushes, y.journal_calls.orders - mark.journal.orders}, {y.index_calls.flushes - mark.index.flushes, y.index_calls.orders - mark.index.orders}};
	};
	if (!written(w, x, g, "P|r|one")) { return std::nullopt; }
	open_site();
	if (!checkpointed(w, x, "the first")) { return std::nullopt; }
	close_site(x);
	const auto& b = g.recovered();
	const cs::SnapshotKey key{b.term, 1, cs::LogBoundary{b.position, b.term}};
	open_site();
	g.install_needed(9, key);
	for (int i = 0; i < 2000; ++i) { w.step(); }
	close_site(x);
	if (!check(g.strata().manifest().pins.size() == 1, "the flight pins the bundle")) { return std::nullopt; }
	const auto flight_pin = g.strata().manifest().pins.front();
	const auto holds = [&](std::uint64_t generation) {
		const auto& pins = g.strata().manifest().pins;
		return std::find(pins.begin(), pins.end(), generation) != pins.end();
	};
	if (!written(w, x, g, "P|r|two") || !checkpointed(w, x, "the superseding") || !written(w, x, g, "P|r|three")) { return std::nullopt; }
	const auto head = g.strata().manifest().applied_index;
	open_site();
	g.install_released(9, key, cs::SnapshotReleaseReason::Installed);
	for (int i = 0; i < 2000; ++i) { w.step(); }
	close_site(x);
	check(g.strata().manifest().applied_index == head && holds(flight_pin), "the release waits: strata's head kept, the pin held");
	open_site();
	if (!checkpointed(w, x, "the next")) { return std::nullopt; }
	close_site(x);
	check(!holds(flight_pin) && g.strata().manifest().applied_index > head, "the next checkpoint releases the superseded pin at its head");
	if (!written(w, x, g, "P|r|four")) { return std::nullopt; }
	open_site();
	auto c = start(x.p->loop_ref(), g.close());
	x.run();
	for (int i = 0; i < 400000 && !c->done; ++i) { w.step(); }
	if (!check(c->done && !c->error, "the close completes: " + error_of(c))) { return std::nullopt; }
	close_site(x);
	// A learner's install, on its own node: its window opens at its boot.
	x.p->g.reset();
	w.attach(x);
	if (!check(opened(w, x), "the voter reopens: " + error_of(x.p->opening))) { return std::nullopt; }
	auto& j = w.add_joiner(2);
	if (l.full) {
		j.name_full();
	} else {
		plain(j);
	}
	mark = {};
	if (!change(w, 1, [&](cs::Membership& m) {
		m.members.push_back({j.id, j.id, cs::MemberRole::Learner});
		m.next_incarnation = j.id + 1;
	}, 1)) { return std::nullopt; }
	if (!check(w.settle(), "the learner joins") || !check(j.p->g->installs() == 1, "the learner installs once")) { return std::nullopt; }
	close_site(j);
	return out;
}

void rule_table() {
	std::array<std::array<site_calls, site_count>, std::size(layouts)> runs{};
	for (std::size_t r = 0; r < std::size(layouts); ++r) {
		auto run = rule_run(layouts[r]);
		if (!run) { return; }
		runs[r] = *run;
	}
	// The group's settles per site: journal, index.
	constexpr std::pair<std::uint64_t, std::uint64_t> settles[site_count] = {{1, 1}, {0, 0}, {0, 0}, {1, 1}, {1, 1}, {1, 1}};
	context = "rule table";
	for (std::size_t i = 0; i < site_count; ++i) {
		const auto& two_plain = runs[0][i];
		const auto& two_full = runs[2][i];
		for (std::size_t r = 0; r < std::size(layouts); ++r) {
			const auto& l = layouts[r];
			const auto& v = runs[r][i];
			const auto share = [&](const device_calls& mine, const device_calls& flush_base, const device_calls& order_base) {
				return std::pair<std::int64_t, std::int64_t>{std::int64_t(mine.flushes) - std::int64_t(flush_base.flushes), std::int64_t(mine.orders) - std::int64_t(order_base.orders)};
			};
			const auto journal = share(v.journal, two_full.journal, two_plain.journal), index = share(v.index, two_full.index, two_plain.index);
			const auto want = [&](std::uint64_t n) {
				const auto k = std::int64_t(n);
				return l.full ? std::pair<std::int64_t, std::int64_t>{0, 0} : l.one_disk ? std::pair<std::int64_t, std::int64_t>{0, k} : std::pair<std::int64_t, std::int64_t>{k, 0};
			};
			std::printf("refound: rule table: %s, %s: journal %lld flushes, %lld barriers; index %lld flushes, %lld barriers\n", sites[i], l.name, (long long)journal.first, (long long)journal.second,
				(long long)index.first, (long long)index.second);
			check(journal == want(settles[i].first), std::string(sites[i]) + ", " + l.name + ": the journal's cell");
			check(index == want(settles[i].second), std::string(sites[i]) + ", " + l.name + ": the index's cell");
		}
	}
	++cases;
}

// --- removals and renames (group-close.md, "Every removal and rename") ------------------------

bool checkpointed(world& w, node& x, const char* which) {
	auto c = start(x.p->loop_ref(), x.p->g->checkpoint());
	x.run();
	for (int i = 0; i < 400000 && !c->done; ++i) { w.step(); }
	return check(c->done && !c->error, std::string(which) + " checkpoint completes: " + error_of(c));
}

// Rows 1-2 (F1): an upload's staging file `up-900`, named by the first checkpoint, retired by the
// upload's final; the second checkpoint's publication keeps it (no journal flush covers a bundle
// past its retire yet), the third's unlinks it (its commit's flush covered the second). A power
// cut after the second (`after` 2) or the third (3), each end: the reopen is sound and replays.
void retire_cut(std::uint64_t seed, bool one_disk, int after, int end) {
	context = "retire cut, " + disks(one_disk) + ", after checkpoint " + std::to_string(after) + ", " + cut_ends[end] + ", seed " + std::to_string(seed);
	world w(1, seed, false, {}, one_disk);
	std::mt19937_64 gen(seed);
	auto& x = *w.nodes.at(1);
	plain(x);
	if (!prepared(w, gen, 4)) { return; }
	if (!written(w, x, *x.p->g, "U|900|0|the staged bytes of upload nine hundred") || !checkpointed(w, x, "the first")) { return; }
	if (!check(x.p->g->recovered().files.count("up-900") == 1, "the first checkpoint names up-900")) { return; }
	flush_both(x);
	const auto floor = x.p->g->applied();
	if (!written(w, x, *x.p->g, "F|900|a") || !checkpointed(w, x, "the second")) { return; }
	for (int i = 0; i < 2000; ++i) { w.step(); }
	check(x.p->g->files().retired_count() == 1, "the second checkpoint's publication keeps up-900: retired " + std::to_string(x.p->g->files().retired_count()));
	if (after == 3) {
		if (!written(w, x, *x.p->g, "P|w|for the third") || !checkpointed(w, x, "the third")) { return; }
		for (int i = 0; i < 2000; ++i) { w.step(); }
		check(x.p->g->files().retired_count() == 0, "the third checkpoint's publication unlinks up-900");
	}
	const auto before = cut_past(w, x, end, floor);
	++cases;
	if (!check(opened(w, x), "the group opens after the cut: " + error_of(x.p->opening))) { return; }
	replayed(w, x, floor, before);
}

// The history of `kill-cut` and `mid-cut`: a key alone in its segment and `up-900`, checkpointed
// and flushed; the upload's final retires `up-900` and the second checkpoint commits it; the key
// deleted. The checkpoint under test then drops the key's segment (strata's commit and its reclaim,
// rows 15-16) and unlinks `up-900` (row 1). Returns the applied position both devices flushed.
std::optional<cs::Index> retiring(world& w, node& x, std::mt19937_64& gen) {
	plain(x);
	if (!prepared(w, gen, 4)) { return std::nullopt; }
	if (!written(w, x, *x.p->g, "P|cut-key|the first version") || !written(w, x, *x.p->g, "U|900|0|the staged bytes of upload nine hundred")) { return std::nullopt; }
	if (!checkpointed(w, x, "the first")) { return std::nullopt; }
	flush_both(x);
	const auto floor = x.p->g->applied();
	if (!written(w, x, *x.p->g, "F|900|a") || !checkpointed(w, x, "the second")) { return std::nullopt; }
	if (!written(w, x, *x.p->g, "D|cut-key")) { return std::nullopt; }
	return floor;
}
// The checkpoint under test, the index's drive cut `n` mutations in (~0: uncut). Its mutations.
// `roll`: its commit rolls strata's log over, so the head that drops the key's segment is a rename.
std::uint64_t retiring_checkpoint(world& w, node& x, std::uint64_t n, bool roll = false) {
	if (roll) { strata::index_test_access::owe_rollover(x.p->g->strata()); }
	const auto before = x.dir_disk.mutations();
	if (n != ~std::uint64_t(0)) { x.dir_disk.power_off_after(n); }
	auto c = start(x.p->loop_ref(), x.p->g->checkpoint());
	x.run();
	for (int i = 0; i < 100000 && !c->done; ++i) { w.step(); }
	for (int i = 0; i < 2000; ++i) { w.step(); }
	if (n == ~std::uint64_t(0)) {
		check(c->done && !c->error, "the checkpoint under test completes: " + error_of(c));
		check(x.p->g->files().retired_count() == 0 && !x.p->g->files().live("up-900"), "the checkpoint under test unlinks up-900");
	}
	return x.dir_disk.mutations() - before;
}

// Rows 1 and 15-16 (F1, F4): a power cut at each index mutation `n` of the retiring checkpoint and
// after its end, each end. The reopen is sound and replays. `roll` (`roll-cut`): the checkpoint's
// commit rolls strata's log over, whose rename only the reclaim's ordering point orders ahead of
// the dropped segment's removal (the edit's sync_data orders itself).
void mid_cut(std::uint64_t seed, bool one_disk, std::uint64_t n, int end, bool roll = false) {
	context = std::string(roll ? "roll cut, " : "mid cut, ") + disks(one_disk) + ", at index mutation " + std::to_string(n) + ", " + cut_ends[end] + ", seed " + std::to_string(seed);
	world w(1, seed, false, {}, one_disk);
	std::mt19937_64 gen(seed);
	auto& x = *w.nodes.at(1);
	const auto floor = retiring(w, x, gen);
	if (!floor) { return; }
	retiring_checkpoint(w, x, n, roll);
	const auto before = cut_past(w, x, end, *floor);
	++cases;
	if (!check(opened(w, x), "the group opens after the cut: " + error_of(x.p->opening))) { return; }
	replayed(w, x, *floor, before);
}

// Rows 3-4 and 19 (F2, F4): a kill before the retiring checkpoint (`n` none: the second's bundle,
// which omits `up-900`, in the journal drive's cache only) or at each of its index mutations `n`,
// a reopen whose recovery acts on what the caches hold (the set's removals, then strata's retention
// through reclaim(), the open's head inherited), then a power cut at each end. Both reopens are
// sound and the last replays.
void kill_cut(std::uint64_t seed, bool one_disk, std::optional<std::uint64_t> n, int end) {
	context = "kill cut, " + disks(one_disk) + ", kill " + (n ? "at index mutation " + std::to_string(*n) : std::string("before the retiring checkpoint")) + ", " + cut_ends[end] +
		", seed " + std::to_string(seed);
	world w(1, seed, false, {}, one_disk);
	std::mt19937_64 gen(seed);
	auto& x = *w.nodes.at(1);
	const auto floor = retiring(w, x, gen);
	if (!floor) { return; }
	if (n) { retiring_checkpoint(w, x, *n); }
	w.shut(x, false);
	x.dir_disk.power_on();
	w.boot(x);
	if (!check(opened(w, x), "the group opens after the kill: " + error_of(x.p->opening))) { return; }
	for (int i = 0; i < 2000; ++i) { w.step(); }  // the reopen's releases
	x.p->g->strata().reclaim(~std::uint64_t(0));  // the open's retention, before any commit (row 19)
	const auto before = cut_past(w, x, end, *floor);
	++cases;
	if (!check(opened(w, x), "the group opens after the cut: " + error_of(x.p->opening))) { return; }
	replayed(w, x, *floor, before);
}
// The retiring checkpoint's index mutations, uncut.
std::uint64_t retiring_mutations(std::uint64_t seed, bool one_disk, bool roll = false) {
	context = "retiring checkpoint, " + disks(one_disk) + ", uncut, seed " + std::to_string(seed);
	world w(1, seed, false, {}, one_disk);
	std::mt19937_64 gen(seed);
	auto& x = *w.nodes.at(1);
	if (!retiring(w, x, gen)) { return 0; }
	return retiring_checkpoint(w, x, ~std::uint64_t(0), roll);
}

// Rows 5-6 (F3): a damaged index at open (every manifest log's header flipped): `open_index` marks
// the replica damaged and sets strata's names aside. A power cut, each end, then a reopen: it opens,
// still damaged, never refused.
void quarantine_cut(std::uint64_t seed, bool one_disk, int end) {
	context = "quarantine cut, " + disks(one_disk) + ", " + cut_ends[end] + ", seed " + std::to_string(seed);
	world w(1, seed, false, {}, one_disk);
	std::mt19937_64 gen(seed);
	auto& x = *w.nodes.at(1);
	plain(x);
	if (!prepared(w, gen, 4)) { return; }
	flush_both(x);
	w.shut(x, false);
	flush_both(x);
	if (!damage(x, kind::manifest, std::string())) { return; }
	flush_both(x);  // the damage durable: only the open's own writes are in the caches
	w.boot(x);
	if (!check(opened(w, x, true) && x.p->g->damaged(), "the damaged replica opens damaged: " + error_of(x.p->opening))) { return; }
	const auto reason = x.p->g->damage_reason();  // the marker's text
	cut_at(w, x, end);
	++cases;
	if (!check(opened(w, x, true), "the damaged replica reopens after a power cut: " + error_of(x.p->opening))) { return; }
	check(x.p->g->damaged() && x.p->g->damage_reason() == reason,
		"the reopened replica is still damaged, with the marker's reason: " + std::to_string(x.p->g->damage_reason().size()) + " bytes, '" + x.p->g->damage_reason() + "'");
}

// Rows 5-6 on the restart (review v5 C1): the first damaged `open_index` of a stopped node (every
// manifest log's header flipped) killed `n` index mutations in (~0: uncut), only the index's
// directory touched; the reopen's `mark_damaged` finds the marker. Returns the open's mutations.
std::uint64_t damaged_open(node& x, std::uint64_t n) {
	const auto before = x.dir_disk.mutations();
	if (n != ~std::uint64_t(0)) { x.dir_disk.power_off_after(n); }
	{
		auto io = x.index_io();
		strata::byte_budget storage{std::uint64_t(1) << 30};
		group_type::index_type::options o;
		o.keyed = true;
		o.storage = &storage;
		try {
			auto ix = group_type::open_index(*io, o, group_uuid);
			(void)ix;
		} catch (...) {}
	}
	const auto made = x.dir_disk.mutations() - before;
	x.dir_disk.power_on();  // the process dies as at kill(): every byte stays
	return made;
}
// The stopped node's index directory holds the damage marker and no set-aside name: a kill between
// the marker's rename and the quarantine's first rename.
bool marker_alone(node& x) {
	auto io = x.index_io();
	bool marker = false, aside = false;
	for (auto c = io->scan_directory(); auto n = c->next();) {
		if (*n == sg::repair_detail::marker) { marker = true; }
		if (n->rfind(std::string(sg::repair_detail::quarantine_prefix), 0) == 0) { aside = true; }
	}
	return marker && !aside;
}
bool damaged_stopped(world& w, node& x, std::mt19937_64& gen) {
	plain(x);
	if (!prepared(w, gen, 4)) { return false; }
	flush_both(x);
	w.shut(x, false);
	flush_both(x);
	if (!damage(x, kind::manifest, std::string())) { return false; }
	flush_both(x);  // the damage durable: only the opens' own writes are in the caches
	return true;
}
std::uint64_t damaged_open_mutations(std::uint64_t seed, bool one_disk) {
	context = "quarantine kill cut, the damaged open, " + disks(one_disk) + ", uncut, seed " + std::to_string(seed);
	world w(1, seed, false, {}, one_disk);
	std::mt19937_64 gen(seed);
	auto& x = *w.nodes.at(1);
	if (!damaged_stopped(w, x, gen)) { return 0; }
	return damaged_open(x, ~std::uint64_t(0));
}
// The damaged open killed `n` index mutations in, the reopen, a power cut at `end`: the replica
// reopens damaged, never refused. Returns whether the kill left the marker alone.
std::uint64_t marker_alone_runs = 0;
bool quarantine_kill_cut(std::uint64_t seed, bool one_disk, std::uint64_t n, int end) {
	context = "quarantine kill cut, " + disks(one_disk) + ", the damaged open killed at index mutation " + std::to_string(n) + ", " + cut_ends[end] + ", seed " + std::to_string(seed);
	world w(1, seed, false, {}, one_disk);
	std::mt19937_64 gen(seed);
	auto& x = *w.nodes.at(1);
	if (!damaged_stopped(w, x, gen)) { return false; }
	damaged_open(x, n);
	const bool alone = marker_alone(x);
	if (alone) { ++marker_alone_runs; }
	w.boot(x);
	if (!check(opened(w, x, true) && x.p->g->damaged(), "the damaged replica opens damaged after the kill: " + error_of(x.p->opening))) { return alone; }
	cut_at(w, x, end);
	++cases;
	check(opened(w, x, true) && x.p->g->damaged(), "the damaged replica reopens damaged after the power cut, never refused: " + error_of(x.p->opening));
	return alone;
}

// Row 24 on the restart (review v5 C5): a lone voter's re-found killed `k` index mutations in (~0:
// uncut). With its marker renamed and the re-found unfinished, the restart (refound_finish, then
// the target's open) cut `j` journal mutations in (~0: uncut); `end` 0 the index's drive losing its
// cache and the journal's keeping it, 1 both by the coin. Then a restart that opens the old group
// or the target, never refused. False once `k` or `j` is past the run's mutations.
struct kill_span {
	std::uint64_t index = 0, journal = 0;  // the re-found's index mutations (k uncut), the restart's journal ones (j uncut)
	bool reached = false;                 // the kill left the marker with the re-found unfinished
};
constexpr std::uint64_t uncut = ~std::uint64_t(0);
std::uint64_t refound_kill_runs = 0;
bool refound_kill_cut(std::uint64_t seed, bool full, bool one_disk, bool equal_ids, std::uint64_t k, std::uint64_t j, int end, kill_span* span) {
	std::optional<std::uint64_t> arm;  // the restart's cut, armed once its host is up
	std::uint64_t armed_at = 0;
	context = std::string("refound kill cut, ") + (full ? "full, " : "plain, ") + disks(one_disk) + (equal_ids ? ", equal ids" : ", distinct ids") + ", re-found killed at index mutation " +
		(k == uncut ? std::string("none") : std::to_string(k)) + ", restart cut at journal mutation " + (j == uncut ? std::string("none") : std::to_string(j)) +
		(end == 0 ? ", the index's drive loses its cache, the journal's keeps it" : ", both by the coin") + ", seed " + std::to_string(seed);
	world w(1, seed, false, {}, one_disk);
	std::mt19937_64 gen(seed);
	auto& x = *w.nodes.at(1);
	if (full) {
		x.name_full();
	} else {
		plain(x);
	}
	if (!prepared(w, gen, 4)) { return false; }
	flush_both(x);
	const auto target = fresh(equal_ids ? gid : 9);
	const auto old_incarnation = x.p->host->entry(gid)->incarnation;
	carry_on_boot(w, target, old_incarnation);
	auto inner = w.opens;
	w.opens = [&arm, &armed_at, inner](node& y) {
		armed_at = y.journal_disk().mutations();
		if (arm) {
			y.journal_disk().power_off_after(*arm);
			arm.reset();
		}
		return inner(y);
	};
	booted_marker.reset();
	// Process 1: the re-found, killed k index mutations in.
	const auto index_at = x.dir_disk.mutations();
	if (k != uncut) { x.dir_disk.power_off_after(k); }
	auto s = start(x.p->loop_ref(), sg::refound(*x.p->g, target));
	x.run();
	for (int i = 0; i < 400000 && !s->done && !x.dir_disk.powered_off(); ++i) { w.step(); }
	if (k == uncut) {
		span->index = x.dir_disk.mutations() - index_at;
		return check(s->done && !s->error, "the uncut re-found completes: " + error_of(s));
	}
	const bool finished = s->done && !s->error;
	if (!x.dir_disk.powered_off() && !finished) { return false; }  // past the run's mutations
	w.shut(x, false);
	x.host_disk.power_on();
	x.dir_disk.power_on();
	span->reached = !finished && sg::read_marker(*x.index_io()).has_value();
	if (!span->reached) { return true; }  // `crash`'s kill rows reach the rest
	if (j == uncut) {
		++refound_kill_runs;
	} else {
		arm = j;
	}
	// Process 2: the restart, refound_finish then the target's open, cut j journal mutations in.
	w.boot(x);
	for (int i = 0; i < 400000 && x.p->opening && !x.p->opening->done && !x.journal_disk().powered_off(); ++i) { w.step(); }
	if (j == uncut) {
		span->journal = x.journal_disk().mutations() - armed_at;
		return check(x.open() && x.p->g->identity() == target.identity, "the uncut restart serves the target: " + error_of(x.p->opening));
	}
	const bool restarted = x.open();
	if (end == 0) {
		w.shut(x, true, cache_kept, cache_lost);
	} else {
		w.shut(x, true);
	}
	// Process 3: a restart after the power cut.
	booted_marker.reset();
	w.boot(x);
	++cases;
	if (!opened(w, x)) { restart_refused(x, target); }
	return !restarted;  // once the restart served the target before the cut, later cuts are past it
}

// Row 7 (D197, review N2; D199): a voter holds the installed bundle's pin while uploads apply past
// its checkpoint; its close's checkpoint cannot fit the voter's replacement pool, so the close
// publishes nothing, and `release_pins_held` would move strata's head to release the pin. It keeps
// the pin in strata's manifest instead, the head where it was, no device flushed. A power cut, each
// end: the voter opens and replays, and its first checkpoint releases the pin the close left.
std::uint64_t held_kept = 0;
void held_cut(std::uint64_t seed, bool one_disk, int end) {
	context = "held cut, " + disks(one_disk) + ", " + cut_ends[end] + ", seed " + std::to_string(seed);
	world w(1, seed, false, {}, one_disk);
	std::mt19937_64 gen(seed);
	auto& x = *w.nodes.at(1);
	plain(x);
	if (!prepared(w, gen, 6) || !checkpointed(w, x, "the voter's")) { return; }
	// A pool that holds the log's bound and this bundle with some room, not a bundle with more uploads.
	strata::byte_budget storage{std::uint64_t(1) << 30};
	const auto bound = cs::checkpoint_detail::maximum_size(config(1, 1, storage).options.limits);
	x.replacement_pool = bound + sg::encode(x.p->g->recovered()).size() + 256;
	w.shut(x, false);
	w.boot(x);
	if (!check(opened(w, x), "the voter reopens with its pool: " + error_of(x.p->opening))) { return; }
	auto& j = w.add_joiner(2);
	plain(j);
	if (!change(w, 1, [&](cs::Membership& m) {
		m.members.push_back({j.id, j.id, cs::MemberRole::Learner});
		m.next_incarnation = j.id + 1;
	}, 1)) { return; }
	if (!check(w.settle(), "the learner joins") || !check(j.p->g->installs() >= 1, "the learner installs")) { return; }
	auto& g = *x.p->g;
	if (!check(!g.strata().manifest().pins.empty(), "the voter holds the installed bundle's pin")) { return; }
	flush_both(x);
	const auto floor = g.applied();
	const auto head = g.strata().manifest().applied_index;
	for (int i = 0; i < 24; ++i) {
		if (!written(w, x, g, "U|" + std::to_string(700 + i) + "|0|held")) { return; }
	}
	if (!check(!g.fenced() && !g.damaged() && g.applied() > head, "the uploads apply past strata's head, the voter sound")) { return; }
	const auto flushes = [&] { return x.journal_disk().operations(fl::op::flush_device); };
	const auto before_close = flushes();
	auto c = start(x.p->loop_ref(), g.close());
	x.run();
	for (int i = 0; i < 400000 && !c->done; ++i) { w.step(); }
	if (!check(c->done && c->error, "the close's checkpoint does not fit the pool: " + error_of(c))) { return; }
	const auto& m = g.strata().manifest();
	check(m.applied_index == head, "the close's release keeps strata's head: " + std::to_string(m.applied_index) + ", " + std::to_string(head) + " before");
	check(flushes() == before_close, "the close flushes nothing: " + std::to_string(flushes() - before_close));
	if (!m.pins.empty()) { ++held_kept; }
	if (seed == 1) { std::printf("refound: %s: head %llu after the close, %llu before, %zu pins kept; %s\n", context.c_str(), ull(m.applied_index), ull(head), m.pins.size(), error_of(c).c_str()); }
	const auto left = m.pins;
	x.replacement_pool.reset();  // the reopen checkpoints
	w.retire(j.id);  // it applied the uploads, which a plain cut may take from the lone voter
	const auto before = cut_past(w, x, end, floor);
	++cases;
	if (!check(opened(w, x), "the voter opens after a power cut: " + error_of(x.p->opening))) { return; }
	replayed(w, x, floor, before);
	if (!checkpointed(w, x, "the reopened voter's")) { return; }
	const auto& now = x.p->g->strata().manifest().pins;
	for (const auto generation : left) {
		check(std::find(now.begin(), now.end(), generation) == now.end(), "the first checkpoint releases the pin the close left, generation " + std::to_string(generation));
	}
}

// Chained ids (C1, `id-only`): shard C takes A's freed id; A's finish, run again after C's target
// founded there, deletes nothing of it.
void chained(std::uint64_t seed) {
	context = "chained ids, seed " + std::to_string(seed);
	world w(1, seed);
	std::mt19937_64 gen(seed);
	if (!prepared(w, gen, 6)) { return; }
	auto& x = *w.nodes.at(1);
	shard c(w, x, 7);
	if (!c.g || c.g->fenced()) { return; }
	auto a = refound_at(w, x, *x.p->g, fresh(9));  // A (gid) to 9: its id freed
	if (!check(a->done && !a->error, "A's re-found completes: " + error_of(a))) { return; }
	auto t = fresh(gid);
	t.options.configuration.configuration[2] = 'C';
	auto s = refound_at(w, x, *c.g, t);  // C (7) to A's freed id
	if (!check(s->done && !s->error, "C's re-found to A's freed id completes: " + error_of(s))) { return; }
	c.g.reset();
	c.g.emplace(*x.p->lp, target_config(t), std::make_unique<fl::io>(c.dir), c.storage, {'s', 'h', 'a', 'r', 'd', '7'}, c.app, task::scheduler_ref::of(x.p->chore_s));
	auto o = start(x.p->loop_ref(), c.g->open());
	x.run();
	for (int i = 0; i < 400000 && !o->done; ++i) { w.step(); }
	if (!check(o->done && !o->error, "C's target opens at A's freed id: " + error_of(o))) { return; }
	const auto founded = x.p->host->entry(gid)->incarnation;
	const auto a_dir = x.index_io();
	auto f = start(x.p->loop_ref(), sg::refound_finish(*a_dir, *x.p->lp));  // A's marker still names its old incarnation
	x.run();
	for (int i = 0; i < 400000 && !f->done; ++i) { w.step(); }
	check(f->done && !f->error, "A's finish completes: " + error_of(f));
	check(x.p->host->status(gid) != j::GroupStatus::none && x.p->host->entry(gid)->incarnation == founded, "C's new group at A's freed id stays");
	written(w, x, *c.g, "P|c|after A's finish");
	c.close(w, x);
	++cases;
}

// The target's base names its own founding membership, not the old group's (strata-leave-rows,
// docs/design/leave-rows.md D7): founded with limits, so the two differ, in memory and in the
// published base a restart recovers from.
void membership(std::uint64_t seed) {
	context = "the target's membership, seed " + std::to_string(seed);
	world w(1, seed);
	std::mt19937_64 gen(seed);
	if (!prepared(w, gen, 4)) { return; }
	auto& x = *w.nodes.at(1);
	const auto old = x.p->g->recovered().membership;
	auto target = fresh(9);
	cs::Membership founding;
	founding.members.push_back({1, 1, cs::MemberRole::Voter});
	founding.next_incarnation = 2;
	founding.limits = target.options.limits;
	target.options.founding = founding;
	if (!check(old && *old != founding, "the old group's bundle names its own membership")) { return; }
	carry_on_boot(w, target, x.p->host->entry(gid)->incarnation);
	if (!carried(w, x, target)) { return; }
	check(x.p->g->recovered().membership == founding, "the target's base names its founding membership");
	w.shut(x, false);
	w.boot(x);
	if (!check(opened(w, x), "the target reopens: " + error_of(x.p->opening))) { return; }
	check(x.p->g->recovered().membership == founding, "the published base a restart recovers names the target's founding membership");
	written(w, x, *x.p->g, "P|m|after the restart");
	++cases;
}

// C4, the open's rules: rule 1 (the old id's open), rule 2 (other identities) and rule 3 (H off
// the bundle) refuse with the index, the set and the journal byte-equal.
void open_refused(world& w, node& x, group_type::config c, const std::string& reason) {
	std::vector<std::map<std::string, std::string>> before{bytes_of(x.dir_disk), bytes_of(x.host_disk)};
	x.p->g.reset();
	x.p->g.emplace(*x.p->lp, std::move(c), x.index_io(), x.storage, group_uuid, x.app, task::scheduler_ref::of(x.p->chore_s));
	auto o = start(x.p->loop_ref(), x.p->g->open());
	x.run();
	for (int i = 0; i < 400000 && !o->done; ++i) { w.step(); }
	check(o->done && o->error && what(o->error).find(reason) != std::string::npos, "the open is refused naming '" + reason + "': " + error_of(o));
	if (o->done && o->error) { std::printf("refound: %s: %s\n", context.c_str(), what(o->error).c_str()); }
	check(bytes_of(x.dir_disk) == before[0], "the index and the set are byte-equal");
	check(bytes_of(x.host_disk) == before[1], "the journal is byte-equal");
	++cases;
}

void open_rules(std::uint64_t seed) {
	for (int rule = 1; rule <= 3; ++rule) {
		context = "the open's rule " + std::to_string(rule) + ", seed " + std::to_string(seed);
		world w(1, seed);
		std::mt19937_64 gen(seed);
		if (!prepared(w, gen, 6)) { return; }
		auto& x = *w.nodes.at(1);
		const auto target = fresh(9);
		auto s = refound_at(w, x, *x.p->g, target);
		if (!check(s->done && !s->error, "the re-found completes: " + error_of(s))) { return; }
		if (rule == 1) {
			strata::byte_budget unused{1};
			open_refused(w, x, config(1, 1, unused), "was re-founded as group 9");
		} else if (rule == 2) {
			auto c = target_config(target);
			c.identity = j::Identity{'X'};
			open_refused(w, x, std::move(c), "differ from the re-found marker's");
		} else {
			auto m = *sg::read_marker(*x.index_io());
			auto b = sg::decode(m.bundle);
			b.position += 1;
			m.bundle = sg::encode(b);
			sg::write_marker(*x.index_io(), m);
			open_refused(w, x, target_config(target), "is not the re-found's base");
		}
	}
}

// C2 (c): the old group's open over the directory after the carry: refused, ids distinct
// (the journal holds no group under strata's head, D4) and equal (Recovery's configuration check).
void old_open(std::uint64_t seed) {
	for (const bool equal_ids : {false, true}) {
		context = std::string("the old group's open after the carry, ") + (equal_ids ? "equal ids" : "distinct ids") + ", seed " + std::to_string(seed);
		world w(1, seed);
		std::mt19937_64 gen(seed);
		if (!prepared(w, gen, 6)) { return; }
		auto& x = *w.nodes.at(1);
		const auto target = fresh(equal_ids ? gid : 9);
		carry_on_boot(w, target, x.p->host->entry(gid)->incarnation);
		if (!carried(w, x, target)) { return; }
		written(w, x, *x.p->g, "P|n|new group's");
		// The target closes before the old configuration's open replaces it (~group's contract).
		auto s = start(x.p->loop_ref(), x.p->g->close());
		x.run();
		for (int i = 0; i < 400000 && !s->done; ++i) { w.step(); }
		if (!check(s->done && !s->error, "the target closes: " + error_of(s))) { return; }
		w.opens = nullptr;
		strata::byte_budget unused{1};
		open_refused(w, x, config(1, 1, unused), equal_ids ? "fixed configuration mismatch" : "holds no group");
	}
}

// C3, the records identical: oracle's digest (every document, every set file's bytes, the state)
// at the old group's close, after the target's open, after a restart, and, ids equal, on two
// learners installed from the founded base; a write in flight at each ack level. A write after
// the re-found lands at P_b + 2 (the NoOp at P_b + 1), term T_b + 2^32 + 1.
void records(std::uint64_t seed) {
	for (const bool equal_ids : {false, true}) {
		for (const auto level : {sg::ack::none, sg::ack::quorum}) {
			context = std::string("records, ") + (equal_ids ? "equal ids" : "distinct ids") + (level == sg::ack::none ? ", none" : ", quorum") + " in flight, seed " + std::to_string(seed);
			world w(1, seed);
			std::mt19937_64 gen(seed);
			if (!prepared(w, gen, 12)) { return; }
			auto& x = *w.nodes.at(1);
			const auto target = fresh(equal_ids ? gid : 9);
			carry_on_boot(w, target, x.p->host->entry(gid)->incarnation);
			const auto applied_before = x.p->g->applied();
			const digest before = of(*x.p->g, x.app);
			check(before == replay(x.log, applied_before), "before the re-found, the records are a replay");
			auto inflight = start(x.p->loop_ref(), x.p->g->propose("P|w|in flight", level));
			x.run();
			auto s = refound_at(w, x, *x.p->g, target);
			if (s->done && refused_error(s->error)) {  // the write landed past the close's checkpoint (D2)
				x.p->g.reset();
				w.attach(x);
				if (!check(opened(w, x) && w.settle(false), "the old group reopens after the refusal")) { return; }
				carry_on_boot(w, target, x.p->host->entry(gid)->incarnation);
				s = refound_at(w, x, *x.p->g, target);
			}
			if (!check(s->done && !s->error, "the re-found completes: " + error_of(s))) { return; }
			const sg::bundle base = x.p->g->recovered();
			// The closed group's file set has let its directory go: its records are the replay
			// through P_b, which is `before` unless the write in flight landed under the bundle.
			const digest at_base = replay(x.log, base.position);
			check(base.position >= applied_before, "the bundle covers the records before the re-found");
			if (base.position == applied_before) { check(at_base == before, "the bundle holds the records before the re-found"); }
			if (inflight->done && !inflight->error) { check(inflight->value->placement.index <= base.position, "the write in flight is under the bundle"); }
			x.p->g.reset();
			w.attach(x);
			if (!check(opened(w, x), "the target opens: " + error_of(x.p->opening))) { return; }
			check(of(*x.p->g, x.app) == at_base, "the target's records equal the old group's at its close");
			for (int i = 0; i < 400000 && !x.p->lp->driver().state(target.id)->leader; ++i) { w.step(); }
			auto after = start(x.p->loop_ref(), x.p->g->propose("P|y|after the re-found"));
			x.run();
			for (int i = 0; i < 400000 && !after->done; ++i) { w.step(); }
			if (!check(after->done && !after->error, "a write after the re-found: " + error_of(after))) { return; }
			const auto at = after->value->placement;
			check(at.index == base.position + 2 && at.term == base.term + sg::refound_term_shift + 1,
				"it lands at P_b + 2, term T_b + 2^32 + 1: " + std::to_string(at.index) + ", term " + std::to_string(at.term));
			check(of(*x.p->g, x.app) == replay(x.log, x.p->g->applied()), "the records past the write are a replay");
			w.shut(x, false);
			w.boot(x);
			if (!check(opened(w, x), "the target reopens: " + error_of(x.p->opening))) { return; }
			check(x.p->g->id() == target.id && x.p->g->identity() == target.identity, "the restart serves the target");
			check(x.p->g->recovered().position == base.position, "the restart recovers the founded base");
			for (int i = 0; i < 400000 && x.p->g->applied() < at.index; ++i) { w.step(); }
			check(x.p->g->applied() >= at.index, "after a restart, the write is applied: " + std::to_string(x.p->g->applied()) + " of " + std::to_string(at.index));
			check(of(*x.p->g, x.app) == replay(x.log, x.p->g->applied()), "after a restart, the records are a replay through " + std::to_string(x.p->g->applied()));
			if (equal_ids) {  // learners in the world's group: they install from the founded base
				auto boots = w.opens;
				w.opens = [boots, target](node& y) {
					if (!y.joiner) { return boots(y); }
					auto c = target_config(target);
					c.options.configuration.local = y.id;
					c.options.configuration.voters.clear();
					c.identity = j::Identity{'L', char('0' + y.id)};
					y.p->g.emplace(*y.p->lp, std::move(c), y.index_io(), y.storage, group_uuid, y.app, task::scheduler_ref::of(y.p->chore_s));
					y.p->opening = start(y.p->loop_ref(), y.p->g->open());
					return true;
				};
				for (const cs::NodeId id : {2, 3}) {
					auto& y = w.add_joiner(id);
					if (!change(w, 1, [&](cs::Membership& m) {
						m.members.push_back({y.id, y.id, cs::MemberRole::Learner});
						m.next_incarnation = y.id + 1;
					}, 1)) { return; }
				}
				if (!check(w.settle(), "the learners install and catch up")) { return; }
				const auto leader = of(*x.p->g, x.app);
				for (const cs::NodeId id : {2, 3}) {
					auto& y = *w.nodes.at(id);
					check(y.p->g->installs() > 0 || y.installs > 0, "learner " + std::to_string(id) + " installs from the founded base");
					check(of(*y.p->g, y.app) == leader, "learner " + std::to_string(id) + "'s records equal the leader's");
				}
			}
			std::printf("refound: %s: base (%llu, term %llu), the write after at (%llu, term %llu)\n", context.c_str(), ull(base.position), ull(base.term), ull(at.index), ull(at.term));
			++cases;
		}
	}
}

// C2 (a), (b): an old copy never votes. Ids equal (the copy's group answers at the target's id),
// a byte copy of node 1's disks taken before the re-found. (a) The copy's journal under the
// target's configuration is refused at recovery. (b) The copy runs as its old solo group at node
// 1's address beside the new group, grown to three voters; each frame crosses a hello of both
// ends' identities (hello.h), and over 20 elections none between the copy and the new group
// passes. Mutant `identity-kept` (R's identity check gone, the target given the old identities):
// (b) dies.
void old_copy(std::uint64_t seed) {
	context = "an old copy, seed " + std::to_string(seed);
	world w(1, seed);
	std::mt19937_64 gen(seed);
	if (!prepared(w, gen, 12)) { return; }
	auto& x = *w.nodes.at(1);
	auto target = fresh(gid);
	w.shut(x, false);
	auto copy = std::make_unique<node>();
	copy->id = 101;
	copy->speaks_as = 1;
	copy->app.seen = &copy->log;
	for (auto [to, from] : {std::pair{&copy->host_disk, &x.host_disk}, std::pair{&copy->dir_disk, &x.dir_disk}}) {
		std::destroy_at(to);
		std::construct_at(to, from->snapshot());
	}
	w.boot(x);
	if (!check(opened(w, x) && w.settle(false), "node 1 reopens after the copy")) { return; }
	carry_on_boot(w, target, x.p->host->entry(gid)->incarnation);
	if (!carried(w, x, target)) { return; }
	written(w, x, *x.p->g, "P|n|new group's");

	// (a) The copy's journal opened under the target's configuration.
	auto boots = w.opens;
	bool old_group = false;
	w.opens = [&, boots, target](node& y) {
		if (y.speaks_as) {
			auto c = old_group ? config(1, 1, y.storage) : target_config(target);
			y.p->g.emplace(*y.p->lp, std::move(c), y.index_io(), y.storage, group_uuid, y.app, task::scheduler_ref::of(y.p->chore_s));
			y.p->opening = start(y.p->loop_ref(), y.p->g->open());
			return true;
		}
		if (!y.joiner) { return boots(y); }
		auto c = target_config(target);
		c.options.configuration.local = y.id;
		c.options.configuration.voters.clear();
		c.identity = j::Identity{'L', char('0' + y.id)};
		y.p->g.emplace(*y.p->lp, std::move(c), y.index_io(), y.storage, group_uuid, y.app, task::scheduler_ref::of(y.p->chore_s));
		y.p->opening = start(y.p->loop_ref(), y.p->g->open());
		return true;
	};
	auto& c = *copy;
	w.nodes.emplace(c.id, std::move(copy));
	w.boot(c);
	for (int i = 0; i < 400000 && !c.p->opening->done; ++i) { w.step(); }
	check(c.p->opening->done && c.p->opening->error, "(a) the copy's journal under the target's configuration is refused: " + error_of(c.p->opening));
	if (c.p->opening->done && c.p->opening->error) { std::printf("refound: %s: (a) %s\n", context.c_str(), what(c.p->opening->error).c_str()); }
	w.shut(c, false);

	// (b) The copy as its old solo group at node 1's address; the new group grows to three voters.
	std::uint64_t admitted = 0, refused = 0;
	w.admits = [&](const envelope& e, node& to) {
		auto& from = *w.nodes.at(e.sender ? e.sender : e.from);
		if (!from.p || !from.p->g || !to.p->g) { return false; }
		const auto hello = [](node& n, cs::NodeId as) {
			cs::transport::Hello h;
			h.cluster = n.p->g->configuration().cluster;
			h.group = n.p->g->configuration().configuration;
			h.epoch = cs::Identity{'E'};
			h.connection = cs::Identity{'C', char('0' + n.id % 64)};
			h.node = as;
			return h;
		};
		try {
			cs::transport::validate_hello(hello(from, e.from), hello(to, e.to), e.from, cs::transport::Lane::Control);
		} catch (const std::invalid_argument&) {
			refused += (from.speaks_as || to.speaks_as);
			return false;
		}
		admitted += (from.speaks_as || to.speaks_as);
		return true;
	};
	old_group = true;
	w.boot(c);
	for (int i = 0; i < 400000 && !c.p->opening->done; ++i) { w.step(); }
	if (!check(c.open(), "(b) the copy opens as its old group: " + error_of(c.p->opening))) { return; }
	for (const cs::NodeId id : {2, 3}) {
		auto& y = w.add_joiner(id);
		if (!change(w, 1, [&](cs::Membership& m) {
			m.members.push_back({y.id, y.id, cs::MemberRole::Learner});
			m.next_incarnation = y.id + 1;
		}, 1)) { return; }
		if (!check(w.settle(), "learner " + std::to_string(id) + " catches up")) { return; }
		if (!change(w, 1, [&](cs::Membership& m) {
			for (auto& member : m.members) {
				if (member.node == y.id) { member.role = cs::MemberRole::Voter; }
			}
		}, 1)) { return; }
		if (!check(w.settle(), "voter " + std::to_string(id) + " settles")) { return; }
	}
	const auto voters = w.leader()->p->lp->driver().state(gid)->membership;
	check(std::count_if(voters.members.begin(), voters.members.end(), [](const cs::Member& m) { return m.role == cs::MemberRole::Voter; }) == 3, "the new group has three voters");
	std::uint64_t elections = 0;
	for (int k = 0; k < 20; ++k) {
		const auto before = failures;
		depose(w);
		if (failures != before) { break; }
		++elections;
	}
	check(elections == 20, "20 elections: " + std::to_string(elections));
	check(refused > 0, "the copy and the new group meet: " + std::to_string(refused) + " frames refused");
	check(admitted == 0, "no frame between the copy and the new group passes the hello: " + std::to_string(admitted));
	w.admits = nullptr;
	w.retire(101);
	same_digests(w);
	std::printf("refound: %s: (b) %llu elections, %llu frames between the copy and the new group refused, %llu admitted\n", context.c_str(), ull(elections), ull(refused), ull(admitted));
	++cases;
}

}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "";
	auto wants = [&](const char* c) { return only.empty() || only == c; };
	if (wants("codec")) {
		codec();
		bundle_codec();
	}
	if (wants("marker-cut")) { marker_cut(64); }
	if (only == "crash") {  // `crash [seed=N[-M]] [word...]`: the configurations whose names hold every word
		std::vector<std::string> words(argv + 2, argv + argc);
		std::uint64_t first = 1, last = 1;
		if (!words.empty() && words.front().rfind("seed=", 0) == 0) {
			const auto range = words.front().substr(5);
			const auto dash = range.find('-');
			first = std::stoull(range.substr(0, dash));
			last = dash == std::string::npos ? first : std::stoull(range.substr(dash + 1));
			words.erase(words.begin());
			failures_shown = failures_fatal = 1000000;  // a sweep over seeds tallies every failure
		}
		for (auto seed = first; seed <= last; ++seed) { crash(seed, words); }
		std::printf("refound: %llu cases: %s\n", ull(cases), failures ? "FAIL" : "ok");
		return failures || !cases ? 1 : 0;
	}
	// `close-cut [N]`: seeds 1 to N (default 16), each disk layout, unsettled and settled, each
	// close mode, clean and with a write. `checkpoint-cut [N]`: the same with that write
	// checkpointed before the close (an ordinary checkpoint's commit under a clean close).
	if (only == "close-cut" || only == "checkpoint-cut") {
		const std::uint64_t n = argc > 2 ? std::stoull(argv[2]) : 16;
		failures_shown = failures_fatal = 1000000;  // a sweep over seeds tallies every failure
		for (std::uint64_t seed = 1; seed <= n; ++seed) {
			for (const bool one_disk : {false, true}) {
				for (const bool settled : {false, true}) {
					for (const bool deferred : {false, true}) {
						if (only == "checkpoint-cut") {
							close_cut(seed, one_disk, settled, true, true, deferred);
							continue;
						}
						close_cut(seed, one_disk, settled, false, false, deferred);
						close_cut(seed, one_disk, settled, true, false, deferred);
					}
				}
			}
		}
		std::printf("refound: %llu cases: %s\n", ull(cases), failures ? "FAIL" : "ok");
		return failures || !cases ? 1 : 0;
	}
	// The removals' cut cases (group-close.md, "Every removal and rename"), seeds 1 to N, one disk
	// and two, each end: `retire-cut [N]` (default 8) after the second and the third checkpoint;
	// `mid-cut [N]`, `roll-cut [N]` (its commit a rollover; default 32) and `kill-cut [N]` (default 4) at each
	// index mutation of the retiring checkpoint and after its end, `kill-cut` also before it;
	// `quarantine-cut [N]` (default 8).
	if (only == "retire-cut" || only == "mid-cut" || only == "roll-cut" || only == "kill-cut" || only == "quarantine-cut") {
		const std::uint64_t n = argc > 2 ? std::stoull(argv[2]) : only == "retire-cut" || only == "quarantine-cut" ? 8 : only == "roll-cut" ? 32 : 4;
		const bool roll = only == "roll-cut";
		failures_shown = failures_fatal = 1000000;
		for (std::uint64_t seed = 1; seed <= n; ++seed) {
			for (const bool one_disk : {false, true}) {
				const std::uint64_t total = only == "mid-cut" || roll || only == "kill-cut" ? retiring_mutations(seed, one_disk, roll) : 0;
				if (seed == 1 && total) { std::printf("refound: %s, %s: the retiring checkpoint makes %llu index mutations\n", only.c_str(), disks(one_disk).c_str(), ull(total)); }
				for (int end = 0; end < 4; ++end) {
					if (only == "retire-cut") {
						for (const int after : {2, 3}) { retire_cut(seed, one_disk, after, end); }
					} else if (only == "quarantine-cut") {
						quarantine_cut(seed, one_disk, end);
					} else {
						if (only == "kill-cut") { kill_cut(seed, one_disk, std::nullopt, end); }
						for (std::uint64_t k = 0; k <= total; ++k) {
							if (only == "mid-cut" || roll) {
								mid_cut(seed, one_disk, k, end, roll);
							} else {
								kill_cut(seed, one_disk, k, end);
							}
						}
					}
				}
			}
		}
		std::printf("refound: %llu cases: %s\n", ull(cases), failures ? "FAIL" : "ok");
		return failures || !cases ? 1 : 0;
	}
	// `quarantine-kill-cut [N] [M]` (review v5 C1): seeds 1 to N (default 4) each kill of the damaged
	// open and each cut end, then seeds N+1 to M (default 400) the coin's end at the kills that left
	// the marker alone, one disk and two.
	if (only == "quarantine-kill-cut") {
		const std::uint64_t n = argc > 2 ? std::stoull(argv[2]) : 4, m = argc > 3 ? std::stoull(argv[3]) : 400;
		failures_shown = failures_fatal = 1000000;
		std::map<bool, std::set<std::uint64_t>> alone;  // per disk layout: the kills that left the marker alone
		for (std::uint64_t seed = 1; seed <= m; ++seed) {
			for (const bool one_disk : {false, true}) {
				if (seed > n) {
					for (const auto k : alone[one_disk]) { quarantine_kill_cut(seed, one_disk, k, 2); }
					continue;
				}
				const auto total = damaged_open_mutations(seed, one_disk);
				if (seed == 1) { std::printf("refound: quarantine kill cut, %s: the damaged open makes %llu index mutations\n", disks(one_disk).c_str(), ull(total)); }
				for (std::uint64_t k = 0; k <= total; ++k) {
					for (int end = 0; end < 4; ++end) {
						if (quarantine_kill_cut(seed, one_disk, k, end)) { alone[one_disk].insert(k); }
					}
				}
			}
		}
		std::printf("refound: quarantine kill cut: %llu runs left the marker alone\n", ull(marker_alone_runs));
		check(marker_alone_runs > 0, "a kill leaves the marker alone");
		std::printf("refound: %llu cases: %s\n", ull(cases), failures ? "FAIL" : "ok");
		return failures || !cases ? 1 : 0;
	}
	// `refound-kill-cut [N]` (review v5 C5): seeds 1 to N (default 1), plain and full, one disk and
	// two, distinct and equal ids; each kill of the re-found that leaves its marker unfinished, each
	// journal mutation of the restart, both ends.
	if (only == "refound-kill-cut") {
		const std::uint64_t n = argc > 2 ? std::stoull(argv[2]) : 1;
		failures_shown = failures_fatal = 1000000;
		for (std::uint64_t seed = 1; seed <= n; ++seed) {
			for (const bool full : {false, true}) {
				for (const bool one_disk : {false, true}) {
					for (const bool equal_ids : {false, true}) {
						kill_span whole;
						if (!refound_kill_cut(seed, full, one_disk, equal_ids, uncut, uncut, 0, &whole)) { continue; }
						std::uint64_t kills = 0, runs = 0;
						for (std::uint64_t k = 0; k <= whole.index + 1; ++k) {
							kill_span at;
							if (!refound_kill_cut(seed, full, one_disk, equal_ids, k, uncut, 0, &at)) { break; }
							if (!at.reached) { continue; }
							++kills;
							for (int end = 0; end < 2; ++end) {
								for (std::uint64_t j = 0; j <= at.journal + 1; ++j) {
									kill_span cut;
									++runs;
									if (!refound_kill_cut(seed, full, one_disk, equal_ids, k, j, end, &cut)) { break; }
								}
							}
						}
						if (seed == 1) {
							std::printf("refound: refound kill cut, %s, %s, %s ids: the re-found makes %llu index mutations; %llu kills left the marker unfinished; %llu restart cuts\n",
								full ? "full" : "plain", disks(one_disk).c_str(), equal_ids ? "equal" : "distinct", ull(whole.index), ull(kills), ull(runs));
						}
					}
				}
			}
		}
		std::printf("refound: refound kill cut: %llu kills reached the restart with the marker unfinished\n", ull(refound_kill_runs));
		check(refound_kill_runs > 0, "a kill leaves the marker with the re-found unfinished");
		std::printf("refound: %llu cases: %s\n", ull(cases), failures ? "FAIL" : "ok");
		return failures || !cases ? 1 : 0;
	}
	if (only == "rule-table") {  // A3 (D199): each commit site's device calls, by value, per layout
		failures_shown = failures_fatal = 1000000;
		rule_table();
		std::printf("refound: %llu cases: %s\n", ull(cases), failures ? "FAIL" : "ok");
		return failures || !cases ? 1 : 0;
	}
	// `held-cut [N]` (row 7, review N2): seeds 1 to N (default 8), one disk and two, each cut end; at
	// least one close's release moves strata's head, or the case proves nothing.
	if (only == "held-cut") {
		const std::uint64_t n = argc > 2 ? std::stoull(argv[2]) : 8;
		failures_shown = failures_fatal = 1000000;
		for (std::uint64_t seed = 1; seed <= n; ++seed) {
			for (const bool one_disk : {false, true}) {
				for (int end = 0; end < 3; ++end) { held_cut(seed, one_disk, end); }
			}
		}
		std::printf("refound: held cut: %llu closes kept a pin rather than move strata's head\n", ull(held_kept));
		check(held_kept > 0, "a close keeps a pin whose release would move strata's head");
		std::printf("refound: %llu cases: %s\n", ull(cases), failures ? "FAIL" : "ok");
		return failures || !cases ? 1 : 0;
	}
	// `running-cut [N]`: seeds 1 to N (default 8), one disk and two, each k and cut end.
	// `release-cut [N]`: seeds 1 to N (default 8), one disk and two, each release (superseded,
	// stale) and the install, each cut end; at least one release moves strata's head, or the case
	// proves nothing.
	if (only == "running-cut" || only == "release-cut") {
		const std::uint64_t n = argc > 2 ? std::stoull(argv[2]) : 8;
		failures_shown = failures_fatal = 1000000;
		for (std::uint64_t seed = 1; seed <= n; ++seed) {
			for (const bool one_disk : {false, true}) {
				for (int end = 0; end < 3; ++end) {
					if (only == "running-cut") {
						for (const int k : {0, 1, 2, 3, 5, 8, 13, 21, 34}) { running_cut(seed, one_disk, k, end); }
						continue;
					}
					for (const auto* how : {"superseded", "stale", "install"}) { release_cut(seed, one_disk, how, end); }
				}
			}
		}
		if (only == "release-cut") {
			std::printf("refound: release cut: %llu releases waited for the next checkpoint\n", ull(release_waited));
			check(release_waited > 0, "a release that would move strata's head waits");
		}
		std::printf("refound: %llu cases: %s\n", ull(cases), failures ? "FAIL" : "ok");
		return failures || !cases ? 1 : 0;
	}
	for (std::uint64_t seed : {1, 2}) {
		if (wants("marked")) {
			marked(seed, false);
			marked(seed, true);
		}
		if (wants("released")) { released(seed); }
		if (wants("two-voters")) { two_voters(seed); }
		if (wants("learner")) { learner(seed); }
		if (wants("damaged")) { damaged(seed); }
		if (wants("stage")) { stage(seed); }
		if (wants("marker")) { other_marker(seed); }
		if (wants("identity")) { identities(seed); }
		if (wants("target-voters")) { target_voters(seed); }
		if (wants("held")) { held(seed); }
		if (wants("swap")) { swap(seed); }
		if (wants("chained")) { chained(seed); }
		if (wants("open-rules")) { open_rules(seed); }
		if (wants("old-open")) { old_open(seed); }
		if (wants("records")) { records(seed); }
		if (wants("points")) { points(seed); }
		if (wants("old-copy")) { old_copy(seed); }
		if (wants("membership")) { membership(seed); }
	}
	std::printf("refound: %llu cases: %s\n", ull(cases), failures ? "FAIL" : "ok");
	return failures || !cases ? 1 : 0;
}
