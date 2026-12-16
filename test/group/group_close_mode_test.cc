// strata::group's close in the mode its caller names (quest strata-close-mode;
// docs/mechanisms/group-close.md). One process on threads (the loop, the group's chore and the
// test's own), its journal host and each group's directory on faultfs, which counts syncs and
// mutations.
//   modes (A1): each Close mode through close() and close_blocking(), for a group created and never
//     written, one written and checkpointed, and one written past its checkpoint: the mode the
//     Store received (its table record committed, or staged for Host::commit_closes) and the syncs
//     and mutations the close made on the host and on the group's directory, as values; then one
//     commit_closes() for every staged record. A failed open's teardown and a witness's open and
//     close carry the mode the same way.
//   created (A2): a created, never-written group closes over its founding record (RFTHARD2, which
//     names the fixed configuration): a reopen with the same configuration finds the same state,
//     one with another configuration is refused with consensus's error; the same after a kill -9
//     once the close returned.
//   joined (quest strata-close-join-now A1): a close(now) that meets a close(deferred) in flight
//     returns with the table record committed, read after a kill -9 with no commit_closes().
//   busy (strata-close-join-now A4): a leader's close(now) with a learner's install flight held
//     Sending returns in under 1 s (virtual), and its reopen replays the log; on world.hh.
// `group_close_mode_test [modes|created|joined|busy]`; modes runs joined and busy too.
#define STRATA_GROUP_TEST_HOOKS
#include "blob_app.hh"
#include "group_catalog_borrow.hh"
#include "host_io.hh"
#include "oracle.hh"
#include "world.hh"

#include "faultlab/faultfs.h"
#include "strata/group/witness.hh"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <typeindex>
#include <typeinfo>
#include <vector>

namespace {

namespace cs = kronuz::consensus;
namespace j = kronuz::journal;
namespace fl = kronuz::faultlab;
namespace sg = strata::group;

// blob's application, whose state decode fails while `fail_decode` is set: an open that fails in
// strata's recovery, after consensus recovered the group. While `hold_encode`, a checkpoint's
// capture waits on the chore, `encoding` set once it does.
struct close_app : blob::app {
	std::atomic<bool> fail_decode{false};
	mutable std::atomic<bool> hold_encode{false}, encoding{false};
	state decode(std::string_view bytes) {
		if (fail_decode.load()) { throw std::runtime_error("test: the application state does not decode"); }
		return blob::app::decode(bytes);
	}
	std::string encode(const state& s) const {
		if (hold_encode.load()) {
			encoding.store(true);
			while (hold_encode.load()) { std::this_thread::sleep_for(std::chrono::microseconds(200)); }
		}
		return blob::app::encode(s);
	}
};
using group_type = sg::group<close_app>;

int failures = 0;
std::string context;
bool check(bool ok, const std::string& what) {
	if (!ok && ++failures <= 40) { std::cerr << "FAIL [" << context << "]: " << what << '\n'; }
	return ok;
}

const j::TurnLogOptions turn_options{16 * 1024, 1024, 1, 4, 4096};
const j::AdmissionLimits admission{{256u << 20, 8192}, {256 * 1024, 3}, {64u << 20, 4}, 32, 3};
const std::array<char, 16> uuid{'c', 'l', 'o', 's', 'e'};

// A lone voter; `alter` names another fixed configuration (0: the group's own).
group_type::config config(cs::GroupId id, char alter = 0, std::optional<std::string> closed = std::nullopt) {
	group_type::config c;
	c.id = id;
	c.options.configuration.local = 1;
	c.options.configuration.voters = {1};
	c.options.configuration.cluster[0] = alter == 'c' ? 'X' : 'C';
	c.options.configuration.configuration[0] = alter == 'g' ? 'X' : 'G';
	c.options.admission = admission;
	c.options.limits.command_bytes = 4096;
	c.options.limits.rpc_bytes = 8192;
	c.options.limits.log_bytes = 64 * 1024;
	c.options.limits.log_entries = 64;
	c.options.limits.control_entries = 4;
	c.options.limits.rpc_entries = 8;
	c.options.timing = cs::Timing{20, 40, 100, 200, 60000};
	c.options.scheduling = cs::WorkerLimits{16, 128};
	c.identity = j::Identity{'C', 'M', char('0' + id % 64)};
	c.closed = std::move(closed);
	return c;
}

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
// Waits for the call; a call past 60 s fails the process, since a deadlocked thread cannot be joined.
template <class T>
void wait(const std::shared_ptr<started<T>>& s, const std::string& what_for) {
	const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
	while (!s->done.load(std::memory_order_acquire)) {
		if (std::chrono::steady_clock::now() >= until) {
			std::cerr << "FAIL [" << context << "]: past the deadline at " << what_for << '\n';
			std::_Exit(1);
		}
		std::this_thread::sleep_for(std::chrono::microseconds(100));
	}
}

// What survives the process: the journal host's directory and each group's.
struct disks {
	std::unique_ptr<fl::filesystem> host = std::make_unique<fl::filesystem>();
	std::map<cs::GroupId, std::unique_ptr<fl::filesystem>> dirs;
	strata::byte_budget storage{std::uint64_t(1) << 30};
	fl::filesystem& of(cs::GroupId id) {
		auto& fs = dirs[id];
		if (!fs) { fs = std::make_unique<fl::filesystem>(); }
		return *fs;
	}
	// A kill -9 now: every byte stays, synced or not.
	std::unique_ptr<disks> killed() const {
		auto k = std::make_unique<disks>();
		k->host = std::make_unique<fl::filesystem>(host->snapshot());
		for (const auto& [id, fs] : dirs) { k->dirs[id] = std::make_unique<fl::filesystem>(fs->snapshot()); }
		return k;
	}
};

// The syncs and mutations on the host's device and on one group's directory.
struct counts {
	std::uint64_t host_syncs = 0, host_mutations = 0, dir_syncs = 0, dir_mutations = 0;
	counts operator-(const counts& o) const { return {host_syncs - o.host_syncs, host_mutations - o.host_mutations, dir_syncs - o.dir_syncs, dir_mutations - o.dir_mutations}; }
	bool operator==(const counts&) const = default;
	std::string show() const {
		return "host " + std::to_string(host_syncs) + " syncs, " + std::to_string(host_mutations) + " mutations; directory " + std::to_string(dir_syncs) + " syncs, " +
			std::to_string(dir_mutations) + " mutations";
	}
};

// What the Store received at the close, read from the host's table.
enum class received { committed, staged, open };
const char* name(received r) { return r == received::committed ? "committed" : r == received::staged ? "staged" : "open"; }
received expected(std::optional<cs::Close> mode) { return mode == cs::Close::deferred ? received::staged : received::committed; }
std::string mode_name(std::optional<cs::Close> mode) { return !mode ? "default" : *mode == cs::Close::now ? "now" : "deferred"; }

// One process: a journal host with one loop, the loop and the groups' chore on their threads.
struct process {
	disks& d;
	close_app app;
	driven loop_t, chore_t;
	j::InlineCompletion io;
	std::unique_ptr<j::Host> host;
	std::unique_ptr<sg::loop> lp;
	std::map<cs::GroupId, group_test::borrowed<group_type>> groups;
	std::map<cs::GroupId, std::unique_ptr<sg::witness>> witnesses;
	task::cancel_source stop;
	std::atomic<bool> turns_done{false}, driver_done{false};

