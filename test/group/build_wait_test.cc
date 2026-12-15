// The group's build wait (parallel-ingest D4, "The group's driver"; correctness review C1). A
// lone voter whose index builds its frozen buffers on a worker thread; the worker's first build
// blocks inside its segment's create, so it stays running while the chore ingests past the stall
// (2L): rotate() answers wait and the entry parks on step::build_wait. Then the build ends and
// every write applies, checked by value.
//
// after-park: the build ends once the entry parked; only build_done()'s kick resumes the chore.
// before-park: the build ends, its notifier run, between the item's build_wait answer and the
// park (the STRATA_GROUP_TEST_HOOKS hook): the kick finds the chore running, so only the park's
// re-read of builds_finished() keeps the entry from parking for good.
// checkpoint: the build blocks, then a checkpoint seals; the seal's own build waits queued behind
// it. Item 2 answers seal_wait without running it, 8 writes apply past it, and no segment is
// built off the worker; it completes once the build ends (parallel-ingest "Item 2's lifecycle").
// close: as checkpoint, with a close started while the build blocks; the reopened index holds
// every key at its last version.
// Loop and chore are blocking_schedulers on their own threads, so TSan sees every crossing.
// `group_build_wait_test [after-park|before-park|checkpoint|close]`.
#include "blob_app.hh"
#include "host_io.hh"
#include "oracle.hh"

#include "faultlab/faultfs.h"
#include "strata/core/executor.hh"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace cs = kronuz::consensus;
namespace j = kronuz::journal;
namespace fl = kronuz::faultlab;
namespace sg = strata::group;
using group_test::group_type;

int failures = 0;
std::string context;
bool check(bool ok, const std::string& what) {
	if (!ok && ++failures <= 30) { std::cerr << "FAIL [" << context << "]: " << what << '\n'; }
	return ok;
}

const j::TurnLogOptions turn_options{16 * 1024, 1024, 1, 4, 4096};
const j::AdmissionLimits admission{{256u << 20, 8192}, {256 * 1024, 3}, {64u << 20, 4}, 32, 3};
constexpr cs::GroupId gid = 5;

group_type::config config() {
	group_type::config c;
	c.id = gid;
	c.options.configuration.local = 1;
	c.options.configuration.voters = {1};
	c.options.configuration.cluster[0] = 'C';
	c.options.configuration.configuration[0] = 'G';
	c.options.admission = admission;
	c.options.limits.command_bytes = 4096;
	c.options.limits.rpc_bytes = 8192;
	c.options.limits.log_bytes = 1 << 20;  // room for the writes that reach the stall
	c.options.limits.log_entries = 4096;
	c.options.limits.control_entries = 4;
	c.options.limits.rpc_entries = 8;
	c.options.timing = cs::Timing{20, 40, 100, 200, 60000};
	c.options.scheduling = cs::WorkerLimits{16, 128};
	c.identity = j::Identity{'B', 'W', 'T'};
	return c;
}

