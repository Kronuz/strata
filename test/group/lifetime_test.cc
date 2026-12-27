// strata::group's apply off the loop and its calls against apply (quest group-core A5, A10).
//
// held: two lone voters on one loop, each with its own chore, on threads (the loop and each
// chore a blocking_scheduler on its own thread). Group A's apply blocks inside an entry, at its
// strata write; group B on the same loop still proposes, commits, applies, answers `quorum`,
// reads and checkpoints, and A answers once released. Meanwhile the host sees A's applied
// position below the held entry: it is published only after strata's write (A4). Then B takes a burst of writes while read_applied, checkpoints and
// loop-side observers run against its apply, so TSan sees every crossing of loop and chore.
//
// points: one lone voter on inline schedulers, its journal IO held so each completion is an event.
// Writes start at once; at every event k of that run, one call starts: a checkpoint (capture
// against apply), a close (against Committed ranges still arriving), or read_applied (against
// apply). Oracle: the capture's bundle equals a replay through its P_b; a close ends with its
// last bundle at applied, which a restarted process recovers from alone, every acknowledged entry
// with it; a read sees exactly a replay through the applied position it ran at, at or past the
// commit index when it started. Late calls: a close at every event k, and a checkpoint and a
// read at each event after it until one past the close's end; each answers a value or `closed`,
// and `closed` once the close finished.
//
// reopen: a lone voter closed and reopened in the same process, then after a restart. A closed
// group is closed in the host's table with no live turn-log record (A5); reopened with its close's
// closed state it resumes its term, no election, and with `reopen-turn` a reopen and the write
// issued with it share one turn: as many barriers as a write to an open group (A7).
//
// failed-open: a reopen over a lost directory fails closed (P_b > P_H), closes its row and leaves
// the loop's table; the same process then reopens the group over its directory and reads every
// acknowledged entry.
// bounded: a damaged turn log leaves the group bounded; its open loses it and fails closed.
//
// follower-read-cancel: three voters (world.hh), a follower's apply stalled on no_space behind
// the leader's write. Its read_applied waits there and its token ends it with task::cancelled,
// `fn` never run; then the apply wait alone (`wait_applied`, the test hook) parks in readers_
// past the follower's applied index, and its token ends it the same way, readers_ empty.
// read-race [rounds]: a lone voter on threads, its apply held inside an entry under a parked
// apply wait; each round cancels the wait before the apply's release, after it, or at once from
// two threads, and the wait resumes once, applied or task::cancelled, leaving no waiter behind.
// read-registration, read-refusal: the claim at the two ends. A token already requested ends the
// apply wait at once with task::cancelled, never parked; a fence that refuses a parked wait is its
// claim, so a token requested before the resume runs leaves the wait's cs::fenced alone.
// `group_lifetime_test [held|points|reopen|reopen-turn|failed-open|bounded|bounded-witness|
// follower-read-cancel|read-registration|read-refusal|read-race [rounds]]`.
#define STRATA_GROUP_TEST_HOOKS
#include "blob_app.hh"
#include "group_catalog_borrow.hh"
#include "host_io.hh"
#include "oracle.hh"
#include "world.hh"

#include "faultlab/faultfs.h"
#include "strata/group/witness.hh"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <typeindex>
#include <typeinfo>
#include <vector>

