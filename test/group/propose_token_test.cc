// A placed proposal's quorum wait ends at its token (docs/mechanisms/group-propose-wait.md).
// Three voters (world.hh); the leader's followers are cut off, so no quorum answers and no new
// leader reaches it:
//   deadline: a quorum waiter registered at its placement answers task::cancelled when its
//   task::deadline fires, within one world step of it, and leaves waiters_.
//   early: a token requested between placement and registration (the STRATA_GROUP_TEST_HOOKS
//   `before_register` hook) answers task::cancelled at the registration, never linked.
//   suspend: a token requested inside await_suspend, past await_ready's check and before the
//   cancel callback registers (`before_cancel_callback`): the callback finds nothing linked, so
//   await_suspend's own check answers task::cancelled, never linked.
//   late: the token fires, then the followers return and the entry commits in its own term; its
//   apply answers no one, the caller's answer stays task::cancelled, and every replica agrees.
//   read: read_applied's apply wait ends at its deadline the same way, and its quorum probe by
//   then (consensus refuses it NotLeader at the step-down, or the deadline cancels it).
//   race [rounds]: a lone voter on real threads (loop and chore), each round's apply held inside
//   its entry, as group_lifetime's read-race: a cancel on another thread races the apply's answer
//   and the registration; the write answers once, and the entry applies.
// `group_propose_token_test [deadline|early|suspend|late|read|race [rounds]]`, all with no argument.
#define STRATA_GROUP_TEST_HOOKS
#include "world.hh"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <typeindex>
#include <typeinfo>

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

