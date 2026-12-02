// strata::group's re-found through its marker (docs/design/refound.md, design step 2; C4). The
// marker's codec; `refound` on a lone voter, closed at its checkpoint and marked; a `none` write
// racing the close, refused with nothing written and replayed by the reopen; and every refusal
// of R, each leaving the index, the set and the journal byte-equal and the old group serving.
// `refound_test [case]` runs one case (ctest runs them all).
#include "world.hh"

#include "strata/group/refound.hh"

#include <cstdio>
#include <random>
#include <string>
#include <vector>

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
		}
	}
	check(refused == bytes.size(), "every flipped byte is refused: " + std::to_string(refused) + " of " + std::to_string(bytes.size()));
	auto later = bytes;
	later[4] = 2;
	try {
		(void)sg::decode_marker(later);
		check(false, "version 2 is refused");
	} catch (const sg::corrupt_refound_marker& e) {
		check(std::string(e.what()).find("version 2 is unknown") != std::string::npos, std::string("the refusal names version 2: ") + e.what());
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
	check(x.p->host->status(gid) == j::GroupStatus::closed, "the old group closed into the host's table");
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

}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "";
	auto wants = [&](const char* c) { return only.empty() || only == c; };
	if (wants("codec")) { codec(); }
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
	}
	std::printf("refound: %llu cases: %s\n", ull(cases), failures ? "FAIL" : "ok");
	return failures || !cases ? 1 : 0;
}
