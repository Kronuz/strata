// An install's activation answers every waiter its image covers (quest adopt-answers-waiters;
// docs/mechanisms/install-activation.md, "Waiters the image covers"). Three voters (world.hh): the
// leader is cut off holding a waiter at its own placement, the others lead, commit and checkpoint
// past it, and once healed the cut-off replica installs their image at P_b >= the placement and
// never applies that entry. At the activation's own step, before any later entry applies:
//   quorum: a quorum waiter registered at the placement answers kronuz::consensus::compacted.
//   reader: an apply wait parked at the placement's index resumes, applied at P_b.
//   unregistered: a proposal placed but held before its waiter registers (the
//   STRATA_GROUP_TEST_HOOKS `before_register` hook) answers compacted at its registration.
// `group_adopt_waiters_test [quorum|reader|unregistered]`, all with no argument.
#define STRATA_GROUP_TEST_HOOKS
#include "world.hh"

#include <cstdio>
#include <iostream>
#include <optional>
#include <string>

namespace {

using namespace group_test;

bool is_compacted(std::exception_ptr e) {
	try {
		if (e) { std::rethrow_exception(e); }
	} catch (const cs::compacted&) {
		return true;
	} catch (...) {}
	return false;
}

// Held shut until the test opens it: `before_register` parks the first proposal here.
struct gate {
	bool armed = true, open = false;
	std::coroutine_handle<> handle;
	task::scheduler_ref home;
	bool await_ready() const noexcept { return open; }
	void await_suspend(std::coroutine_handle<> h) {
		handle = h;
		home = task::current();
	}
	void await_resume() const noexcept {}
	bool parked() const { return bool(handle); }
	void release() {
		open = true;
		if (handle) { home.post(std::exchange(handle, {})); }
	}
};
task::task<void> pass(gate& g) {
	if (std::exchange(g.armed, false)) { co_await g; }
}

task::task<void> apply_wait(group_type& g, cs::Index at) { co_await g.wait_applied(at, {}); }

// The waiter's state at one instant: done, and its error.
using probe = std::function<std::pair<bool, std::exception_ptr>()>;

// One run: the leader `l` cut off, `hold` gives it its waiter (placed at `placed`, from l's own
// log); another replica leads in a later term, commits two writes, and every replica but `l`
// checkpoints past `l`'s log, so whichever leads has none for it. Healed, `l` installs their image.
// `answered` judges the waiter at the activation's step, before `l` applies anything past P_b,
// and once the cluster settles.
struct run_case {
	world w;
	node* l = nullptr;
	cs::Term term = 0;
	explicit run_case(std::uint64_t seed) : w(3, seed) {
		if (!check(w.settle(), "the cluster settles")) { return; }
		l = w.leader();
		if (!check(l, "a leader")) { return; }
		term = l->p->lp->driver().state(gid)->term;
		w.isolated.insert(l->id);
	}
	bool write(node& at, const std::string& c) {
		auto s = start(at.p->loop_ref(), at.p->g->propose(c));
		at.run();
		for (int i = 0; i < 40000 && !s->done; ++i) { w.step(); }
		return check(s->done && !s->error, "a write at node " + std::to_string(at.id) + ": " + what(s->error));
	}
	// After the waiter is in place at `placed` (l's log), unanswered.
	void go_on(cs::Index placed, const probe& answered, const std::function<void()>& at_activation = {}) {
		node* next = nullptr;
		for (int i = 0; i < 40000 && !next; ++i) {
			w.step();
			next = leader_above(w, term, l);
		}
		if (!check(next, "another replica leads once the leader is cut off")) { return; }
		if (!write(*next, "P|a|one") || !write(*next, "P|b|two")) { return; }
		cs::Index base = ~cs::Index(0);
		for (auto& [id, x] : w.nodes) {
			if (x.get() == l) { continue; }
			auto k = start(x->p->loop_ref(), x->p->g->checkpoint());
			for (int i = 0; i < 40000 && !k->done; ++i) { w.step(); }
			if (!check(k->done && !k->error && k->value, "node " + std::to_string(id) + "'s checkpoint: " + what(k->error))) { return; }
			base = std::min(base, k->value->through);
		}
		if (!check(l->applied() < placed && placed <= base, "the checkpoints pass the placement " + std::to_string(placed) + ": cut-off applied " + std::to_string(l->applied()) + ", base " + std::to_string(base))) {
			return;
		}
		if (!check(!answered().first, "the waiter is unanswered while cut off")) { return; }
		w.isolated.clear();
		for (int i = 0; i < 400000 && l->p->g->installs() == 0; ++i) { w.step(); }
		if (!check(l->p->g->installs() == 1, "the cut-off replica installs the image")) { return; }
		const auto at = l->p->g->installed_at();
		l->run();
		check(at >= placed, "the image covers the placement: P_b " + std::to_string(at) + ", placed " + std::to_string(placed));
		check(l->applied() == at, "the activation's step applied nothing past P_b: applied " + std::to_string(l->applied()) + ", P_b " + std::to_string(at));
		if (at_activation) {
			at_activation();
			l->run();
		}
		check(answered().first, "the activation answers the waiter it covers");
		if (!check(w.settle(), "the cluster settles after the install")) { return; }
		check(answered().first, "the waiter is answered once settled");
		same_digests(w);
	}
};

constexpr std::uint64_t seed = 21;

void quorum() {
	context = "quorum";
	run_case r(seed);
	if (!r.l) { return; }
	auto& l = *r.l;
	std::optional<cs::Placement> placed;
	auto s = start(l.p->loop_ref(), l.p->g->propose("P|c|deposed", sg::ack::quorum, {}, [&](cs::Placement p) { placed = p; }));
	l.run();
	for (int i = 0; i < 40000 && !placed; ++i) { r.w.step(); }
	if (!check(placed && !s->done, "the cut-off leader places the write, unanswered: " + what(s->error))) { return; }
	r.go_on(placed->index, [&] { return std::pair{s->done, s->error}; });
	check(s->done && is_compacted(s->error), "the quorum waiter answers compacted: " + (s->done ? what(s->error) : std::string("unanswered")));
}

void reader() {
	context = "reader";
	run_case r(seed);
	if (!r.l) { return; }
	auto& l = *r.l;
	const auto at = l.applied() + 1;
	auto a = start(l.p->loop_ref(), apply_wait(*l.p->g, at));
	l.run();
	if (!check(!a->done && l.p->g->reads_waiting() == 1, "the apply wait parks in readers_")) { return; }
	r.go_on(at, [&] { return std::pair{a->done, a->error}; });
	check(a->done && !a->error, "the apply wait resumes applied: " + (a->done ? what(a->error) : std::string("parked")));
	check(l.p->g->reads_waiting() == 0, "readers_ holds no wait");
}

void unregistered() {
	context = "unregistered";
	run_case r(seed);
	if (!r.l) { return; }
	auto& l = *r.l;
	gate g;
	sg::before_register = [&g] { return pass(g); };
	std::optional<cs::Placement> placed;
	auto s = start(l.p->loop_ref(), l.p->g->propose("P|c|deposed", sg::ack::quorum, {}, [&](cs::Placement p) { placed = p; }));
	l.run();
	for (int i = 0; i < 40000 && !g.parked(); ++i) { r.w.step(); }
	if (check(placed && g.parked() && !s->done, "the cut-off leader places the write, held before its registration")) {
		r.go_on(placed->index, [&] { return std::pair{s->done, s->error}; }, [&] { g.release(); });
		check(s->done && is_compacted(s->error), "the late registration answers compacted: " + (s->done ? what(s->error) : std::string("unanswered")));
	}
	g.release();
	l.run();
	sg::before_register = nullptr;
}

}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "";
	if (only.empty() || only == "quorum") { quorum(); }
	if (only.empty() || only == "reader") { reader(); }
	if (only.empty() || only == "unregistered") { unregistered(); }
	std::printf("adopt_waiters: %s\n", failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
