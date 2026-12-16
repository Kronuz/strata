// F2 (docs/mechanisms/compatibility.md): a bundle's application state is judged with the bundle,
// before anything is staged, activated or recovered. A newer build (state version 2) leads a
// group; an older build (reads 1 only) refuses its state naming it unsupported, and its directory
// stays byte-identical:
//   install    a learner given the newer leader's bundle fences at validate, nothing staged;
//   recovery   a rollback restart on the newer build's checkpoint fails its open, the file set
//              not cut back to the bundle's lengths.
// `compat_group_state_test install|recovery [seed]`.
#include "../placement/repair_world.hh"

#include <cstdio>
#include <cstdlib>
#include <deque>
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

	void open_group(std::uint64_t) override {
		group_type::config c;
		fill(c);
		c.options.snapshots = cs::SnapshotLimits{1, 1 << 20, 2};
		g.emplace(*p->lp, std::move(c), std::make_unique<fl::io>(dir_disk), storage, {'g', char('0' + gid), char('0' + inc)}, app, task::scheduler_ref::of(p->chore_s));
		p->opening = start(p->loop_ref(), g->open());
	}
	void fence_group() override { g->fenced("the process stopped"); }
	void drop_group() override { g.reset(); }
	cs::Index applied() const override { return g ? g->applied() : 0; }
	bool fenced() const override { return g && g->fenced(); }
	std::string fence_reason() const override { return g ? g->fence_reason() : std::string(); }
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

}  // namespace

int main(int argc, char** argv) {
	const std::string which = argc > 1 ? argv[1] : "install";
	const std::uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;
	if (which == "install") {
		install(seed);
	} else if (which == "recovery") {
		recovery(seed);
	} else {
		std::fprintf(stderr, "usage: compat_group_state_test install|recovery [seed]\n");
		return 2;
	}
	if (failures) { std::printf("FAIL: %d checks\n", failures); }
	std::printf("group state %s: %s\n", which.c_str(), failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
