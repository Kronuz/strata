// A placed proposal's quorum wait ends at its token (docs/mechanisms/group-propose-wait.md).
// Three voters (world.hh); the leader's followers are cut off, so no quorum answers and no new
// leader reaches it:
//   deadline: a quorum waiter registered at its placement answers task::cancelled when its
//   task::deadline fires, within one world step of it, and leaves waiters_.
//   early: a token requested between placement and registration (the STRATA_GROUP_TEST_HOOKS
//   `before_register` hook) answers task::cancelled at the registration, never linked.
//   late: the token fires, then the followers return and the entry commits in its own term; its
//   apply answers no one, the caller's answer stays task::cancelled, and every replica agrees.
//   read: read_applied's apply wait ends at its deadline the same way, and its quorum probe by
//   then (consensus refuses it NotLeader at the step-down, or the deadline cancels it).
// `group_propose_token_test [deadline|early|late|read]`, all with no argument.
#define STRATA_GROUP_TEST_HOOKS
#include "world.hh"

#include <chrono>
#include <cstdio>
#include <iostream>
#include <optional>
#include <string>

namespace {

using namespace group_test;

using clock_type = task::inline_scheduler::clock;
constexpr std::uint64_t bound = 200 * ms;  // the token's deadline, past the placement

bool is_cancelled(std::exception_ptr e) {
	try {
		if (e) { std::rethrow_exception(e); }
	} catch (const task::cancelled&) {
		return true;
	} catch (...) {}
	return false;
}
bool is_not_leader(std::exception_ptr e) {
	try {
		if (e) { std::rethrow_exception(e); }
	} catch (const cs::rejected& x) {
		return x.reason == cs::RejectReason::NotLeader;
	} catch (...) {}
	return false;
}
std::string answer_of(bool done, std::exception_ptr e) { return done ? what(e) : std::string("unanswered"); }

clock_type::time_point after(node& x, std::uint64_t ns) { return clock_type::time_point(std::chrono::nanoseconds(x.p->loop_s.now() + ns)); }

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

// A settled cluster whose leader `l` has both followers cut off.
struct run_case {
	world w;
	node* l = nullptr;
	explicit run_case(std::uint64_t seed) : w(3, seed) {
		if (!check(w.settle(), "the cluster settles")) { return; }
		l = w.leader();
		if (!check(l, "a leader")) { return; }
		for (auto& [id, x] : w.nodes) {
			if (x.get() != l) { w.isolated.insert(id); }
		}
	}
	// Steps until `placed` is set (the leader's own log holds the entry), at most `n` steps.
	bool place(const std::optional<cs::Placement>& placed, int n = 40000) {
		for (int i = 0; i < n && !placed; ++i) { w.step(); }
		return bool(placed);
	}
};

constexpr std::uint64_t seed = 21;

void deadline() {
	context = "deadline";
	run_case r(seed);
	if (!r.l) { return; }
	auto& l = *r.l;
	// The deadline bounds the whole call, as a host's turn bound does; placement takes a few steps.
	task::deadline<task::inline_scheduler> d(l.p->loop_s, after(l, bound));
	const std::uint64_t at = l.p->loop_s.now() + bound;
	std::optional<cs::Placement> placed;
	auto s = start(l.p->loop_ref(), l.p->g->propose("P|c|cut", sg::ack::quorum, d.token(), [&](cs::Placement p) { placed = p; }));
	l.run();
	if (!check(r.place(placed) && !s->done && l.p->loop_s.now() < at, "the leader places the write before its deadline, unanswered: " + answer_of(s->done, s->error))) { return; }
	if (!check(l.p->g->proposals_waiting() == 1, "the quorum waiter is registered")) { return; }
	std::uint64_t answered = 0;
	for (int i = 0; i < 400000 && !s->done; ++i) {
		r.w.step();
		if (s->done) { answered = l.p->loop_s.now(); }
	}
	check(s->done && is_cancelled(s->error), "the placed wait answers task::cancelled at its deadline: " + answer_of(s->done, s->error));
	check(d.expired(), "the deadline fired");
	check(!s->done || (answered >= at && answered <= at + 5 * ms), "answered within one step of the deadline: at " + std::to_string(answered) + ", deadline " + std::to_string(at));
	check(l.p->g->proposals_waiting() == 0, "waiters_ holds no proposal");
	check(l.applied() < placed->index, "nothing applied the placement: applied " + std::to_string(l.applied()) + ", placed " + std::to_string(placed->index));
}

void early() {
	context = "early";
	run_case r(seed);
	if (!r.l) { return; }
	auto& l = *r.l;
	gate g;
	sg::before_register = [&g] { return pass(g); };
	task::cancel_source source;
	std::optional<cs::Placement> placed;
	auto s = start(l.p->loop_ref(), l.p->g->propose("P|c|early", sg::ack::quorum, source.token(), [&](cs::Placement p) { placed = p; }));
	l.run();
	for (int i = 0; i < 40000 && !g.parked(); ++i) { r.w.step(); }
	if (check(placed && g.parked() && !s->done, "the leader places the write, held before its registration")) {
		source.request();
		g.release();
		l.run();
		check(s->done && is_cancelled(s->error), "the registration after the request answers task::cancelled: " + answer_of(s->done, s->error));
		check(l.p->g->proposals_waiting() == 0, "waiters_ holds no proposal");
	}
	g.release();
	l.run();
	sg::before_register = nullptr;
}

void late() {
	context = "late";
	run_case r(seed);
	if (!r.l) { return; }
	auto& l = *r.l;
	const auto term = l.p->lp->driver().state(gid)->term;
	task::cancel_source source;
	std::optional<cs::Placement> placed;
	const std::string command = "P|c|late";
	auto s = start(l.p->loop_ref(), l.p->g->propose(command, sg::ack::quorum, source.token(), [&](cs::Placement p) { placed = p; }));
	l.run();
	if (!check(r.place(placed) && !s->done && l.p->g->proposals_waiting() == 1, "the leader places the write, registered and unanswered")) { return; }
	source.request();
	l.run();
	if (!check(s->done && is_cancelled(s->error), "the request answers task::cancelled: " + answer_of(s->done, s->error))) { return; }
	check(l.p->g->proposals_waiting() == 0, "waiters_ holds no proposal");
	// The followers return before an election: the entry commits in its own term and applies.
	if (!check(r.w.settle(), "the cluster settles once healed")) { return; }
	check(l.p->lp->driver().state(gid)->term == term, "the leader kept its term");
	check(l.log.count(placed->index) && l.log.at(placed->index).term == placed->term && l.log.at(placed->index).command == command,
		"the abandoned entry committed and applied at its placement " + std::to_string(placed->index));
	check(s->done && is_cancelled(s->error) && !s->value, "the late apply answered no one: the caller's answer stays task::cancelled");
	for (auto& [id, x] : r.w.nodes) { check(x->p->g->proposals_waiting() == 0, "node " + std::to_string(id) + "'s waiters_ holds no proposal"); }
	same_digests(r.w);
	// The group goes on: a later write answers its verdict.
	std::optional<cs::Placement> next;
	auto t = start(l.p->loop_ref(), l.p->g->propose("P|d|after", sg::ack::quorum, {}, [&](cs::Placement p) { next = p; }));
	l.run();
	for (int i = 0; i < 40000 && !t->done; ++i) { r.w.step(); }
	check(t->done && !t->error && t->value && t->value->applied && next && next->index > placed->index, "a later write answers its verdict: " + answer_of(t->done, t->error));
}

task::task<void> apply_wait(group_type& g, cs::Index at, task::cancel_token token) { co_await g.wait_applied(at, std::move(token)); }

void read() {
	context = "read";
	run_case r(seed);
	if (!r.l) { return; }
	auto& l = *r.l;
	// read_applied's quorum probe: no follower confirms the read index, so consensus refuses it
	// NotLeader at its step-down or the deadline cancels it, whichever comes first.
	const std::uint64_t at = l.p->loop_s.now() + bound;
	task::deadline<task::inline_scheduler> probe(l.p->loop_s, after(l, bound));
	auto q = start(l.p->loop_ref(), l.p->g->read_applied([](blob::index_type&) { return true; }, probe.token()));
	l.run();
	for (int i = 0; i < 400000 && !q->done; ++i) { r.w.step(); }
	check(q->done && (is_cancelled(q->error) || is_not_leader(q->error)) && l.p->loop_s.now() <= at + 5 * ms,
		"read_applied answers task::cancelled or NotLeader by its deadline: " + answer_of(q->done, q->error));
	// Its apply wait: parked past applied, where no entry comes.
	task::deadline<task::inline_scheduler> wait(l.p->loop_s, after(l, bound));
	auto a = start(l.p->loop_ref(), apply_wait(*l.p->g, l.applied() + 1, wait.token()));
	l.run();
	if (!check(!a->done && l.p->g->reads_waiting() == 1, "the apply wait parks in readers_")) { return; }
	for (int i = 0; i < 400000 && !a->done; ++i) { r.w.step(); }
	check(a->done && is_cancelled(a->error) && wait.expired(), "the apply wait answers task::cancelled at its deadline: " + answer_of(a->done, a->error));
	check(l.p->g->reads_waiting() == 0, "readers_ holds no wait");
}

}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "";
	if (only.empty() || only == "deadline") { deadline(); }
	if (only.empty() || only == "early") { early(); }
	if (only.empty() || only == "late") { late(); }
	if (only.empty() || only == "read") { read(); }
	std::printf("propose_token: %s\n", failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