namespace {

namespace cs = kronuz::consensus;
namespace j = kronuz::journal;
namespace fl = kronuz::faultlab;
namespace sg = strata::group;
using group_test::group_type;
using group_test::replay;

int failures = 0;  // the main thread's
std::string context;
bool check(bool ok, const std::string& what) {
	if (!ok && ++failures <= 30) { std::cerr << "FAIL [" << context << "]: " << what << '\n'; }
	return ok;
}

const j::TurnLogOptions turn_options{16 * 1024, 1024, 1, 4, 4096};
const j::AdmissionLimits admission{{256u << 20, 8192}, {256 * 1024, 3}, {64u << 20, 4}, 32, 3};

std::array<char, 16> uuid(cs::GroupId id) { return {'l', 'i', 'f', 'e', char('0' + id)}; }

group_type::config config(cs::GroupId id, strata::byte_budget& storage) {
	group_type::config c;
	c.id = id;
	c.options.configuration.local = 1;
	c.options.configuration.voters = {1};
	c.options.configuration.cluster[0] = 'C';
	c.options.configuration.configuration[0] = 'G';
	c.options.admission = admission;
	c.options.limits.command_bytes = 4096;
	c.options.limits.rpc_bytes = 8192;  // a batch fits one 16 KiB turn-log segment (DRIVER.md)
	c.options.limits.log_bytes = 64 * 1024;
	c.options.limits.log_entries = 64;
	c.options.limits.control_entries = 4;
	c.options.limits.rpc_entries = 8;
	c.options.timing = cs::Timing{20, 40, 100, 200, 60000};
	c.options.scheduling = cs::WorkerLimits{16, 128};
	c.identity = j::Identity{'L', 'T', char('0' + id)};
	return c;
}

// A call's failure as plain values, taken on the thread that ran the call.
struct failure {
	std::type_index type;
	std::string what;
};
// The exception being handled, as a failure; called only inside a handler.
failure caught() {
	try {
		throw;
	} catch (const std::exception& x) {
		return {typeid(x), x.what()};
	} catch (...) {
		return {typeid(void), "unknown"};
	}
}
// A call's result, written where it finishes, read once `done` is. The caller shares no exception
// object with the driver: the driver turns a failure into values and destroys the call's frames,
// and every exception they hold, before it sets `done`.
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
std::string what(const std::optional<failure>& e) { return e ? e->what : "no error"; }
std::shared_ptr<started<bool>> start(task::scheduler_ref on, task::task<void> work) {
	auto wrap = [](task::task<void> w) -> task::task<bool> {
		co_await std::move(w);
		co_return true;
	};
	return start(on, wrap(std::move(work)));
}

// --- held: threads ------------------------------------------------------------------------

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
template <class T>
bool all_done(const std::vector<std::shared_ptr<started<T>>>& xs) {
	for (const auto& x : xs) {
		if (!x->done.load(std::memory_order_acquire)) { return false; }
	}
	return true;
}

void held() {
	context = "held";
	fl::filesystem host_disk, dir_a, dir_b;
	strata::byte_budget budget_a{std::uint64_t(1) << 30}, budget_b{std::uint64_t(1) << 30};
	blob::app app_a, app_b;
	// A's apply blocks inside its "P|held|x" entry, past its file effects at its strata write,
	// until released.
	std::atomic<bool> a_inside{false}, a_release{false};
	std::atomic<std::uint64_t> held_at{0};
	app_a.before_write = [&](const sg::entry& e) {
		if (e.command != "P|held|x" || a_release.load()) { return; }
		held_at.store(e.index);
		a_inside.store(true);
		while (!a_release.load()) { std::this_thread::sleep_for(std::chrono::microseconds(200)); }
	};

	driven loop_t, chore_a, chore_b;
	j::InlineCompletion inline_io;
	auto host = std::make_unique<j::Host>(std::make_shared<group_test::host_io>(host_disk), j::Identity{'H', 'L', 'D'}, j::HostOptions{1, turn_options});
	auto lp = std::make_unique<sg::loop>(loop_t.ref(), j::completion_ref::of(inline_io), *host, 0, 3);
	task::cancel_source stop;
	std::atomic<bool> turns_done{false}, driver_done{false};
	task::spawn(loop_t.ref(), host->driver(0).run(j::completion_ref::of(inline_io), stop.token()), [&](std::exception_ptr) { turns_done.store(true); });
	task::spawn(loop_t.ref(), lp->run(stop.token()), [&](std::exception_ptr) { driver_done.store(true); });
	group_test::borrowed<group_type> a, b;
	a.emplace(*lp, config(1, budget_a), std::make_unique<fl::io>(dir_a), budget_a, uuid(1), app_a, chore_a.ref());
	b.emplace(*lp, config(2, budget_b), std::make_unique<fl::io>(dir_b), budget_b, uuid(2), app_b, chore_b.ref());
	loop_t.begin();
	chore_a.begin();
	chore_b.begin();
	const auto L = loop_t.ref();

	auto oa = start(L, a->open());
	auto ob = start(L, b->open());
	check(until([&] { return oa->done && ob->done; }) && !oa->error && !ob->error, "both groups open: " + what(oa->error) + ", " + what(ob->error));

	// A's chore held inside an entry.
	auto wa = start(L, a->propose("P|held|x"));
	check(until([&] { return a_inside.load(); }), "A's apply reaches the held entry");

	// B, on the same loop: writes answered with apply's verdict, a read and a checkpoint.
	std::size_t answered = 0;
	for (int i = 0; i < 5; ++i) {
		auto w = start(L, b->propose("P|k|v" + std::to_string(i)));
		if (!check(until([&] { return w->done.load(); }), "B's write " + std::to_string(i) + " answers while A's apply is held")) { break; }
		answered += !w->error && w->value && w->value->applied && w->value->applied->result == strata::verdict::accepted;
	}
	check(answered == 5, "B's five writes accepted while A's apply is held: " + std::to_string(answered));
	auto r = start(L, b->read_applied([](blob::index_type& ix) {
		auto f = ix.find_key("k");
		return f ? f->second : std::uint64_t(0);
	}));
	check(until([&] { return r->done.load(); }) && !r->error && r->value == std::uint64_t(5), "B's read answers version 5 while A's apply is held");
	auto k = start(L, b->checkpoint());
	check(until([&] { return k->done.load(); }) && !k->error, "B checkpoints while A's apply is held: " + what(k->error));
	check(!wa->done.load(), "A's write waits on its held apply");
	check(a->applied() < held_at.load(), "the host sees A's applied position below the entry whose strata write is held (A4): " + std::to_string(a->applied()) + " at entry " + std::to_string(held_at.load()));
	std::printf("held: B answered %zu writes, a read and a checkpoint while A's apply held at applied %llu\n", answered, (unsigned long long)a->applied());

	a_release.store(true);
	check(until([&] { return wa->done.load(); }) && !wa->error && wa->value && wa->value->applied && wa->value->applied->result == strata::verdict::accepted, "A answers once released: " + what(wa->error));

	// B's apply against reads, checkpoints and loop-side observers, across threads.
	std::vector<std::shared_ptr<started<sg::answer>>> burst;
	std::vector<std::shared_ptr<started<std::uint64_t>>> reads;
	std::vector<std::shared_ptr<started<cs::CheckpointPublished>>> checkpoints;
	for (int i = 0; i < 60; ++i) {
		burst.push_back(start(L, b->propose("P|" + std::string(1, char('a' + i % 5)) + "|w" + std::to_string(i), i % 3 ? sg::ack::none : sg::ack::quorum)));
		if (i % 7 == 0) {
			reads.push_back(start(L, b->read_applied([](blob::index_type& ix) {
				std::uint64_t sum = 0;
				for (const char* key : {"a", "b", "c", "d", "e"}) {
					if (auto f = ix.find_key(key)) { sum += f->second; }
				}
				return sum;
			})));
		}
		if (i % 20 == 10) { checkpoints.push_back(start(L, b->checkpoint())); }
		(void)b->applied();
		(void)b->readable();
		(void)b->stalled();
	}
	check(until([&] { return all_done(burst) && all_done(reads) && all_done(checkpoints); }, 30), "B's burst, reads and checkpoints finish");
	std::size_t errors = 0;
	std::uint64_t last = 0;
	bool ordered = true;
	const auto note = [&](const std::optional<failure>& e) {
		if (e) {
			++errors;
			std::cerr << "  burst call failed: " << what(e) << '\n';
		}
	};
	for (auto& x : burst) { note(x->error); }
	for (auto& x : reads) {
		note(x->error);
		if (x->value) {
			ordered = ordered && *x->value >= last;
			last = *x->value;
		}
	}
	for (auto& x : checkpoints) { note(x->error); }
	check(errors == 0, "no call in the burst fails: " + std::to_string(errors));
	check(ordered, "reads started in order see versions in order");
	auto ca = start(L, a->close());
	auto cb = start(L, b->close());
	check(until([&] { return ca->done && cb->done; }) && !ca->error && !cb->error, "both close: " + what(ca->error) + ", " + what(cb->error));
	std::printf("held: then a burst of %zu writes, %zu reads, %zu checkpoints against B's apply; B applied %llu\n", burst.size(), reads.size(), checkpoints.size(), (unsigned long long)b->applied());

	stop.request(task::cancel_reason::shutdown);
	loop_t.wake();
	check(until([&] { return turns_done && driver_done; }), "the loop stops");
	loop_t.end();
	chore_a.end();
	chore_b.end();
	a.reset();
	b.reset();
	lp.reset();
	host.reset();
}

// --- points: inline, enumerated -------------------------------------------------------------

constexpr cs::GroupId gid = 7;

struct disks {
	fl::filesystem host, dir;
	strata::byte_budget storage{std::uint64_t(1) << 30};
};

struct process {
	disks& d;
	task::inline_scheduler loop_s, chore_s;
	j::HeldCompletion held;
	j::InlineCompletion inline_io;
	std::unique_ptr<j::Host> host;
	std::unique_ptr<sg::loop> lp;
	group_test::borrowed<group_type> g;
	task::cancel_source stop;
	bool turns_done = false, driver_done = false;