	explicit process(disks& disk) : d(disk) {
		host = std::make_unique<j::Host>(std::make_shared<group_test::host_io>(*d.host), j::Identity{'C', 'M', 'P'}, j::HostOptions{1, turn_options});
		lp = std::make_unique<sg::loop>(loop_t.ref(), j::completion_ref::of(io), *host, 0, 11);
		task::spawn(loop_t.ref(), host->driver(0).run(j::completion_ref::of(io), stop.token()), [this](std::exception_ptr) { turns_done.store(true); });
		task::spawn(loop_t.ref(), lp->run(stop.token()), [this](std::exception_ptr) { driver_done.store(true); });
		loop_t.begin();
		chore_t.begin();
	}
	process(const process&) = delete;
	process& operator=(const process&) = delete;
	// Runs `fn` on the loop, which owns the host's table, and returns its result.
	template <class F>
	auto on_loop(F fn) {
		using R = decltype(fn());
		auto s = start(loop_t.ref(), [](F f) -> task::task<R> { co_return f(); }(std::move(fn)));
		wait(s, "a call on the loop");
		if (s->error) { throw std::runtime_error(s->error->what); }
		return std::move(*s->value);
	}
	// Every group this process opened is closed or failed to open by now: none is in the loop's table.
	~process() {
		for (auto& [id, g] : groups) { check(!in_table(id), "group " + std::to_string(id) + " is still in the loop's table as the process ends"); }
		groups.clear();
		on_loop([this] {
			witnesses.clear();
			return true;
		});
		stop.request(task::cancel_reason::shutdown);
		loop_t.wake();
		while (!(turns_done.load() && driver_done.load())) { std::this_thread::sleep_for(std::chrono::microseconds(100)); }
		chore_t.end();
		loop_t.end();
		lp.reset();
		host.reset();
	}

