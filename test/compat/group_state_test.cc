// F2 (docs/mechanisms/compatibility.md): a bundle's application state is judged with the bundle,
// before anything is staged, activated or recovered. A newer build (state version 2) leads a
// group; an older build (reads 1 only) refuses its state naming it unsupported, and its directory
// stays byte-identical:
//   install    a learner given the newer leader's bundle fences at validate, nothing staged;
//   recovery   a rollback restart on the newer build's checkpoint fails its open, the file set
//              not cut back to the bundle's lengths;
//   refound    the older build's restart on a newer re-found's marker refuses the target's open,
//              the marker kept and the target unfounded; the newer build then serves it.
// `stage` (N1): a staged log of a newer files version is refused naming it, the learner not fenced.
// `compat_group_state_test install|recovery|refound|stage [seed]`.
#include "../placement/repair_world.hh"

#include "strata/group/refound.hh"

#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <string>

namespace {

using namespace repair_test;
using root_test::failures;

// blob's application with its state behind a version byte: `writes` is the version this build
// writes, and it reads 1 to `writes`. A build at 2 is the newer release; one at 1 the older.
struct versioned : blob::app {
	std::uint8_t writes = 1;
	std::string encode(const state& s) const { return char(writes) + blob::app::encode(s); }
	state decode(std::string_view bytes) const {
		if (bytes.empty()) { throw sg::corrupt_bundle("versioned: application state"); }
		const strata::version_window window{"blob state", 1, writes, writes};
		window.check(std::uint8_t(bytes[0]));
		return blob::app::decode(bytes.substr(1));
	}
};
static_assert(sg::application<versioned>);
// repair_world's replica_of with snapshots on, so a learner behind the log base installs.
struct replica_t final : replica {
	using group_type = sg::group<versioned>;
	versioned app;
	group_test::borrowed<group_type> g;
	std::optional<sg::refound_target> target;  // set: the boot opens the re-found's target

	void open_group(std::uint64_t) override {
		group_type::config c;
		if (target) {
			c = group_type::config{target->id, target->options, target->identity, std::nullopt};
		} else {
			fill(c);
		}
		c.options.snapshots = cs::SnapshotLimits{1, 1 << 20, 2};
		g.emplace(*p->lp, std::move(c), std::make_unique<fl::io>(dir_disk), storage, {'g', char('0' + gid), char('0' + inc)}, app, task::scheduler_ref::of(p->chore_s));
		if (target) {
			// The restart's order: the marker's finish (leaves the old group), then the target's open.
			auto work = [](fl::filesystem* d, sg::loop* l, group_type* gr) -> task::task<void> {
				fl::io io(*d);
				co_await sg::refound_finish(io, *l);
				co_await gr->open();
			};
			p->opening = start(p->loop_ref(), work(&dir_disk, p->lp.get(), &*g));
		} else {
			p->opening = start(p->loop_ref(), g->open());
		}
	}
	void fence_group() override {
		if (g) { g->fenced("the process stopped"); }
	}
	void drop_group() override { g.reset(); }
	cs::Index applied() const override { return g ? g->applied() : 0; }
	bool fenced() const override { return g && g->fenced(); }
	std::string fence_reason() const override { return g ? g->fence_reason() : std::string(); }
	cs::GroupId open_id() const { return target ? target->id : gid; }
	std::optional<sg::loop::driver_type::GroupState> st() const { return open() ? std::optional(p->lp->driver().state(open_id())) : std::nullopt; }
};
constexpr cs::GroupId gid = 1;

std::map<std::string, std::string> tree(const fl::filesystem& fs) {
	std::map<std::string, std::string> out;
	for (const auto& n : fs.list()) { out[n] = std::string(fs.view(n)); }
	return out;
}
bool names_state(const std::string& reason) { return reason.find("unsupported blob state: version 2") != std::string::npos; }

// The install transfer's frames and fetches, which repair_world does not carry.
struct transfers {
	world& w;
	struct frame {
		cs::NodeId from, to;
		std::string bytes;
	};
	struct fetch {
		cs::NodeId from, to;
		std::string name;
		sg::fetch_done done;
	};
	std::deque<frame> frames;
	std::deque<fetch> fetches;
	// Rewrites what the source answers for `name`, to forge a newer build's files.
	std::function<std::optional<std::string>(const std::string&, std::optional<std::string>)> tamper;