	process(disks& disk, blob::app& app) : d(disk) {
		host = std::make_unique<j::Host>(std::make_shared<group_test::host_io>(d.host), j::Identity{'P', 'T', 'S'}, j::HostOptions{1, turn_options});
		lp = std::make_unique<sg::loop>(ref(), j::completion_ref::of(inline_io), *host, 0, 11);
		task::spawn(ref(), host->driver(0).run(j::completion_ref::of(held), stop.token()), [this](std::exception_ptr) { turns_done = true; });
		task::spawn(ref(), lp->run(stop.token()), [this](std::exception_ptr) { driver_done = true; });
		g.emplace(*lp, config(gid, d.storage), std::make_unique<fl::io>(d.dir), d.storage, uuid(gid), app, task::scheduler_ref::of(chore_s));
		loop_s.run();
	}
	task::scheduler_ref ref() { return task::scheduler_ref::of(loop_s); }
	// One event: a chore step, else one held IO completion (`io_first`: the other way round, so
	// commits run ahead of apply and ranges queue). False when idle.
	bool io_first = false;
	bool event() {
		loop_s.run();
		if (io_first && held.held()) {
			held.complete(held.tickets().front());
			return true;
		}
		std::size_t n = 0;
		if (chore_s.run_until([&] { return n++ == 1; })) { return true; }
		if (held.held()) {
			held.complete(held.tickets().front());
			return true;
		}
		return false;
	}
	// Events (and, when idle, clock ticks) until `done` or `limit`.
	void pump(const std::function<bool()>& done, std::uint64_t limit = 100000) {
		for (std::uint64_t i = 0; i < limit && !done(); ++i) {
			if (!event()) { loop_s.advance(5'000'000); }
		}
		loop_s.run();
	}
	void shut() {
		stop.request(task::cancel_reason::shutdown);
		pump([&] { return turns_done && driver_done; });
		g->fenced("the process stopped");
		pump([] { return false; }, 1000);
		g.reset();
		lp.reset();
		host.reset();
	}
};

// `both`: a checkpoint and a close started together; `late`: a close, then a checkpoint and a read.
enum class call { checkpoint, close, read, both, late };
const char* name(call c) {
	switch (c) {
	case call::checkpoint: return "checkpoint";
	case call::close: return "close";
	case call::read: return "read";
	case call::both: return "checkpoint and close";
	default: return "close, then a checkpoint and a read";
	}
}
bool is_closed(const std::optional<failure>& e) { return e && e->type == typeid(cs::closed); }

// Puts, an upload consumed into a volume, a delete and a volume rotation.
const std::vector<std::string> writes = {"P|b|bb", "P|c|cccc", "U|1|0|up", "P|b|b2", "F|1|d", "D|c", "P|e|eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee", "P|f|ff"};

struct versions {
	std::uint64_t applied = 0;
	std::map<std::string, std::uint64_t> of;
};

constexpr std::uint64_t never = ~std::uint64_t(0);

// Runs where the call met apply mid-flight: entries applied after it started.
std::map<std::string, std::uint64_t> crossings;

// A late run's: the close had finished when its checkpoint and read started.
bool late_after_close = false;

// One run: the writes start at event 0 and `c` at event `at` (never: the writes alone, the run's
// event count returned); `io_first` lets commits run ahead of apply. `late` starts its
// checkpoint and read `later` events after its close.
std::uint64_t run(call c, std::uint64_t at, bool io_first, std::uint64_t later = 0) {
	disks d;
	std::map<std::uint64_t, blob::app::seen_entry> log;
	blob::app app;
	app.seen = &log;
	auto p = std::make_unique<process>(d, app);
	p->io_first = io_first;
	auto o = start(p->ref(), p->g->open());
	p->pump([&] { return o->done.load(); });
	if (!check(!o->error, "open: " + what(o->error))) { return 0; }
	auto first = start(p->ref(), p->g->propose("P|a|aa"));
	p->pump([&] { return first->done.load(); });

	std::vector<std::shared_ptr<started<sg::answer>>> ws;
	for (std::size_t i = 0; i < writes.size(); ++i) { ws.push_back(start(p->ref(), p->g->propose(writes[i], i % 2 ? sg::ack::none : sg::ack::quorum))); }
	std::shared_ptr<started<cs::CheckpointPublished>> k;
	std::shared_ptr<started<bool>> cl;
	std::shared_ptr<started<versions>> r;
	cs::Index committed_at_read = 0, applied_at_start = 0;
	const auto read_versions = [&] {
		const auto s = p->lp->driver().state(gid);
		committed_at_read = s ? s->committed : 0;
		r = start(p->ref(), p->g->read_applied([g = p->g.get()](blob::index_type& ix) {
			versions out;
			out.applied = g->applied();
			for (const auto& key : group_test::keys) {
				if (auto f = ix.find_key(key)) { out.of[key] = f->second; }
			}
			return out;
		}));
	};
	const auto settled = [&] { return all_done(ws) && (!k || k->done) && (!cl || cl->done) && (!r || r->done); };
	std::uint64_t events = 0;
	for (; events < 100000; ++events) {
		if (events == at) {
			applied_at_start = p->g->applied();
			if (c == call::checkpoint || c == call::both) { k = start(p->ref(), p->g->checkpoint()); }
			if (c == call::close || c == call::both || c == call::late) { cl = start(p->ref(), p->g->close()); }
			if (c == call::read) { read_versions(); }
		}
		if (c == call::late && at != never && events == at + later) {
			late_after_close = cl->done.load();
			crossings[late_after_close ? "a late call started after the close finished" : "a late call started while the close ran"]++;
			k = start(p->ref(), p->g->checkpoint());
			read_versions();
		}
		if (settled() && (at == never || events >= at + (c == call::late ? later : 0))) { break; }
		if (!p->event()) { p->loop_s.advance(5'000'000); }
	}
	p->pump([] { return false; }, 2000);
	if (at == never) {
		p->shut();
		return events;
	}

	// Acknowledged: `quorum` answered with a verdict, `none` placed.
	std::vector<std::pair<cs::Placement, std::string>> acked;
	for (std::size_t i = 0; i < ws.size(); ++i) {
		if (!ws[i]->error && ws[i]->value) { acked.emplace_back(ws[i]->value->placement, writes[i]); }
	}
	cs::Index published = 0, closed_at = 0;
	if (c == call::late) {
		// A value or `closed`; `closed` once the close finished. A value is checked as any.
		check(!k->error || is_closed(k->error), "the late checkpoint answers a value or closed: " + what(k->error));
		check(!r->error || is_closed(r->error), "the late read answers a value or closed: " + what(r->error));
		if (late_after_close) { check(is_closed(k->error) && is_closed(r->error), "after the close both answer closed: " + what(k->error) + ", " + what(r->error)); }
		crossings["a late checkpoint answered closed"] += is_closed(k->error);
		crossings["a late read answered closed"] += is_closed(r->error);
		if (r->error) { r.reset(); }
		k.reset();
	}
	if (k) {
		check(!k->error, "the checkpoint: " + what(k->error));
		if (k->value) { published = k->value->through; }
		crossings["checkpoint captured past its start"] += published > applied_at_start;
		crossings["checkpoint with entries applied after it"] += p->g->applied() > published;
	}
	if (cl) {
		check(!cl->error, "the close: " + what(cl->error));
		closed_at = p->g->applied();
		crossings["close with entries applied after it started"] += closed_at > applied_at_start;
	}
	if (r && check(!r->error && r->value, "the read: " + what(r->error))) {
		const auto& v = *r->value;
		crossings["read waiting on apply"] += v.applied > applied_at_start;
		check(v.applied >= committed_at_read, "the read ran at or past the commit index when it started: " + std::to_string(v.applied) + " < " + std::to_string(committed_at_read));
		std::map<std::string, std::uint64_t> want;
		for (const auto& [key, doc] : replay(log, v.applied).documents) { want[key] = doc.first; }
		check(v.of == want, "the read sees a replay through " + std::to_string(v.applied));
	}

	// A restarted process: what the last bundle holds, then what recovery reaches.
	p->shut();
	p = std::make_unique<process>(d, app);
	auto reopen = start(p->ref(), p->g->open());
	p->pump([&] { return reopen->done.load(); });
	if (!check(!reopen->error, "reopen: " + what(reopen->error))) {
		p->shut();
		return events;
	}
	const auto& b = p->g->recovered();
	if (k && published && !cl) {
		check(b.position == published, "the restart recovers the checkpoint's bundle: P_b " + std::to_string(b.position) + ", published " + std::to_string(published));
		const auto want = replay(log, b.position);
		check(app.decode(b.state) == app.decode(want.state), "the bundle's application state is a replay's through P_b " + std::to_string(b.position));
		bool files = b.files.size() == want.files.size();
		for (const auto& [n, f] : b.files) { files = files && want.files.count(n) && want.files.at(n).second.size() == f.length && want.files.at(n).first == f.crc; }
		check(files, "the bundle's file set is a replay's through P_b " + std::to_string(b.position));
	}
	if (cl) {
		check(b.position == closed_at, "the close's last bundle covers applied: P_b " + std::to_string(b.position) + ", applied at close " + std::to_string(closed_at));
		check(p->g->applied() == closed_at, "a reopen recovers from the bundle alone: applied " + std::to_string(p->g->applied()) + ", closed at " + std::to_string(closed_at));
	}
	p->pump([] { return false; }, 5000);
	for (const auto& [placement, command] : acked) {
		auto it = log.find(placement.index);
		check(placement.index <= p->g->applied() && it != log.end() && it->second.command == command, "acknowledged " + command + " at " + std::to_string(placement.index) + " is recovered");
	}
	p->shut();
	return events;
}

void points() {
	for (const bool io_first : {false, true}) {
		const std::string order = io_first ? ", commits first" : ", apply first";
		for (const auto c : {call::checkpoint, call::close, call::read, call::both, call::late}) {
			context = std::string(name(c)) + order + ", writes alone";
			const auto total = run(c, never, io_first);
			std::uint64_t runs = 0;
			for (std::uint64_t at = 0; at <= total; ++at) {
				// `late`: each event after the close until one past its end.
				late_after_close = false;
				for (std::uint64_t later = 0; later == 0 || (c == call::late && !late_after_close && later < 1000); ++later) {
					context = std::string(name(c)) + order + " at event " + std::to_string(at) + (c == call::late ? ", late at +" + std::to_string(later) : "");
					run(c, at, io_first, later);
					++runs;
				}
			}
			std::printf("points: %s%s started at each of %llu events, %llu runs\n", name(c), order.c_str(), (unsigned long long)total + 1, (unsigned long long)runs);
		}
	}
	// Each crossing happens at some point, or the enumeration proves nothing.
	for (const auto& [what, n] : crossings) {
		std::printf("points: %s: %llu runs\n", what.c_str(), (unsigned long long)n);
		context = what;
		check(n > 0, "the crossing happens");
	}
	check(crossings.size() == 8, "every crossing counted");
}

// --- reopen: in-process, barriers counted (A5, A7) -------------------------------------------

// A write's turn-log barriers, through its answer and the IO it leaves behind; `with` (a reopen
// it is issued with) counts with it.
std::uint64_t write_barriers(process& p, const std::string& command, const std::function<void()>& with = {}) {
	const auto barriers = [&] { return p.host->driver(0).log().stats().barriers; };
	const auto b0 = barriers();
	if (with) { with(); }
	auto w = start(p.ref(), p.g->propose(command));
	p.pump([&] { return w->done.load(); });
	check(!w->error && w->value, command + ": " + what(w->error));
	p.pump([&] { return !p.held.held(); });
	return barriers() - b0;
}

// `turn`: also require A7's barrier count, which needs detent:consensus-quiescence.
void reopen(bool turn) {
	context = "reopen";
	disks d;
	std::map<std::uint64_t, blob::app::seen_entry> seen;
	blob::app app;
	app.seen = &seen;
	auto p = std::make_unique<process>(d, app);
	const auto open_group = [&] {
		auto o = start(p->ref(), p->g->open());
		p->pump([&] { return o->done.load(); });
		check(!o->error, "open: " + what(o->error));
	};
	cs::Term term = 0;
	std::optional<std::string> record;  // the host's keeping of the close's closed state
	const auto close_group = [&] {
		term = p->lp->driver().state(gid)->term;
		auto c = start(p->ref(), p->g->close());
		p->pump([&] { return c->done.load(); });
		check(!c->error, "close: " + what(c->error));
		// A5: the journal group closed into the host's table, none of its records live.
		check(p->host->status(gid) == j::GroupStatus::closed, "the closed group is closed in the host's table");
		check(p->host->driver(0).log().live(gid).empty(), "the turn log holds no live record of the closed group");
		record = p->g->closed_record();
		check(record.has_value(), "a lone voter at rest closes with its closed state");
	};
	// A new group on the same loop and host, handed the record.
	const auto regroup = [&] {
		auto c = config(gid, d.storage);
		c.closed = record;
		p->g.emplace(*p->lp, std::move(c), std::make_unique<fl::io>(d.dir), d.storage, uuid(gid), app, task::scheduler_ref::of(p->chore_s));
	};
	const auto same_term = [&](const std::string& how) {
		const auto s = p->lp->driver().state(gid);
		check(s && s->role == cs::Role::Leader && s->term == term, how + " leads in its closed term, no election: term " + std::to_string(s ? s->term : 0) + ", closed at " + std::to_string(term));
	};
	open_group();
	write_barriers(*p, "P|a|aa");
	const auto open_write = write_barriers(*p, "P|b|bb");
	close_group();

	// The same process reopens it on a request: the reopen and the write issued together (A7).
	regroup();
	std::shared_ptr<started<bool>> reopening;
	const auto reopen_write = write_barriers(*p, "P|c|cc", [&] {
		reopening = start(p->ref(), p->g->open());
	});
	p->pump([&] { return reopening->done.load(); });
	check(!reopening->error, "the reopen: " + what(reopening->error));
	std::printf("reopen: a write to an open group %llu barriers; a reopen and the write issued with it %llu\n", (unsigned long long)open_write, (unsigned long long)reopen_write);
	check(open_write > 0, "a write takes a barrier");
	same_term("the reopened group");
	if (turn) { check(reopen_write == open_write, "a reopen's term record shares its first write's turn: " + std::to_string(reopen_write) + " barriers, an open group's write " + std::to_string(open_write)); }
	close_group();

	// A restarted host recovers its log through TurnLog::read: still no live record of the
	// group, and a reopen with the record recovers every acknowledged entry from the bundle.
	p->shut();
	p = std::make_unique<process>(d, app);
	check(p->host->status(gid) == j::GroupStatus::closed && p->host->driver(0).log().live(gid).empty(), "a restarted host holds no live record of the closed group");
	regroup();
	open_group();
	same_term("the group reopened after a restart");
	auto r = start(p->ref(), p->g->read_applied([](blob::index_type& ix) {
		std::map<std::string, std::uint64_t> of;
		for (const auto& key : group_test::keys) {
			if (auto f = ix.find_key(key)) { of[key] = f->second; }
		}
		return of;
	}));
	p->pump([&] { return r->done.load(); });
	check(!r->error && r->value && r->value->size() == 3, "the reopen reads a, b and c: " + what(r->error));
	p->shut();
}

// A failed open fences the group and closes its consensus row, so the id opens again on the
// same Driver without a restart.
void failed_open() {
	context = "failed open";
	disks d;
	fl::filesystem lost;  // a directory that lost strata's index: its head is below the bundle
	std::map<std::uint64_t, blob::app::seen_entry> seen;
	blob::app app;
	app.seen = &seen;
	auto p = std::make_unique<process>(d, app);
	const auto open_group = [&](fl::filesystem& dir) {
		p->g.emplace(*p->lp, config(gid, d.storage), std::make_unique<fl::io>(dir), d.storage, uuid(gid), app, task::scheduler_ref::of(p->chore_s));
		check(!p->lp->find(gid), "the constructor leaves the loop's table to open()");
		auto o = start(p->ref(), p->g->open());
		p->pump([&] { return o->done.load(); });
		return o->error;
	};
	const auto write = [&](const std::string& command) {
		auto w = start(p->ref(), p->g->propose(command));
		p->pump([&] { return w->done.load(); });
		check(!w->error, command + ": " + what(w->error));
	};
	check(!open_group(d.dir), "the first open");
	write("P|a|aa");
	auto k = start(p->ref(), p->g->checkpoint());
	p->pump([&] { return k->done.load(); });
	check(!k->error, "the checkpoint: " + what(k->error));
	write("P|b|bb");
	p->shut();
	p = std::make_unique<process>(d, app);
	const auto error = open_group(lost);
	check(error.has_value(), "an open over the lost directory fails closed");
	check(what(error).find("P_H = 0 (term 0) is below the recovered log's base (") != std::string::npos && what(error).find("the index is older than the journal") != std::string::npos,
		"it fails at the recover gate, the index older than the journal: " + what(error));
	check(p->g->fenced(), "the failed group is fenced");
	check(!p->lp->find(gid), "the failed open left the loop's table");
	check(p->lp->driver().groups() == 0, "the failed open closed its row: " + std::to_string(p->lp->driver().groups()) + " rows");
	const auto again = open_group(d.dir);
	check(!again, "the same process reopens the group: " + what(again));
	if (!again) {
		auto r = start(p->ref(), p->g->read_applied([](blob::index_type& ix) {
			std::map<std::string, std::uint64_t> of;
			for (const auto& key : group_test::keys) {
				if (auto f = ix.find_key(key)) { of[key] = f->second; }
			}
			return of;
		}));
		p->pump([&] { return r->done.load(); });
		check(!r->error && r->value && r->value->size() == 2, "the reopen reads a and b: " + what(r->error));
	}
	p->shut();
}

// A group whose turn log took damage is bounded (journal's lost-bound.md): a consensus group holds
// its state through a checkpoint record, none of which follows the bound, so its open loses the
// group durably and fails closed, as a lost group's, and the next host still holds it lost. The
// witness opens the same way (`as_witness`: the restarted process opens the id as a witness).
void bounded(bool as_witness) {
	context = as_witness ? "bounded witness" : "bounded";
	disks d;
	std::map<std::uint64_t, blob::app::seen_entry> seen;
	blob::app app;
	app.seen = &seen;
	auto p = std::make_unique<process>(d, app);
	const auto settle = [&](const std::shared_ptr<started<bool>>& call) { p->pump([&] { return call->done.load(); }); };
	{
		auto o = start(p->ref(), p->g->open());
		settle(o);
		check(!o->error, "the first open: " + what(o->error));
	}
	// 40 writes of about 100 bytes, no checkpoint after the first record: one block of the log, with
	// its neighbors' records in its sectors, takes the damage.
	for (int i = 0; i < 40; ++i) { write_barriers(*p, "P|k" + std::to_string(i) + "|" + std::string(60, char('a' + i % 26))); }
	p->shut();
	std::string segment;
	std::uint64_t at = 0;
	for (const auto& name : d.host.list()) {
		const auto found = d.host.view(name).find(std::string(60, char('a' + 20 % 26)));
		if (found != std::string_view::npos) { segment = name; at = found; }
	}
	check(!segment.empty(), "the turn log holds the twentieth write");
	{
		auto f = fl::io(d.host).open_existing(segment);
		char byte = 0;
		f->read_at(at + 30, std::span(&byte, 1));
		byte = char(byte ^ 0x5a);
		f->write_at(at + 30, std::string_view(&byte, 1));
		f->sync();
	}
	p = std::make_unique<process>(d, app);
	check(p->host->status(gid) == j::GroupStatus::bounded, "the damaged log leaves the group bounded");
	std::unique_ptr<sg::witness> w;
	if (as_witness) { w = std::make_unique<sg::witness>(*p->lp, sg::witness::config{gid, config(gid, d.storage).options, config(gid, d.storage).identity, std::nullopt}); }
	auto o = as_witness ? start(p->ref(), w->open()) : start(p->ref(), p->g->open());
	settle(o);
	check(o->error.has_value(), "the open of a bounded group fails");
	check(what(o->error).find("the turn log lost this group") != std::string::npos, "it fails as a lost group: " + what(o->error));
	check(p->host->status(gid) == j::GroupStatus::lost, "the host loses the group durably");
	check(as_witness ? w->fenced() : p->g->fenced(), "the failed group is fenced");
	if (!as_witness) { check(!p->lp->find(gid), "the failed open left the loop's table"); }
	check(p->lp->driver().groups() == 0, "the failed open closed its row: " + std::to_string(p->lp->driver().groups()) + " rows");
	w.reset();
	p->shut();
	p = std::make_unique<process>(d, app);
	check(p->host->status(gid) == j::GroupStatus::lost, "a restarted host still holds the group lost");
	p->shut();
}

// --- read cancels: the apply wait ends by the read's token --------------------------------

bool is_cancelled(std::exception_ptr e) {
	try {
		if (e) { std::rethrow_exception(e); }
	} catch (const task::cancelled&) {
		return true;
	} catch (...) {}
	return false;
}

task::task<void> apply_wait(group_type& g, cs::Index at, task::cancel_token token) { co_await g.wait_applied(at, std::move(token)); }

void follower_read_cancel() {
	context = group_test::context = "follower-read-cancel";
	group_test::world w(3, 163, true);
	if (!check(w.settle(), "the cluster settles")) { return; }
	auto& l = *w.leader();
	group_test::node* f = nullptr;
	for (auto& [id, x] : w.nodes) {
		if (x.get() != &l && x->open()) {
			f = x.get();
			break;
		}
	}
	std::optional<strata::byte_budget::permit> hog = f->storage.open();
	check(hog->try_grow(f->storage.capacity() - f->storage.used() - 16), "the follower's budget is nearly spent");
	auto s = group_test::start(l.p->loop_ref(), l.p->g->propose("P|a|" + std::string(64, 'x')));
	l.run();
	for (int i = 0; i < 40000 && !(s->done && f->stalled()); ++i) { w.step(); }
	if (!check(s->done && !s->error && f->stalled(), "the leader answers its write and the follower stalls on no_space")) { return; }
	// Cancels `c` and runs the follower's loop: the call ends at once, cancelled, readers_ empty.
	const auto cancel = [&](task::cancel_source& c, const auto& r, const std::string& what) {
		const auto t0 = std::chrono::steady_clock::now();
		c.request();
		f->run();
		const auto took = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		check(r->done && took < 100, what + " ends by its token within 100 ms, the apply still stalled: " + std::to_string(took) + " ms");
		check(is_cancelled(r->error), what + " ends with task::cancelled: " + group_test::what(r->error));
		check(f->p->g->reads_waiting() == 0, what + ": readers_ no longer holds it");
		return took;
	};

	// read_applied behind the stalled apply.
	task::cancel_source read_cancel;
	bool ran = false;
	auto r = group_test::start(f->p->loop_ref(), f->p->g->read_applied(
													   [&ran](blob::index_type&) {
														   ran = true;
														   return std::uint64_t(0);
													   },
													   read_cancel.token()));
	for (int i = 0; i < 200 && !r->done; ++i) { w.step(); }
	if (!check(!r->done, "the follower's read waits behind its stalled apply: " + group_test::what(r->error))) { return; }
	const auto parked_read = f->p->g->reads_waiting();  // 0: the Driver's read itself waits for this replica's apply
	const auto read_took = cancel(read_cancel, r, "the read");
	check(!ran, "the cancelled read never ran fn");

	// The apply wait alone, past the follower's applied index: parked in readers_.
	task::cancel_source wait_cancel;
	auto a = group_test::start(f->p->loop_ref(), apply_wait(*f->p->g, f->applied() + 1, wait_cancel.token()));
	f->run();
	if (!check(!a->done && f->p->g->reads_waiting() == 1, "the apply wait parks in readers_")) { return; }
	const auto wait_took = cancel(wait_cancel, a, "the apply wait");
	check(f->applied() < l.applied(), "the follower's apply is still behind");

	// Uncancelled, consensus ends a follower's read behind its apply (follower-read.md's deadline).
	auto late = group_test::start(f->p->loop_ref(), f->p->g->read_applied([](blob::index_type&) { return std::uint64_t(0); }));
	const auto t_late = w.now;
	for (int i = 0; i < 40000 && !late->done; ++i) { w.step(); }
	const auto late_ms = double(w.now - t_late) / double(group_test::ms);
	bool not_leader = false;
	try {
		if (late->error) { std::rethrow_exception(late->error); }
	} catch (const cs::rejected& x) {
		not_leader = x.reason == cs::RejectReason::NotLeader;
	} catch (...) {}
	check(late->done && not_leader, "an uncancelled read behind the stalled apply is refused NotLeader: " + group_test::what(late->error));

	// Uncancelled, the same wait ends once apply reaches its index.
	task::cancel_source never;
	auto b = group_test::start(f->p->loop_ref(), apply_wait(*f->p->g, f->applied() + 1, never.token()));
	f->run();
	check(!b->done && f->p->g->reads_waiting() == 1, "an uncancelled apply wait parks");
	hog.reset();
	f->p->g->resume();
	check(w.settle(), "the cluster settles once space frees");
	check(b->done && !b->error && f->p->g->reads_waiting() == 0, "the uncancelled apply wait ends once apply reaches it: " + group_test::what(b->error));
	std::printf("follower-read-cancel: read ended in %.3f ms (%zu parked in readers_), the apply wait in %.3f ms; uncancelled, refused after %.0f virtual ms\n", read_took, parked_read, wait_took, late_ms);
}

// read-registration: a token already requested ends the apply wait at once, cancelled, and it never
// parks in readers_ (the claim is taken at registration).
void read_registration() {
	context = group_test::context = "read-registration";
	group_test::world w(3, 164, true);
	if (!check(w.settle(), "the cluster settles")) { return; }
	auto& l = *w.leader();
	task::cancel_source c;
	c.request();
	auto r = group_test::start(l.p->loop_ref(), apply_wait(*l.p->g, l.applied() + 1, c.token()));
	l.run();
	check(r->done, "an already-requested token ends the apply wait at once");
	check(is_cancelled(r->error), "it ends with task::cancelled: " + group_test::what(r->error));
	check(l.p->g->reads_waiting() == 0, "it never parked in readers_");
}

// read-refusal: a fence refuses a parked apply wait with cs::fenced; a token requested after the
// refusal, before the resume runs, finds the wait already claimed and leaves its error alone.
void read_refusal() {
	context = group_test::context = "read-refusal";
	group_test::world w(3, 165, true);
	if (!check(w.settle(), "the cluster settles")) { return; }
	auto& l = *w.leader();
	task::cancel_source c;
	auto r = group_test::start(l.p->loop_ref(), apply_wait(*l.p->g, l.applied() + 1, c.token()));
	l.run();
	if (!check(!r->done && l.p->g->reads_waiting() == 1, "the apply wait parks in readers_")) { return; }
	l.p->g->fenced("the test fences");
	check(l.p->g->reads_waiting() == 0, "the fence takes the waiter out of readers_");
	c.request();
	l.run();
	bool fenced = false;
	try {
		if (r->error) { std::rethrow_exception(r->error); }
	} catch (const cs::fenced&) {
		fenced = true;
	} catch (...) {}
	check(r->done && fenced, "it ends once, with cs::fenced and not task::cancelled: " + group_test::what(r->error));
	check(l.p->g->reads_waiting() == 0, "no waiter left");
}

void read_race(int rounds) {
	context = "read-race";
	fl::filesystem host_disk, dir;
	strata::byte_budget budget{std::uint64_t(1) << 30};
	blob::app app;
	// Each "P|h|n" entry's apply blocks at its strata write until `released` reaches n.
	std::atomic<std::uint64_t> entered{0}, released{0}, held_at{0};
	app.before_write = [&](const sg::entry& e) {
		if (e.command.rfind("P|h|", 0) != 0) { return; }
		held_at.store(e.index);
		const auto n = entered.fetch_add(1) + 1;
		while (released.load() < n) { std::this_thread::yield(); }
	};
	driven loop_t, chore;
	j::InlineCompletion inline_io;
	auto host = std::make_unique<j::Host>(std::make_shared<group_test::host_io>(host_disk), j::Identity{'H', 'R', 'R'}, j::HostOptions{1, turn_options});
	auto lp = std::make_unique<sg::loop>(loop_t.ref(), j::completion_ref::of(inline_io), *host, 0, 3);
	task::cancel_source stop;
	std::atomic<bool> turns_done{false}, driver_done{false};
	task::spawn(loop_t.ref(), host->driver(0).run(j::completion_ref::of(inline_io), stop.token()), [&](std::exception_ptr) { turns_done.store(true); });
	task::spawn(loop_t.ref(), lp->run(stop.token()), [&](std::exception_ptr) { driver_done.store(true); });
	group_test::borrowed<group_type> g;
	g.emplace(*lp, config(1, budget), std::make_unique<fl::io>(dir), budget, uuid(1), app, chore.ref());
	loop_t.begin();
	chore.begin();
	const auto L = loop_t.ref();
	auto o = start(L, g->open());
	check(until([&] { return o->done.load(); }) && !o->error, "the group opens: " + what(o->error));

	int applied = 0, cancelled = 0, bad = 0;
	for (int i = 0; i < rounds && !o->error && bad == 0; ++i) {
		const auto n = std::uint64_t(i) + 1;
		const auto round = "round " + std::to_string(i) + ": ";
		auto wr = start(L, g->propose("P|h|" + std::to_string(i)));
		if (!check(until([&] { return entered.load() == n; }), round + "the apply reaches its held entry")) { ++bad; }
		task::cancel_source c;
		auto r = start(L, apply_wait(*g, held_at.load(), c.token()));
		if (!check(until([&] { return g->reads_waiting() == 1 || r->done.load(); }) && g->reads_waiting() == 1, round + "the apply wait parks")) { ++bad; }
		switch (i % 3) {
		case 0:  // cancel, then the wake
			c.request();
			released.store(n);
			break;
		case 1:  // the wake, then cancel: applied moves before the wake takes the entry
			released.store(n);
			until([&] { return g->applied() >= held_at.load(); });
			c.request();
			break;
		default: {  // both at once, from two threads
			std::atomic<bool> go{false};
			std::thread t([&] {
				while (!go.load()) {}
				c.request();
			});
			go.store(true);
			released.store(n);
			t.join();
		}
		}
		if (!check(until([&] { return r->done.load() && wr->done.load(); }), round + "the wait and the write end")) {
			released.store(~std::uint64_t(0));
			++bad;
			break;
		}
		const bool woke = !r->error && g->applied() >= held_at.load();
		const bool cancel = r->error && r->error->type == typeid(task::cancelled);
		if (!check(woke || cancel, round + "the wait ends applied or cancelled: " + what(r->error))) { ++bad; }
		if (i % 3 == 0 && !check(cancel, round + "cancelled before the wake, the wait is cancelled")) { ++bad; }
		if (!check(g->reads_waiting() == 0, round + "no waiter left")) { ++bad; }
		if (!check(!wr->error, round + "the write answers: " + what(wr->error))) { ++bad; }
		applied += woke;
		cancelled += cancel;
		if (i % 20 == 19) {  // the log holds 64 entries: a checkpoint lets it truncate
			auto k = start(L, g->checkpoint());
			if (!check(until([&] { return k->done.load(); }) && !k->error, round + "the checkpoint: " + what(k->error))) { ++bad; }
		}
	}
	std::printf("read-race: %d rounds, %d woken by apply, %d cancelled\n", applied + cancelled, applied, cancelled);
	check(applied + cancelled == rounds, "every round ends with one outcome");

	// read_applied end to end on the same group: a cancelled token behind a held apply ends it.
	task::cancel_source c;
	std::atomic<int> ran{0};
	auto wr = start(L, g->propose("P|h|last"));
	check(until([&] { return entered.load() == std::uint64_t(rounds) + 1; }), "the last held entry");
	auto r = start(L, g->read_applied(
							  [&ran](blob::index_type&) {
								  ran.fetch_add(1);
								  return 0;
							  },
							  c.token()));
	c.request();
	check(until([&] { return r->done.load(); }) && r->error && r->error->type == typeid(task::cancelled) && ran.load() == 0, "a read cancelled behind the held apply ends with task::cancelled: " + what(r->error));
	released.store(~std::uint64_t(0));
	check(until([&] { return wr->done.load(); }) && !wr->error, "the last write answers");

	auto cl = start(L, g->close());
	check(until([&] { return cl->done.load(); }) && !cl->error, "the group closes: " + what(cl->error));
	stop.request(task::cancel_reason::shutdown);
	loop_t.wake();
	check(until([&] { return turns_done && driver_done; }), "the loop stops");
	loop_t.end();
	chore.end();
	g.reset();
	lp.reset();
	host.reset();
}

}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "";
	if (only.empty() || only == "held") { held(); }
	if (only.empty() || only == "points") { points(); }
	if (only.empty() || only == "reopen") { reopen(false); }
	if (only == "reopen-turn") { reopen(true); }
	if (only.empty() || only == "failed-open") { failed_open(); }
	if (only.empty() || only == "bounded") { bounded(false); }
	if (only.empty() || only == "bounded-witness") { bounded(true); }
	if (only.empty() || only == "follower-read-cancel") { follower_read_cancel(); }
	if (only.empty() || only == "read-registration") { read_registration(); }
	if (only.empty() || only == "read-refusal") { read_refusal(); }
	if (only.empty() || only == "read-race") { read_race(argc > 2 ? std::atoi(argv[2]) : 1000); }
	failures += group_test::failures;
	std::printf("lifetime: %s\n", failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