void suspend() {
	context = "suspend";
	run_case r(seed);
	if (!r.l) { return; }
	auto& l = *r.l;
	task::cancel_source source;
	sg::before_cancel_callback = [&source] { source.request(); };
	std::optional<cs::Placement> placed;
	auto s = start(l.p->loop_ref(), l.p->g->propose("P|c|suspend", sg::ack::quorum, source.token(), [&](cs::Placement p) { placed = p; }));
	l.run();
	// No quorum and no new leader: only the token answers it.
	for (int i = 0; i < 40000 && !s->done; ++i) { r.w.step(); }
	sg::before_cancel_callback = nullptr;
	check(placed && source.token().requested(), "the leader places the write, its token requested inside await_suspend");
	check(s->done && is_cancelled(s->error), "await_suspend sees the request its callback missed: " + answer_of(s->done, s->error));
	check(l.p->g->proposals_waiting() == 0, "waiters_ holds no proposal");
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

// --- race: threads -------------------------------------------------------------------------

namespace threads {

// A call's failure as plain values, taken on the thread that ran the call: the caller shares no
// exception object with the loop thread.
struct failure {
	std::type_index type;
	std::string what;
};
failure caught() {
	try {
		throw;
	} catch (const std::exception& x) {
		return {typeid(x), x.what()};
	} catch (...) {
		return {typeid(void), "unknown"};
	}
}
template <class T>
struct started {
	std::atomic<bool> done{false};
	std::optional<failure> error;
	std::optional<T> value;
};
template <class T>
std::shared_ptr<started<T>> start(task::scheduler_ref on, task::task<T> work) {
	auto s = std::make_shared<started<T>>();
	auto run = [](task::task<T> w, std::shared_ptr<started<T>> to) -> task::task<void> {
		{
			auto call = std::move(w);
			try {
				to->value.emplace(co_await std::move(call));
			} catch (...) {
				to->error = caught();
			}
		}
		to->done.store(true, std::memory_order_release);
	};
	task::spawn(on, run(std::move(work), s), [](std::exception_ptr) {});
	return s;
}
std::shared_ptr<started<bool>> start(task::scheduler_ref on, task::task<void> work) {
	auto wrap = [](task::task<void> w) -> task::task<bool> {
		co_await std::move(w);
		co_return true;
	};
	return start(on, wrap(std::move(work)));
}
std::string what(const std::optional<failure>& e) { return e ? e->what : "no error"; }

// A blocking_scheduler driven on its own thread until ended.
struct driven {
	task::blocking_scheduler s;
	std::atomic<bool> quit{false};
	std::thread t;
	void begin() {
		t = std::thread([this] { s.drive([this] { return quit.load(); }, [] { return true; }); });
	}
	void wake() { s.post_call([](void*) {}, nullptr); }
	void end() {
		quit.store(true);
		wake();
		if (t.joinable()) { t.join(); }
	}
	task::scheduler_ref ref() { return task::scheduler_ref::of(s); }
};

bool until(const std::function<bool()>& done, double seconds = 10) {
	const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
	while (!done()) {
		if (std::chrono::steady_clock::now() > end) { return false; }
		std::this_thread::sleep_for(std::chrono::microseconds(200));
	}
	return true;
}
void spin_for(std::chrono::microseconds d) {
	const auto end = std::chrono::steady_clock::now() + d;
	while (std::chrono::steady_clock::now() < end) {}
}

}  // namespace threads

// Each round holds the apply of its own entry, then by `round % 4`: 0 cancels, then releases;
// 1 releases, waits for the apply, then cancels; 2 releases and cancels from two threads at once,
// the cancel after a delay that varies by round so either may win; 3 cancels from another thread
// the moment the entry is placed, racing the registration, then releases. The write ends once,
// with its verdict or task::cancelled (always task::cancelled when the cancel came first), no
// waiter is left, and the entry applies either way.
void race(int rounds) {
	context = "race";
	fl::filesystem host_disk, dir;
	strata::byte_budget budget{std::uint64_t(1) << 30};
	blob::app app;
	std::atomic<std::uint64_t> entered{0}, released{0}, held_at{0};
	app.before_write = [&](const sg::entry& e) {
		if (e.command.rfind("P|h|", 0) != 0) { return; }
		held_at.store(e.index);
		const auto n = entered.fetch_add(1) + 1;
		while (released.load() < n) { std::this_thread::yield(); }
	};
	threads::driven loop_t, chore;
	j::InlineCompletion inline_io;
	auto host = std::make_unique<j::Host>(std::make_shared<group_test::host_io>(host_disk), j::Identity{'H', 'P', 'R'}, j::HostOptions{1, turn_options});
	auto lp = std::make_unique<sg::loop>(loop_t.ref(), j::completion_ref::of(inline_io), *host, 0, 3);
	task::cancel_source stop;
	std::atomic<bool> turns_done{false}, driver_done{false};
	task::spawn(loop_t.ref(), host->driver(0).run(j::completion_ref::of(inline_io), stop.token()), [&](std::exception_ptr) { turns_done.store(true); });
	task::spawn(loop_t.ref(), lp->run(stop.token()), [&](std::exception_ptr) { driver_done.store(true); });
	group_test::borrowed<group_type> g;
	g.emplace(*lp, config(1, 1, budget), std::make_unique<fl::io>(dir), budget, std::array<char, 16>{'r', 'a', 'c', 'e'}, app, chore.ref());
	loop_t.begin();
	chore.begin();
	const auto L = loop_t.ref();
	auto o = threads::start(L, g->open());
	check(threads::until([&] { return o->done.load(); }) && !o->error, "the group opens: " + threads::what(o->error));

	int answered = 0, cancelled = 0, bad = 0, raced_registration = 0, tie_applied = 0, tie_cancelled = 0;
	for (int i = 0; i < rounds && !o->error && bad == 0; ++i) {
		const auto n = std::uint64_t(i) + 1;
		const auto round = "round " + std::to_string(i) + ": ";
		task::cancel_source c;
		std::atomic<std::uint64_t> placed_at{0};
		auto wr = threads::start(L, g->propose("P|h|" + std::to_string(i), sg::ack::quorum, c.token(), [&placed_at](cs::Placement p) { placed_at.store(p.index); }));
		const int mode = i % 4;
		if (mode == 3) {
			std::thread t([&] {
				while (placed_at.load() == 0) {}
				c.request();
			});
			t.join();
			raced_registration += g->proposals_waiting() == 0 && !wr->done.load();
		} else if (!check(threads::until([&] { return g->proposals_waiting() == 1 || wr->done.load(); }) && g->proposals_waiting() == 1, round + "the quorum waiter links")) {
			++bad;
		}
		if (!check(threads::until([&] { return entered.load() == n; }), round + "the apply reaches its held entry")) { ++bad; }
		switch (mode) {
		case 0:
		case 3:
			c.request();
			released.store(n);
			break;
		case 1:
			released.store(n);
			threads::until([&] { return g->applied() >= held_at.load(); });
			c.request();
			break;
		default: {
			const auto delay = std::chrono::microseconds((i / 4) % 10 * 100);
			std::atomic<bool> go{false};
			std::thread t([&] {
				while (!go.load()) {}
				threads::spin_for(delay);
				c.request();
			});
			go.store(true);
			released.store(n);
			t.join();
		}
		}
		if (!check(threads::until([&] { return wr->done.load(); }), round + "the write ends")) {
			released.store(~std::uint64_t(0));
			++bad;
			break;
		}
		const bool verdict = !wr->error && wr->value && wr->value->applied && wr->value->applied->result == strata::verdict::accepted;
		const bool cancel = wr->error && wr->error->type == typeid(task::cancelled);
		if (!check(verdict || cancel, round + "the write ends with its verdict or task::cancelled: " + threads::what(wr->error))) { ++bad; }
		if ((mode == 0 || mode == 3) && !check(cancel, round + "cancelled before the apply, the write answers task::cancelled")) { ++bad; }
		if (!check(threads::until([&] { return g->applied() >= placed_at.load(); }), round + "the entry applies either way")) { ++bad; }
		if (!check(g->proposals_waiting() == 0, round + "no waiter left")) { ++bad; }
		answered += verdict;
		cancelled += cancel;
		if (mode == 2) {
			tie_applied += verdict;
			tie_cancelled += cancel;
		}
		if (i % 20 == 19) {
			auto k = threads::start(L, g->checkpoint());
			if (!check(threads::until([&] { return k->done.load(); }) && !k->error, round + "the checkpoint: " + threads::what(k->error))) { ++bad; }
		}
	}
	std::printf("race: %d rounds, %d answered by apply, %d cancelled, %d cancels before the link; at once: %d applied, %d cancelled\n", answered + cancelled, answered, cancelled, raced_registration, tie_applied, tie_cancelled);
	check(answered + cancelled == rounds, "every round ends with one outcome");
	released.store(~std::uint64_t(0));

	auto cl = threads::start(L, g->close());
	check(threads::until([&] { return cl->done.load(); }) && !cl->error, "the group closes: " + threads::what(cl->error));
	stop.request(task::cancel_reason::shutdown);
	loop_t.wake();
	check(threads::until([&] { return turns_done && driver_done; }), "the loop stops");
	loop_t.end();
	chore.end();
	g.reset();
	lp.reset();
	host.reset();
}

}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "";
	if (only.empty() || only == "deadline") { deadline(); }
	if (only.empty() || only == "early") { early(); }
	if (only.empty() || only == "suspend") { suspend(); }
	if (only.empty() || only == "late") { late(); }
	if (only.empty() || only == "read") { read(); }
	if (only.empty() || only == "race") { race(argc > 2 ? std::atoi(argv[2]) : 400); }
	std::printf("propose_token: %s\n", failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