	bool in_table(cs::GroupId id) {
		return on_loop([this, id] { return lp->find(id) != nullptr; });
	}
	received store(cs::GroupId id) {
		return on_loop([this, id] {
			const auto status = host->status(id);
			const auto staged = host->staged_close(id);
			if (status == j::GroupStatus::closed && !staged) { return received::committed; }
			if (status == j::GroupStatus::stored && staged) { return received::staged; }
			return received::open;
		});
	}
	std::optional<cs::Driver<sg::dispatch>::GroupState> state(cs::GroupId id) {
		return on_loop([this, id] { return lp->driver().state(id); });
	}
	counts now(cs::GroupId id) { return {d.host->syncs(), d.host->mutations(), d.of(id).syncs(), d.of(id).mutations()}; }

	group_type& emplace(cs::GroupId id, group_type::config c) {
		return groups[id].emplace(*lp, std::move(c), std::make_unique<fl::io>(d.of(id)), d.storage, uuid, app, chore_t.ref());
	}
	std::optional<failure> open(group_type::config c, std::optional<cs::Close> teardown = std::nullopt) {
		const auto id = c.id;
		auto& g = emplace(id, std::move(c));
		auto o = start(loop_t.ref(), teardown ? g.open(*teardown) : g.open());
		wait(o, "open");
		return o->error;
	}
	// The lone voter leads with its log applied, and, if `closable`, can close now
	// (Driver::closed_state: its ballot durable, a checkpoint at applied, nothing in flight).
	bool rests(cs::GroupId id, bool closable_now = true) {
		const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
		for (;;) {
			const auto [s, closable] = on_loop([this, id] { return std::pair{lp->driver().state(id), lp->driver().closed_state(id).has_value()}; });
			if (s && s->role == cs::Role::Leader && s->applied == s->last && s->committed == s->last && (closable || !closable_now)) { return true; }
			if (std::chrono::steady_clock::now() >= until) {
				return check(false, "group " + std::to_string(id) + " leads and can close: " + (s ? "role " + std::to_string(int(s->role)) + ", term " + std::to_string(s->term) + ", committed " + std::to_string(s->committed) + ", applied " + std::to_string(s->applied) + ", last " + std::to_string(s->last) : "no row"));
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}
	bool write(cs::GroupId id, const std::string& command) {
		auto w = start(loop_t.ref(), groups.at(id)->propose(command));
		wait(w, "write " + command);
		return check(!w->error && w->value && w->value->applied, command + " is acknowledged: " + what(w->error));
	}
	bool checkpoint(cs::GroupId id) {
		auto k = start(loop_t.ref(), groups.at(id)->checkpoint());
		wait(k, "checkpoint");
		return check(!k->error, "the checkpoint: " + what(k->error));
	}
	// close() on the loop, or close_blocking() from this thread; the mode, if named.
	std::optional<failure> close(cs::GroupId id, bool blocking, std::optional<cs::Close> mode) {
		auto& g = *groups.at(id);
		if (blocking) {
			try {
				if (mode) {
					g.close_blocking(*mode);
				} else {
					g.close_blocking();
				}
			} catch (...) {
				return caught();
			}
			return std::nullopt;
		}
		auto c = start(loop_t.ref(), mode ? g.close(*mode) : g.close());
		wait(c, "close");
		return c->error;
	}
	std::size_t commit_closes() {
		return on_loop([this] { return host->commit_closes(); });
	}
	std::map<std::string, std::pair<std::uint64_t, std::string>> documents(cs::GroupId id) {
		auto& g = *groups.at(id);
		auto r = start(loop_t.ref(), g.read_applied([&g](blob::index_type& ix) {
			group_test::digest out;
			group_test::documents(ix, [&g](const std::string& n, std::uint64_t o, std::size_t l) { return g.files().read(n, o, l); }, out);
			return out.documents;
		}));
		wait(r, "read");
		check(!r->error && r->value, "a read: " + what(r->error));
		return r->value.value_or(std::map<std::string, std::pair<std::uint64_t, std::string>>{});
	}
};

// --- modes (A1) ----------------------------------------------------------------------------

// A group made in `shape`, at rest.
enum class shape { created, checkpointed, dirty };
const char* name(shape s) { return s == shape::created ? "created" : s == shape::checkpointed ? "checkpointed" : "written past its checkpoint"; }
bool make(process& p, cs::GroupId id, shape s) {
	if (!check(!p.open(config(id)), "the open")) { return false; }
	if (s != shape::created && !p.write(id, "P|a|aa")) { return false; }
	if (s == shape::checkpointed && !p.checkpoint(id)) { return false; }
	return p.rests(id, s != shape::dirty);
}

void modes() {
	context = "modes";
	disks d;
	process p(d);
	struct call {
		bool blocking;
		std::optional<cs::Close> mode;
	};
	const call calls[] = {{false, std::nullopt}, {false, cs::Close::now}, {false, cs::Close::deferred}, {true, std::nullopt}, {true, cs::Close::now}, {true, cs::Close::deferred}};
	cs::GroupId id = 100;
	std::vector<cs::GroupId> staged;
	std::map<std::pair<shape, received>, counts> seen;
	for (const auto s : {shape::created, shape::checkpointed, shape::dirty}) {
		for (const auto& c : calls) {
			++id;
			context = std::string("modes, ") + name(s) + ", " + (c.blocking ? "close_blocking" : "close") + "(" + mode_name(c.mode) + ")";
			if (!make(p, id, s)) { continue; }
			const auto before = p.now(id);
			const auto error = p.close(id, c.blocking, c.mode);
			const auto spent = p.now(id) - before;
			check(!error, "the close: " + what(error));
			const auto got = p.store(id);
			check(got == expected(c.mode), std::string("the Store received ") + name(expected(c.mode)) + ", not " + name(got));
			check(!p.in_table(id), "the close left the loop's table");
			std::printf("%s: %s; %s\n", context.c_str(), name(got), spent.show().c_str());
			// Every close of a shape in the same mode costs the same.
			const auto [at, first] = seen.emplace(std::pair{s, got}, spent);
			check(first || at->second == spent, "the same cost as the shape's other " + std::string(name(got)) + " closes: " + at->second.show());
			if (got == received::staged) { staged.push_back(id); }
		}
	}
	// A clean group's close writes nothing in the deferred mode, and only the table record now.
	for (const auto s : {shape::created, shape::checkpointed}) {
		context = std::string("modes, ") + name(s);
		const auto c = seen.find({s, received::committed}), st = seen.find({s, received::staged});
		if (c == seen.end() || st == seen.end()) { continue; }
		check(st->second == counts{}, "a deferred close of a clean group writes and syncs nothing: " + st->second.show());
		check(c->second.dir_syncs == 0 && c->second.dir_mutations == 0, "a clean group's close leaves its directory alone: " + c->second.show());
		check(c->second.host_syncs > 0, "a close made now commits the table record: " + c->second.show());
	}
	// A dirty group's close checkpoints in both modes; only the table record differs.
	{
		context = "modes, written past its checkpoint";
		const auto c = seen.find({shape::dirty, received::committed}), st = seen.find({shape::dirty, received::staged});
		const auto clean = seen.find({shape::created, received::committed});
		if (c != seen.end() && st != seen.end() && clean != seen.end()) {
			check(st->second.dir_syncs > 0 && st->second.dir_syncs == c->second.dir_syncs && st->second.dir_mutations == c->second.dir_mutations,
				"the close checkpoints the same in both modes: " + st->second.show() + " / " + c->second.show());
			check(c->second.host_syncs - st->second.host_syncs == clean->second.host_syncs, "and the close made now adds one table record's syncs: " + c->second.show() + " / " + st->second.show());
		}
	}
	// One commit_closes for every staged record is one table commit: a clean close made now's syncs
	// (its shard and the commit's directory syncs, which journal c49ac00 and 3a2b81c order) plus one
	// per further shard, each record touching at most one.
	context = "modes, commit_closes";
	const auto before = p.now(100);
	const auto committed = p.commit_closes();
	const auto spent = p.now(100) - before;
	check(committed == staged.size(), "commit_closes commits the " + std::to_string(staged.size()) + " staged records: " + std::to_string(committed));
	for (const auto id : staged) { check(p.store(id) == received::committed, "group " + std::to_string(id) + "'s record is committed"); }
	if (const auto clean = seen.find({shape::created, received::committed}); clean != seen.end()) {
		check(spent.host_syncs <= clean->second.host_syncs + staged.size() - 1 && spent.host_syncs < staged.size() * clean->second.host_syncs,
			"in one table commit: " + spent.show() + ", one close made now: " + clean->second.show());
	}
	std::printf("%s: %zu records; host %llu syncs, %llu mutations\n", context.c_str(), committed, (unsigned long long)spent.host_syncs, (unsigned long long)spent.host_mutations);
}

// A failed open's teardown closes the row in the mode the open names. The reopen fails in strata's
// recovery (the application state does not decode) after consensus recovered the group from its
// closed record, so the Worker is not fenced and its close reaches the Store, which closes the
// group into the table again.
void failed_open() {
	disks d;
	process p(d);
	cs::GroupId id = 200;
	for (const auto teardown : {std::optional<cs::Close>{}, std::optional<cs::Close>{cs::Close::now}, std::optional<cs::Close>{cs::Close::deferred}}) {
		++id;
		context = "failed open, teardown " + mode_name(teardown);
		if (!make(p, id, shape::checkpointed)) { continue; }
		check(!p.close(id, false, cs::Close::now), "the first close");
		const auto record = p.groups.at(id)->closed_record();
		p.app.fail_decode.store(true);
		const auto error = p.open(config(id, 0, record), teardown);
		p.app.fail_decode.store(false);
		check(what(error) == "test: the application state does not decode", "the open fails at strata's recovery: " + what(error));
		check(!p.in_table(id) && p.groups.at(id)->fenced(), "the failed open left the loop's table, fenced");
		const auto got = p.store(id);
		check(got == expected(teardown), std::string("the teardown's Store received ") + name(expected(teardown)) + ", not " + name(got));
		std::printf("%s: %s\n", context.c_str(), name(got));
		if (got == received::staged) { check(p.commit_closes() == 1 && p.store(id) == received::committed, "commit_closes commits it"); }
		// The record still stands for the group: it reopens with its closed record and serves its write.
		check(!p.open(config(id, 0, record)), "the reopen");
		check(p.documents(id).size() == 1, "it serves its write");
		check(!p.close(id, false, cs::Close::now), "and closes");
	}
}

// A witness's open and close carry the mode as a group's do. Its consensus group here is a lone
// voter, so it rests at once: the mode's path is the witness's, whatever its role.
void witness() {
	disks d;
	process p(d);
	cs::GroupId id = 300;
	for (const auto mode : {std::optional<cs::Close>{}, std::optional<cs::Close>{cs::Close::now}, std::optional<cs::Close>{cs::Close::deferred}}) {
		++id;
		context = "witness, close(" + mode_name(mode) + ")";
		auto c = config(id);
		p.on_loop([&p, &c] {
			p.witnesses[c.id] = std::make_unique<sg::witness>(*p.lp, sg::witness::config{c.id, c.options, c.identity, std::nullopt});
			return true;
		});
		auto& w = *p.witnesses.at(id);
		auto o = start(p.loop_t.ref(), w.open());
		wait(o, "the witness's open");
		if (!check(!o->error, "the witness opens: " + what(o->error)) || !p.rests(id)) { continue; }
		auto k = start(p.loop_t.ref(), mode ? w.close(*mode) : w.close());
		wait(k, "the witness's close");
		check(!k->error, "the witness closes: " + what(k->error));
		const auto got = p.store(id);
		check(got == expected(mode), std::string("the Store received ") + name(expected(mode)) + ", not " + name(got));
		std::printf("%s: %s\n", context.c_str(), name(got));
		if (got == received::staged) { check(p.commit_closes() == 1 && p.store(id) == received::committed, "commit_closes commits it"); }
	}
	// A witness whose recovery is refused (its founding record names another configuration) tears
	// down in the mode its open names; its Worker is fenced, so no record reaches the Store in either:
	// the table holds the group open, nothing staged.
	for (const auto teardown : {cs::Close::now, cs::Close::deferred}) {
		context = "witness, failed open, teardown " + mode_name(teardown);
		auto c = config(301, 'g');
		p.on_loop([&p, &c] {
			p.witnesses.erase(c.id);  // leaves the loop's table first
			p.witnesses[c.id] = std::make_unique<sg::witness>(*p.lp, sg::witness::config{c.id, c.options, c.identity, std::nullopt});
			return true;
		});
		auto o = start(p.loop_t.ref(), p.witnesses.at(301)->open(teardown));
		wait(o, "the witness's open");
		check(what(o->error) == "stored fixed configuration does not match", "refused: " + what(o->error));
		const auto got = p.store(301);
		check(got == received::open, std::string("no record reached the Store: ") + name(got));
		std::printf("%s: %s\n", context.c_str(), name(got));
	}
}

// --- created (A2) --------------------------------------------------------------------------

constexpr cs::GroupId gid = 7;

// The table holds the created group closed over its founding record: the record's closed hard
// state is the ballot's (term `at`, its own vote, commit 0) under the group's configuration
// (RFTHARD2), and the log forgot the group.
void closed_over_founding(process& p, cs::Term at) {
	const auto [status, manifest, holds] = p.on_loop([&p] {
		const auto entry = p.host->entry(gid);
		return std::tuple{p.host->status(gid), entry ? entry->manifest : std::string(), p.host->driver(0).holds(gid)};
	});
	check(status == j::GroupStatus::closed, "the table holds the group closed");
	const auto hard = cs::encode_closed_hard(cs::HardState{at, 1, 0}, config(gid).options.configuration);
	check(manifest.find(hard) != std::string::npos, "its record carries hard state " + std::to_string(at) + " under its configuration (RFTHARD2)");
	check(!holds, "the log forgot the group, its founding record and ballot with it");
}

// A new process with another fixed configuration is refused with consensus's error; nothing changes.
void refused(disks& d, const std::string& how) {
	for (const char alter : {'g', 'c'}) {
		process p(d);
		const auto error = p.open(config(gid, alter));
		check(what(error) == "stored fixed configuration does not match", how + ", another " + (alter == 'g' ? "configuration" : "cluster") + ": refused, not: " + what(error));
	}
}

// A new process with the group's configuration opens what it closed: no entry, nothing applied,
// the founding membership, elected once past the closed term `at`.
void reopens(disks& d, cs::Term at, const cs::Membership& founding, const std::string& how) {
	process p(d);
	const auto error = p.open(config(gid));
	if (!check(!error, how + ": the reopen: " + what(error)) || !p.rests(gid)) { return; }
	const auto s = p.state(gid);
	check(s && s->term == at + 1 && s->last == 0 && s->committed == 0 && s->membership == founding,
		how + ": elected at " + std::to_string(at + 1) + " with nothing in its log and its founding membership: term " + std::to_string(s ? s->term : 0) + ", last " +
			std::to_string(s ? s->last : 0));
	auto& g = *p.groups.at(gid);
	check(g.applied() == 0 && g.recovered().position == 0 && p.documents(gid).empty(), how + ": nothing applied, no bundle, no document");
	check(!p.close(gid, false, cs::Close::now), how + ": closes again");
}

void created() {
	struct run {
		cs::Close mode;
		bool kill;
	};
	for (const auto r : {run{cs::Close::now, false}, run{cs::Close::now, true}, run{cs::Close::deferred, false}, run{cs::Close::deferred, true}}) {
		const auto how = "created, close(" + mode_name(r.mode) + ")" + (r.kill ? ", killed after it returned" : "");
		context = how;
		disks d;
		std::unique_ptr<disks> killed;
		cs::Term at = 0;
		cs::Membership founding;
		{
			process p(d);
			if (!check(!p.open(config(gid)), "the create") || !p.rests(gid)) { continue; }
			const auto s = p.state(gid);
			at = s->term;
			founding = s->membership;
			check(s->last == 0 && s->committed == 0, "never written: last " + std::to_string(s->last));
			check(!p.close(gid, false, r.mode), "the close");
			const auto record = p.groups.at(gid)->closed_record();
			check(record.has_value(), "the close rested: a closed record for a reopen in this process");
			if (r.kill) { killed = d.killed(); }
			if (r.mode == cs::Close::deferred) {
				check(p.store(gid) == received::staged, "the deferred close staged the record");
				check(p.commit_closes() == 1, "commit_closes commits it");
			}
			closed_over_founding(p, at);
			// The same process reopens it from its closed record: the same term, no election.
			if (!r.kill) {
				check(!p.open(config(gid, 0, record)), "the reopen in this process");
				const auto again = p.state(gid);
				check(again && again->role == cs::Role::Leader && again->term == at && again->last == 0 && again->committed == 0 && again->membership == founding,
					"the reopen resumes term " + std::to_string(at) + " with the same state: term " + std::to_string(again ? again->term : 0));
				check(!p.close(gid, false, cs::Close::now), "and closes again");
				closed_over_founding(p, at);
			}
		}
		auto& after = r.kill ? *killed : d;
		// A deferred close killed before commit_closes: the table holds it open, its log the
		// founding record and the ballot (term `at`), which a new process replays.
		refused(after, how);
		reopens(after, at, founding, how);
		refused(after, how + ", reopened");
	}
}

// --- joined (A1) --------------------------------------------------------------------------

// The second close, started from close_row_hook as the first passes its mode to Driver::close:
// queued on the loop ahead of the Driver's step of the row, it joins that close in flight. A
// header with no hook (the pre-fix code) skips this case.
template <class G>
std::shared_ptr<started<bool>> close_now_in_flight(process& p, G& g) {
	if constexpr (requires { G::close_row_hook; }) {
		std::shared_ptr<started<bool>> second;
		G::close_row_hook = [&](cs::Close taken) {
			if (taken == cs::Close::deferred && !second) { second = start(p.loop_t.ref(), g.close(cs::Close::now)); }
		};
		auto first = start(p.loop_t.ref(), g.close(cs::Close::deferred));
		wait(first, "the deferred close");
		G::close_row_hook = nullptr;
		check(!first->error, "the deferred close: " + what(first->error));
		if (check(second != nullptr, "the deferred close passed its mode to Driver::close")) { wait(second, "the joined close(now)"); }
		return second;
	} else {
		std::printf("%s: skipped, the header has no close_row_hook\n", context.c_str());
		return nullptr;
	}
}

// A close(now) that meets a close(deferred) of the same group in flight returns with the close's
// table record committed: when it starts while the first checkpoints (its capture held), and
// when it starts as the first's Driver::close is pending. Read by value: the table holds the
// record before and after a kill -9 with no commit_closes(), and the reopen serves the write.
void joined() {
	for (const bool in_flight : {false, true}) {
		context = std::string("joined, close(now) while the deferred close ") + (in_flight ? "closes its row" : "checkpoints");
		const cs::GroupId id = in_flight ? 402 : 401;
		disks d;
		std::unique_ptr<disks> killed;
		{
			process p(d);
			if (!make(p, id, shape::dirty)) { continue; }
			auto& g = *p.groups.at(id);
			std::shared_ptr<started<bool>> second;
			if (in_flight) {
				second = close_now_in_flight(p, g);
				if (!second) {
					check(!p.close(id, false, cs::Close::now), "the close");
					continue;
				}
			} else {
				p.app.hold_encode.store(true);
				auto first = start(p.loop_t.ref(), g.close(cs::Close::deferred));
				const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
				while (!p.app.encoding.load() && std::chrono::steady_clock::now() < until) { std::this_thread::sleep_for(std::chrono::microseconds(100)); }
				check(p.app.encoding.load(), "the deferred close's checkpoint captures");
				second = start(p.loop_t.ref(), g.close(cs::Close::now));
				p.on_loop([] { return true; });  // the loop ran the second's first step: it asked for now
				p.app.hold_encode.store(false);
				wait(first, "the deferred close");
				wait(second, "the close(now)");
				check(!first->error, "the deferred close: " + what(first->error));
			}
			check(!second->error, "the close(now): " + what(second->error));
			const auto got = p.store(id);
			check(got == received::committed, std::string("the close(now) returned with the record committed, not ") + name(got));
			std::printf("%s: %s\n", context.c_str(), name(got));
			killed = d.killed();
		}
		process p(*killed);
		const auto got = p.store(id);
		check(got == received::committed, std::string("after a kill -9 with no commit_closes(), the table holds the record: ") + name(got));
		check(!p.open(config(id)), "the reopen");
		check(p.documents(id).size() == 1, "it serves its write");
		check(!p.close(id, false, cs::Close::now), "and closes");
	}
}

// --- busy (A4) ----------------------------------------------------------------------------

namespace gt = group_test;

bool pin_fetched(gt::world& w, cs::NodeId from) {
	return std::any_of(w.fetches.begin(), w.fetches.end(), [&](const gt::fetch_request& f) { return f.from == from && f.name.ends_with("/pin"); });
}
// One round at 1 ms: messages, IO, every loop and chore; fetches answered, a pin's only when
// `pins` (as group_install_bundle_test's pump).
void pump(gt::world& w, bool pins) {
	w.advance(1);
	for (int quiet = 0; quiet < 1000; ++quiet) {
		bool any = !w.net.empty();
		while (!w.net.empty()) {
			auto e = std::move(w.net.front());
			w.net.pop_front();
			w.deliver(std::move(e));
		}
		for (std::size_t i = 0; i < w.fetches.size();) {
			if (!pins && w.fetches[i].name.ends_with("/pin")) {
				++i;
				continue;
			}
			auto f = std::move(w.fetches[i]);
			w.fetches.erase(w.fetches.begin() + std::ptrdiff_t(i));
			w.answer(std::move(f));
			any = true;
		}
		for (auto& [id, x] : w.nodes) {
			if (!x->up()) { continue; }
			while (x->p->held.held()) {
				any = true;
				x->p->held.complete(x->p->held.tickets().front());
				x->run();
			}
			any = x->p->chore_s.run() > 0 || any;
			x->run();
		}
		if (!any) { break; }
	}
}
// The world runs on the test's thread: a loop that spins never returns to it, so past 60 s of
// wall time a watchdog fails the process.
struct watchdog {
	std::atomic<bool> done{false};
	std::thread t;
	explicit watchdog(std::string what)
		: t([this, what = std::move(what)] {
			  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
			  while (!done.load()) {
				  if (std::chrono::steady_clock::now() >= until) {
					  std::fprintf(stderr, "FAIL [%s]: past the deadline (60 s of wall time): the loop spins or waits\n", what.c_str());
					  std::_Exit(1);
				  }
				  std::this_thread::sleep_for(std::chrono::milliseconds(10));
			  }
		  }) {}
	watchdog(const watchdog&) = delete;
	watchdog& operator=(const watchdog&) = delete;
	~watchdog() {
		done.store(true);
		t.join();
	}
};
bool busy_refusal(std::exception_ptr e) {
	try {
		if (e) { std::rethrow_exception(e); }
	} catch (const cs::rejected& r) {
		return r.reason == cs::RejectReason::Busy;
	} catch (...) {}
	return false;
}

// Three voters and a learner whose install flight stays Sending: the leader's pin is never
// answered, and writes land past the flight's bundle, so the leader's checkpoints are refused
// Busy. `waiting`: a host checkpoint waits for the flight's release first, holding the
// checkpoint serializer. The leader's close(now) returns within 1 s of virtual time (the flight
// would hold it for snapshot_timeout, 3.6 s here); the waiting checkpoint answers Busy; the leader
// then reopens from its log and every node's digest equals a replay.
void busy(std::uint64_t seed, bool waiting) {
	context = gt::context = std::string("busy, ") + (waiting ? "a checkpoint waiting on the flight" : "the close's own checkpoint") + ", seed " + std::to_string(seed);
	const watchdog guard(context);
	gt::world w(3, seed);
	std::mt19937_64 gen(seed);
	if (!gt::check(w.settle(), "the cluster settles")) { return; }
	gt::write_and_compact(w, gen, 6);
	auto* l = w.leader();
	if (!gt::check(l != nullptr, "a leader")) { return; }
	auto& j = w.add_joiner(4);
	auto next = gt::membership_at(*l, 3);
	next.members.push_back({j.id, j.id, cs::MemberRole::Learner});
	next.next_incarnation = j.id + 1;
	(void)gt::start(l->p->loop_ref(), l->p->lp->driver().change_membership(gt::gid, next));
	l->run();
	// The flight Sends: the learner holds the image and fetches the pin, which nothing answers.
	for (int r = 0; r < 20000 && !pin_fetched(w, j.id); ++r) { pump(w, false); }
	if (!gt::check(pin_fetched(w, j.id), "the learner fetches the leader's pin")) { return; }
	for (int k = 0; k < 3; ++k) {
		auto s = gt::start(l->p->loop_ref(), l->p->g->propose("P|" + gt::keys[gen() % gt::keys.size()] + "|" + gt::text(gen, 8)));
		for (int r = 0; r < 2000 && !s->done; ++r) { pump(w, false); }
		if (!gt::check(s->done && !s->error, "a write past the flight's bundle: " + gt::what(s ? s->error : nullptr))) { return; }
	}
	if (!gt::check(w.leader() == l && pin_fetched(w, j.id), "the same leader, its flight Sending")) { return; }
	std::shared_ptr<gt::started<cs::CheckpointPublished>> k;
	if (waiting) {
		k = gt::start(l->p->loop_ref(), l->p->g->checkpoint());
		for (int r = 0; r < 100; ++r) { pump(w, false); }
		if (!gt::check(!k->done, "the checkpoint waits for the flight's release: " + gt::what(k->error))) { return; }
	}
	const auto since = w.now;
	const auto wall = std::chrono::steady_clock::now();
	auto c = gt::start(l->p->loop_ref(), l->p->g->close(cs::Close::now));
	while (!c->done && w.now - since < 1000) { pump(w, false); }
	const auto took = w.now - since;
	const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - wall).count();
	std::printf("%s: close(now) %s after %llu ms virtual (%lld ms wall)\n", context.c_str(), c->done ? "returned" : "still waiting", (unsigned long long)took, (long long)wall_ms);
	gt::check(c->done && !c->error, "close(now) returns in under 1 s with the flight Sending: " + (c->done ? gt::what(c->error) : std::string("still waiting")));
	if (waiting) { gt::check(k->done && busy_refusal(k->error), "the waiting checkpoint answers Busy: " + (k->done ? gt::what(k->error) : std::string("still waiting"))); }
	// No checkpoint covered the log: the Store wrote no record, the group stays in the log.
	if (c->done) { gt::check(l->p->host->status(gt::gid) != j::GroupStatus::closed, "the close released the group: no table record"); }
	if (!c->done || (k && !k->done)) {
		// The code under test waits on the flight: let it end, so the world can stop.
		for (int r = 0; r < 40000 && !(c->done && (!k || k->done)); ++r) { pump(w, true); }
		if (!c->done) {
			std::fprintf(stderr, "FAIL [%s]: the close never returned\n", context.c_str());
			std::_Exit(1);
		}
	}
	// The log intact: the closed leader's process stops, the node reopens and replays.
	w.shut(*l, false);
	if (gt::check(w.settle(), "the cluster settles with the leader reopened")) {
		gt::check(l->open(), "the closed leader reopened");
		gt::same_digests(w);
	}
}
void busy() {
	for (const bool waiting : {false, true}) {
		for (const std::uint64_t seed : {1, 2}) { busy(seed, waiting); }
	}
}

}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "";
	if (only.empty() || only == "modes") {
		modes();
		failed_open();
		witness();
	}
	if (only.empty() || only == "modes" || only == "joined") { joined(); }
	if (only.empty() || only == "modes" || only == "busy") { busy(); }
	if (only.empty() || only == "created") { created(); }
	const bool failed = failures || group_test::failures;
	std::printf("group_close_mode %s: %s\n", only.empty() ? "all" : only.c_str(), failed ? "FAIL" : "ok");
	return failed ? 1 : 0;
}