template <class T>
struct started {
	std::atomic<bool> done{false};
	std::string error;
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
			} catch (const std::exception& e) {
				to->error = e.what();
			} catch (...) {
				to->error = "unknown";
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

bool until(const std::function<bool()>& done, double seconds = 20) {
	const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
	while (!done()) {
		if (std::chrono::steady_clock::now() > end) { return false; }
		std::this_thread::sleep_for(std::chrono::microseconds(200));
	}
	return true;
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

// The segment builds' executor: one worker thread runs them in post order; other work runs at
// once on the poster's thread. `idle()`: every posted build has run, notifier included.
class worker_executor final : public strata::executor {
public:
	std::unique_ptr<group> open() override { return std::make_unique<eager_group>(); }
	std::unique_ptr<group> open_for(strata::work_kind k) override {
		if (k == strata::work_kind::flush) { return std::make_unique<worker_group>(*this); }
		return open();
	}
	std::uint64_t now() override { return 0; }
	bool sleep_until(std::uint64_t, const task::cancel_token& stop) override { return !stop.requested(); }

	std::atomic<std::thread::id> worker{};
	std::atomic<std::uint64_t> posted{0}, ran{0};
	bool idle() const noexcept { return ran.load() == posted.load(); }

private:
	class eager_group final : public group {
	public:
		void post(work w) override { w(source_.token()); }
		void cancel() noexcept override { source_.request(); }
		void wait() override {}

	private:
		task::cancel_source source_;
	};
	class worker_group final : public group {
	public:
		explicit worker_group(worker_executor& e) : e_(e), t_([this] { loop(); }) {}
		~worker_group() override {
			{
				std::lock_guard l(mu_);
				quit_ = true;
			}
			cv_.notify_all();
			t_.join();
		}
		void post(work w) override {
			e_.posted.fetch_add(1);
			{
				std::lock_guard l(mu_);
				queue_.push_back(std::move(w));
			}
			cv_.notify_all();
		}
		void cancel() noexcept override { source_.request(); }
		void wait() override {
			std::unique_lock l(mu_);
			cv_.wait(l, [&] { return queue_.empty() && !busy_; });
		}

	private:
		void loop() {
			e_.worker.store(std::this_thread::get_id());
			std::unique_lock l(mu_);
			for (;;) {
				cv_.wait(l, [&] { return quit_ || !queue_.empty(); });
				if (queue_.empty()) { return; }  // quit with nothing left: the rest is dropped
				work w = std::move(queue_.front());
				queue_.pop_front();
				busy_ = true;
				l.unlock();
				w(source_.token());
				w = nullptr;
				e_.ran.fetch_add(1);
				l.lock();
				busy_ = false;
				cv_.notify_all();
			}
		}
		worker_executor& e_;
		std::mutex mu_;
		std::condition_variable cv_;
		std::deque<work> queue_;
		bool busy_ = false, quit_ = false;
		task::cancel_source source_;
		std::thread t_;  // last: it starts once the rest is built
	};
};

// The index's directory: a file the worker thread creates while armed blocks until released.
class gated_io final : public kronuz::journal::IO {
public:
	gated_io(fl::io& inner, worker_executor& ex) : inner_(inner), ex_(ex) {}
	std::unique_ptr<kronuz::journal::OwnerLock> acquire_owner(bool create) override { return inner_.acquire_owner(create); }
	std::unique_ptr<kronuz::journal::OwnerLock> acquire_directory_owner() override { return inner_.acquire_directory_owner(); }
	kronuz::journal::FilesystemClass directory_filesystem() const override { return inner_.directory_filesystem(); }
	kronuz::journal::DirectoryTrust directory_trust() const override { return inner_.directory_trust(); }
	std::unique_ptr<kronuz::journal::File> open_existing(std::string_view n) override { return inner_.open_existing(n); }
	std::unique_ptr<kronuz::journal::File> create_exclusive(std::string_view name) override {
		if (name.starts_with("seg-")) { (std::this_thread::get_id() == ex_.worker.load() ? worker_segments : other_segments).fetch_add(1); }
		if (std::this_thread::get_id() == ex_.worker.load() && armed.exchange(false)) {
			blocked.store(true);
			std::unique_lock l(mu_);
			cv_.wait(l, [&] { return released_; });
		}
		return inner_.create_exclusive(name);
	}
	std::unique_ptr<kronuz::journal::File> open_existing_read_only(std::string_view n) override { return inner_.open_existing_read_only(n); }
	void open_existing_read_only_into(std::string_view n, kronuz::journal::File& f) override { inner_.open_existing_read_only_into(n, f); }
	std::unique_ptr<kronuz::journal::File> open_reclaim_candidate_read_only(std::string_view n) override { return inner_.open_reclaim_candidate_read_only(n); }
	bool open_reclaim_candidate_read_only_into(std::string_view n, kronuz::journal::File& f) override { return inner_.open_reclaim_candidate_read_only_into(n, f); }
	void replace(std::string_view a, std::string_view b) override { inner_.replace(a, b); }
	void remove(std::string_view name) override { inner_.remove(name); }
	std::unique_ptr<kronuz::journal::DirectoryCursor> scan_directory() override { return inner_.scan_directory(); }
	std::optional<kronuz::journal::EntryFootprint> entry_footprint(std::string_view name) override { return inner_.entry_footprint(name); }
	void sync_directory() override { inner_.sync_directory(); }
	void flush_device() override { inner_.flush_device(); }

	void release() {
		{
			std::lock_guard l(mu_);
			released_ = true;
		}
		cv_.notify_all();
	}
	std::atomic<bool> armed{true}, blocked{false};
	std::atomic<int> worker_segments{0}, other_segments{0};  // segment files created on the worker, elsewhere

private:
	fl::io& inner_;
	worker_executor& ex_;
	std::mutex mu_;
	std::condition_variable cv_;
	bool released_ = false;
};

enum class mode { after_park, before_park, checkpoint, close };

void run(mode m) {
	const bool before_park = m == mode::before_park;
	const bool sealed = m == mode::checkpoint || m == mode::close;
	context = m == mode::checkpoint ? "checkpoint" : m == mode::close ? "close" : before_park ? "before-park" : "after-park";
	fl::filesystem host_disk, dir;
	fl::io dir_io{dir};
	strata::byte_budget storage{std::uint64_t(1) << 30};
	blob::app app;
	worker_executor builds;  // outlives the index
	gated_io io{dir_io, builds};

	driven loop_t, chore_t;
	j::InlineCompletion inline_io;
	auto host = std::make_unique<j::Host>(std::make_shared<group_test::host_io>(host_disk), j::Identity{'B', 'W', 'H'}, j::HostOptions{1, turn_options});
	auto lp = std::make_unique<sg::loop>(loop_t.ref(), j::completion_ref::of(inline_io), *host, 0, 3);
	task::cancel_source stop;
	std::atomic<bool> turns_done{false}, driver_done{false};
	task::spawn(loop_t.ref(), host->driver(0).run(j::completion_ref::of(inline_io), stop.token()), [&](std::exception_ptr) { turns_done.store(true); });
	task::spawn(loop_t.ref(), lp->run(stop.token()), [&](std::exception_ptr) { driver_done.store(true); });
	blob::index_type::options o;
	o.keyed = true;
	o.storage = &storage;
	o.defer_io = true;  // a host's apply: flush_owed answers, so the chore rotates (Xapiand's mode)
	o.background = &builds;
	o.buffer_share = sealed ? 16384 : 2048;  // sealed: the writes past item 2 stay under rule 4's 2L
	std::optional<blob::index_type> ix;
	ix.emplace(group_type::open_index(io, o, {'b', 'w'}));
	auto g = std::make_unique<group_type>(*lp, config(), io, *ix, app, chore_t.ref());
	loop_t.begin();
	chore_t.begin();
	const auto L = loop_t.ref();

	// The first wait answer: before-park ends the blocked build there and returns once every
	// posted build has run, its notifier too; after-park only counts it.
	std::atomic<int> waits{0};
	sg::before_park = [&] {
		if (waits.fetch_add(1) != 0 || !before_park) { return; }
		io.release();
		until([&] { return builds.idle(); });
	};

	auto op = start(L, g->open());
	check(until([&] { return op->done.load(); }) && op->error.empty(), "the group opens: " + op->error);

	// Writes one at a time until the worker's first build blocks, then a burst past the stall.
	std::map<std::string, std::pair<std::uint64_t, std::string>> want;
	std::vector<std::shared_ptr<started<sg::answer>>> writes;
	int n = 0;
	const auto write = [&] {
		// Mostly new keys, so the buffer grows; every eighth replaces an earlier one.
		const std::string key = "k" + std::to_string(n % 8 == 7 ? n / 2 : n);
		const std::string value = "w" + std::to_string(n++);
		auto& w = want[key];
		w = {w.first + 1, value};
		writes.push_back(start(L, g->propose("P|" + key + "|" + value)));
	};
	while (!io.blocked.load() && n < 4000) {
		write();
		if (!check(until([&] { return writes.back()->done.load(); }), "write " + std::to_string(n) + " answers before the build blocks")) { break; }
	}
	check(io.blocked.load(), "a worker's build blocks inside its segment's create after " + std::to_string(n) + " writes");
	const int first_burst = n;
	std::shared_ptr<started<bool>> closing;
	if (sealed) {
		// The sealed form: item 1 seals while the worker's build blocks; the seal's own build waits
		// queued behind it. Item 2 never runs it: it answers seal_wait and the writes behind it
		// apply past it (parallel-ingest "Item 2's lifecycle").
		for (int i = 0; i < 2; ++i) {
			write();
			check(until([&] { return writes.back()->done.load(); }), "a write before the seal answers");
		}
		const int off_worker = io.other_segments.load();
		auto cp = start(L, g->checkpoint());
		check(until([&] { return waits.load() > 0 || cp->done.load(); }), "the checkpoint's item answers seal_wait");
		check(waits.load() > 0 && !cp->done.load(), "the checkpoint waits for the worker's build");
		const std::size_t from = writes.size();
		for (int i = 0; i < 8; ++i) { write(); }
		const bool past = until([&] {
			for (std::size_t k = from; k < writes.size(); ++k) {
				if (!writes[k]->done.load()) { return false; }
			}
			return true;
		});
		int answered = 0;
		for (std::size_t k = from; k < writes.size(); ++k) { answered += writes[k]->done.load(); }
		check(past && !cp->done.load(), "the 8 writes behind item 2 apply while its seal's builds wait for the worker: " + std::to_string(answered) + " answered");
		check(io.other_segments.load() == off_worker, "no segment is built off the worker while the checkpoint waits: " + std::to_string(io.other_segments.load() - off_worker));
		if (m == mode::close) { closing = start(L, g->close()); }  // waits behind the checkpoint
		const auto applied = g->applied();
		io.release();
		check(until([&] { return cp->done.load(); }) && cp->error.empty(), "the checkpoint completes once the build ends: " + cp->error);
		check(cp->value && cp->value->through < applied, "the sealed commit is at item 1's position, below the writes applied past it");
		check(io.other_segments.load() == off_worker, "the worker built the seal's buffers: " + std::to_string(io.other_segments.load() - off_worker) + " built elsewhere");
	}
	// In waves under admission's limit on calls in flight, until an item answers build_wait.
	for (int wave = 0; wave < 40 && !sealed && waits.load() == 0; ++wave) {
		const std::size_t from = writes.size();
		for (int i = 0; i < 20; ++i) { write(); }
		until([&] {
			if (waits.load() > 0) { return true; }
			for (std::size_t k = from; k < writes.size(); ++k) {
				if (!writes[k]->done.load()) { return false; }
			}
			return true;
		});
	}
	check(waits.load() > 0, "an item answers build_wait (the worker's build runs past the stall)");
	if (m == mode::after_park) {
		// Parked: nothing applies while the build runs.
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		const auto applied = g->applied();
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		check(g->applied() == applied && !writes.back()->done.load(), "the chore stays parked while the build runs");
		io.release();
	}
	const bool all = until([&] {
		for (const auto& w : writes) {
			if (!w->done.load()) { return false; }
		}
		return true;
	});
	check(all, "every write answers once the build ends (" + std::to_string(writes.size()) + " writes, " + std::to_string(waits.load()) + " build waits)");
	std::size_t accepted = 0;
	for (const auto& w : writes) { accepted += w->done.load() && w->error.empty() && w->value && w->value->applied && w->value->applied->result == strata::verdict::accepted; }
	check(accepted == writes.size(), "every write is accepted: " + std::to_string(accepted) + " of " + std::to_string(writes.size()));
	for (const auto& w : writes) {
		if (w->done.load() && !(w->error.empty() && w->value && w->value->applied && w->value->applied->result == strata::verdict::accepted)) {
			std::fprintf(stderr, "  first refused write: error '%s', applied %d, result %d\n", w->error.c_str(), int(w->value && w->value->applied), w->value && w->value->applied ? int(w->value->applied->result) : -1);
			break;
		}
	}
	std::fprintf(stderr, "  builds posted %llu, ran %llu\n", (unsigned long long)builds.posted.load(), (unsigned long long)builds.ran.load());
	if (all && closing) {
		// The close covered every write: the reopened index holds each key at its last version.
		check(until([&] { return closing->done.load(); }) && closing->error.empty(), "close while the build ran: " + closing->error);
		ix->close();
		ix.reset();
		blob::index_type::options r;
		r.keyed = true;
		r.storage = &storage;
		auto again = group_type::open_index(io, r, {'b', 'w'});
		std::size_t at = 0;
		for (const auto& [key, w] : want) {
			const auto found = again.find_key(key);
			at += found && found->second == w.first;
		}
		check(at == want.size(), "after the close, " + std::to_string(at) + " of " + std::to_string(want.size()) + " keys reopen at their last version");
		std::printf("%s: %d writes, %zu accepted, %zu keys at their last version after the reopen\n", context.c_str(), n, accepted, at);
		again.close();
	} else if (all) {
		auto r = start(L, g->read_applied([&](blob::index_type& x) {
			std::map<std::string, std::pair<std::uint64_t, std::string>> out;
			for (const auto& [key, w] : want) {
				const auto found = x.find_key(key);
				const auto stored = x.get(key);
				if (!found || !stored) { continue; }
				const std::string loc(*stored);
				const auto a = loc.find(':'), b = loc.find(':', a + 1);
				out[key] = {found->second, g->files().read(blob::volume_name(std::stoull(loc.substr(0, a))), std::stoull(loc.substr(a + 1, b - a - 1)), std::size_t(std::stoull(loc.substr(b + 1))))};
			}
			return out;
		}));
		check(until([&] { return r->done.load(); }) && r->error.empty(), "the read answers: " + r->error);
		check(r->value == want, "every key reads its last write, at its version");
		std::printf("%s: %d writes (%d before the build blocked), %d build waits, %zu accepted, %zu keys read back\n", context.c_str(), n, first_burst, waits.load(), accepted,
			r->value ? r->value->size() : 0);
	}
	io.release();
	if (!closing) {
		auto c = start(L, g->close());
		check(until([&] { return c->done.load(); }) && c->error.empty(), "close: " + c->error);
	}
	stop.request(task::cancel_reason::shutdown);
	loop_t.wake();
	check(until([&] { return turns_done && driver_done; }), "the loop stops");
	loop_t.end();
	chore_t.end();
	sg::before_park = nullptr;
	g.reset();
	ix.reset();
	lp.reset();
	host.reset();
}

}  // namespace

int main(int argc, char** argv) {
	const std::string which = argc > 1 ? argv[1] : "";
	if (which.empty() || which == "after-park") { run(mode::after_park); }
	if (which.empty() || which == "before-park") { run(mode::before_park); }
	if (which.empty() || which == "checkpoint") { run(mode::checkpoint); }
	if (which.empty() || which == "close") { run(mode::close); }
	if (failures) { std::fprintf(stderr, "FAIL: group_build_wait: %d checks failed\n", failures); }
	return failures ? 1 : 0;
}