	void wire(replica& r) {
		const auto from = r.inc;
		r.p->lp->send_transfer = [this, from](cs::GroupId, cs::SendTransfer t) { frames.push_back({from, t.peer, std::move(t.frame)}); };
		r.p->lp->fetch = [this, from](cs::GroupId, cs::NodeId peer, std::string name, sg::fetch_done done) { fetches.push_back({from, peer, std::move(name), std::move(done)}); };
	}
	void step() {
		const auto k = w.pick(4);
		if (k == 0 && !frames.empty()) {
			auto f = std::move(frames.front());
			frames.pop_front();
			if (auto* to = w.find(gid, f.to); to && to->up()) {
				to->p->lp->driver().transfer(gid, f.from, std::move(f.bytes));
				to->run();
			}
			return;
		}
		if (k == 1 && !fetches.empty()) {
			auto f = std::move(fetches.front());
			fetches.pop_front();
			auto* source = static_cast<replica_t*>(w.find(gid, f.to));
			const bool reached = source && source->open();
			std::optional<std::string> bytes;
			if (reached) { bytes = source->g->serve(f.name); }
			if (tamper) { bytes = tamper(f.name, std::move(bytes)); }
			f.done(reached ? std::error_code{} : std::make_error_code(std::errc::connection_aborted), std::move(bytes));
			if (auto* r = w.find(gid, f.from)) { r->run(); }
			return;
		}
		w.step();
	}
};

template <class F>
bool run_until(transfers& t, F done, int steps = 400000) {
	for (int i = 0; i < steps && !done(); ++i) { t.step(); }
	return done();
}

bool write(transfers& t, replica_t& l, int from, int n) {
	for (int k = from; k < from + n; ++k) {
		auto s = start(l.p->loop_ref(), l.g->propose("P|k" + std::to_string(k) + "|value-" + std::to_string(k)));
		if (!run_until(t, [&] { return s->done; }, 40000) || s->error) { return check(false, "write " + std::to_string(k) + ": " + what(s->error)); }
	}
	return true;
}
bool checkpoint(transfers& t, replica_t& r) {
	auto k = start(r.p->loop_ref(), r.g->checkpoint());
	run_until(t, [&] { return k->done; }, 40000);
	return check(k->done && !k->error, "the checkpoint: " + what(k->error));
}

// One newer voter, a bundle with writes past it; returns it, or null on a failed setup.
replica_t* newer_leader(world& w, transfers& t) {
	w.found<replica_t>(gid, {{1, sp::role::voter}});
	auto& l = static_cast<replica_t&>(*w.find(gid, 1));
	l.app.writes = 2;
	t.wire(l);
	if (!check(w.settle(), "the group settles") || !write(t, l, 0, 6) || !checkpoint(t, l) || !write(t, l, 6, 4)) { return nullptr; }
	return &l;
}

void install(std::uint64_t seed) {
	context = "install, seed " + std::to_string(seed);
	world w(seed);
	transfers t{w};
	auto* l = newer_leader(w, t);
	if (!l) { return; }
	auto& j = w.join<replica_t>(gid, 2, 2);
	t.wire(j);
	if (!check(run_until(t, [&] { return j.open(); }, 40000), "the learner opens: " + what(j.p->opening->error))) { return; }
	const auto before = tree(j.dir_disk);
	auto next = l->state()->membership;
	next.members.push_back({2, 2, cs::MemberRole::Learner});
	next.next_incarnation = 3;
	auto placed = start(l->p->loop_ref(), l->p->lp->driver().change_membership(gid, next));
	(void)placed;
	l->run();
	run_until(t, [&] { return j.fenced(); });
	if (!j.fenced()) {
		std::fprintf(stderr, "learner applied %llu installs %llu, frames %zu fetches %zu\n", (unsigned long long)j.applied(), (unsigned long long)j.g->installs(), t.frames.size(), t.fetches.size());
		w.print();
	}
	check(j.fenced() && names_state(j.fence_reason()), "the learner fences naming the newer state: " + (j.fenced() ? j.fence_reason() : std::string("not fenced")));
	check(j.g->installs() == 0, "the learner activated no install");
	check(tree(j.dir_disk) == before, "the learner's directory is byte-identical: nothing staged");
}

void recovery(std::uint64_t seed) {
	context = "recovery, seed " + std::to_string(seed);
	world w(seed);
	transfers t{w};
	auto* r = newer_leader(w, t);
	if (!r) { return; }
	r->shut(false, 0);
	r->app.writes = 1;  // the rollback: an older build restarts on the newer one's checkpoint
	const auto dir = tree(r->dir_disk);
	r->boot(w.now, seed * 31 + 7, w.sender());
	t.wire(*r);
	run_until(t, [&] { return r->p->opening->done; }, 40000);
	const auto error = r->p->opening->done ? what(r->p->opening->error) : std::string("still opening");
	check(r->p->opening->done && r->p->opening->error && names_state(error), "the open refuses naming the newer state: " + error);
	check(tree(r->dir_disk) == dir, "the index and file set are byte-identical: the set not cut back to the bundle");
	fl::io io(r->dir_disk);
	check(!sg::marked_damaged(io), "the replica is not marked damaged");
}

std::map<std::string, std::string> without_turns(std::map<std::string, std::string> t) {
	for (auto it = t.begin(); it != t.end();) { it = it->first.find("-turns-") != std::string::npos ? t.erase(it) : std::next(it); }
	return t;
}

// A re-found by the newer build, then the older build's restart (refound_finish, then the target's
// open): refused naming the state, the index, set and journal byte-identical but for the turn log
// the new process writes, the marker kept, the target unfounded. The newer build then serves it.
void refound(std::uint64_t seed) {
	context = "refound, seed " + std::to_string(seed);
	world w(seed);
	transfers t{w};
	auto* r = newer_leader(w, t);
	if (!r) { return; }
	sg::refound_target target;
	{
		replica_t::group_type::config c;
		r->fill(c);
		target.id = 9;
		target.options = c.options;
		target.options.snapshots = cs::SnapshotLimits{1, 1 << 20, 2};
		target.options.configuration.cluster = cs::Identity{'N', 'C'};
		target.options.configuration.configuration = cs::Identity{'N', 'G', '9'};
		target.identity = j::Identity{'R', 'F', '9'};
	}
	auto s = start(r->p->loop_ref(), sg::refound(*r->g, target));
	r->run();
	run_until(t, [&] { return s->done; });
	if (!check(s->done && !s->error, "the newer build's re-found completes: " + (s->done ? what(s->error) : std::string("not done")))) { return; }
	const auto base = r->g->recovered();
	r->shut(false, 0);
	{
		fl::io io(r->dir_disk);
		if (!check(sg::read_marker(io).has_value(), "the marker is written")) { return; }
	}
	r->target = target;
	r->app.writes = 1;  // the rollback: an older build restarts on the newer one's marker
	const auto dir = tree(r->dir_disk), host = without_turns(tree(r->host_disk));
	r->boot(w.now, seed * 31 + 7, w.sender());
	t.wire(*r);
	run_until(t, [&] { return r->p->opening->done; }, 40000);
	const auto error = r->p->opening->done ? what(r->p->opening->error) : std::string("still opening");
	check(r->p->opening->done && r->p->opening->error && names_state(error), "the target's open refuses naming the newer state: " + error);
	check(tree(r->dir_disk) == dir, "the index and file set are byte-identical");
	check(without_turns(tree(r->host_disk)) == host, "the journal is byte-identical but for the new process's turn log: the target is unfounded");
	{
		fl::io io(r->dir_disk);
		check(sg::read_marker(io).has_value(), "the refused restart keeps the marker");
		check(!sg::marked_damaged(io), "the replica is not marked damaged");
	}
	r->shut(false, 0);
	r->app.writes = 2;
	r->boot(w.now, seed * 31 + 9, w.sender());
	t.wire(*r);
	run_until(t, [&] { return r->p->opening->done; }, 40000);
	if (!check(r->open(), "the newer build opens the target after the refusal: " + what(r->p->opening->error))) { return; }
	check(r->g->id() == target.id && r->g->identity() == target.identity, "the node serves the target");
	check(r->g->recovered().position >= base.position, "the target's base is the marker's");
	{
		fl::io io(r->dir_disk);
		check(!sg::read_marker(io).has_value(), "the marker is gone");
	}
	check(run_until(t, [&] { auto x = r->st(); return x && x->role == cs::Role::Leader; }), "the target leads");
}

// N1: a learner stages a newer build's checkpoint, its manifest log of a newer block version (the
// pin and the log's chunk forged to match): refused as unsupported, named; not a fence, no install,
// the staged bytes swept.
void stage(std::uint64_t seed) {
	context = "stage, seed " + std::to_string(seed);
	world w(seed);
	transfers t{w};
	w.found<replica_t>(gid, {{1, sp::role::voter}});
	auto& l = static_cast<replica_t&>(*w.find(gid, 1));
	t.wire(l);
	if (!check(w.settle(), "the group settles") || !write(t, l, 0, 6) || !checkpoint(t, l) || !write(t, l, 6, 4)) { return; }
	std::string forged_name, forged;
	t.tamper = [&](const std::string& name, std::optional<std::string> bytes) -> std::optional<std::string> {
		if (!bytes) { return bytes; }
		if (name.ends_with("/pin")) {
			auto pin = sg::decode_pin(*bytes);
			auto& file = pin.strata.front();  // the manifest log holding the generation
			forged_name = sg::chunk_name(pin.base.position, 's', 0, file.name);
			forged = l.g->serve(forged_name).value_or(std::string());
			if (!check(forged.size() == file.length && forged.size() > 64, "the log is one chunk: " + std::to_string(forged.size()))) { return bytes; }
			forged[7] = '2';  // STRLOG02, its header's CRC good: a newer build's block
			const auto header = kronuz::journal::framing::header_bytes(kronuz::journal::framing::no_manifest);
			std::string crc;
			kronuz::journal::put32(crc, ::kronuz::crc32c::crc32c(std::string_view(forged).substr(0, header - 4)));
			forged.replace(header - 4, 4, crc);
			file.crc = ::kronuz::crc32c::crc32c(forged);
			return sg::encode(pin);
		}
		return name == forged_name ? std::optional(forged) : bytes;
	};
	auto& j = w.join<replica_t>(gid, 2, 2);
	t.wire(j);
	if (!check(run_until(t, [&] { return j.open(); }, 40000), "the learner opens: " + what(j.p->opening->error))) { return; }
	auto next = l.state()->membership;
	next.members.push_back({2, 2, cs::MemberRole::Learner});
	next.next_incarnation = 3;
	auto placed = start(l.p->loop_ref(), l.p->lp->driver().change_membership(gid, next));
	(void)placed;
	l.run();
	run_until(t, [&] { return !j.g->stage_refusal().empty(); });
	const auto refusal = j.g->stage_refusal();
	check(refusal.find("version 2") != std::string::npos, "the stage is refused naming the newer log: " + (refusal.empty() ? std::string("no refusal") : refusal));
	check(!j.fenced(), "the learner is not fenced: a refusal the leader retries");
	check(j.g->installs() == 0, "the learner activated no install");
	for (const auto& n : j.dir_disk.list()) { check(!n.starts_with("is.") && !n.starts_with("ia.") && n != "ip", "nothing staged is kept: " + n); }
}

}  // namespace

int main(int argc, char** argv) {
	const std::string which = argc > 1 ? argv[1] : "install";
	const std::uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;
	if (which == "install") {
		install(seed);
	} else if (which == "recovery") {
		recovery(seed);
	} else if (which == "refound") {
		refound(seed);
	} else if (which == "stage") {
		stage(seed);
	} else {
		std::fprintf(stderr, "usage: compat_group_state_test install|recovery|refound|stage [seed]\n");
		return 2;
	}
	if (failures) { std::printf("FAIL: %d checks\n", failures); }
	std::printf("group state %s: %s\n", which.c_str(), failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
