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
// Item 2's lifecycle (parallel-ingest "Item 2's lifecycle"): the checkpoint waits off the chore
// for its seal's builds, then queues item 2.
// checkpoint: the build blocks, then a checkpoint seals; the seal's own build waits queued behind
// it. 8 writes apply while the checkpoint waits, no segment is built off the worker, and it
// completes once the build ends.
// close: as checkpoint, with a close started while the build blocks; the reopened index holds
// every key at its last version.
// later-first: two workers; the seal's build blocks on one, a later buffer's build ends on the
// other and wakes the wait with the seal not ended; the writes keep applying.
// seal-on-jc: the worker is paused; rule 4 runs the seal's queued build on the writer, and its end
// alone completes the checkpoint.
// cancel: the seal's build blocks and the checkpoint's token is cancelled: it does not return
// before the seal's build ends, and the reopened index holds every key.
// fence: the seal's build blocks and the group fences: the checkpoint answers once it ends.
// refill (doc-views-strata A3): waves of 20 writes queue while the chore is held at the first's
// write, then apply in one chore run: the group refills one transaction, allocating nothing (new
// counted) after the run's first entry. Every mode checks the refills, and that a retried entry
// refills it to the same contents.
// Loop and chore are blocking_schedulers on their own threads, so TSan sees every crossing.
// `inline` first: loop and chore are inline_schedulers the test's thread drives while it waits, as
// the A5 bench does; a build's end on the worker then reaches them only through post_call.
// `group_build_wait_test [inline] [after-park|before-park|checkpoint|close|later-first|seal-on-jc|cancel|fence|refill]`.
#include "blob_app.hh"
#include "host_io.hh"
#include "oracle.hh"

#include "faultlab/faultfs.h"
#include "strata/core/command.hh"
#include "strata/core/executor.hh"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

// The allocations a thread makes while it counts: the group's refill window. A sanitizer's
// runtime owns operator new, so its builds count nothing.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define BUILD_WAIT_COUNTS_NEW 0
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define BUILD_WAIT_COUNTS_NEW 0
#endif
#endif
#ifndef BUILD_WAIT_COUNTS_NEW
#define BUILD_WAIT_COUNTS_NEW 1
#endif
namespace {
thread_local bool counting = false;
thread_local std::size_t counted = 0;
}  // namespace
#if BUILD_WAIT_COUNTS_NEW
void* operator new(std::size_t n) {
	if (counting) { ++counted; }
	if (void* p = std::malloc(n ? n : 1)) { return p; }
	throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
#endif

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

// With `inline`, the test's thread drives loop and chore while it waits (never from inside them).
std::function<void()> pump;
thread_local bool pumping = false;
bool until(const std::function<bool()>& done, double seconds = 20) {
	const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
	while (!done()) {
		if (std::chrono::steady_clock::now() > end) { return false; }
		if (pump && !pumping) {
			pumping = true;
			pump();
			pumping = false;
			std::this_thread::sleep_for(std::chrono::microseconds(20));
		} else {
			std::this_thread::sleep_for(std::chrono::microseconds(200));
		}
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
	explicit worker_executor(int threads = 1) : threads_(threads) {}
	std::unique_ptr<group> open_for(strata::work_kind k) override {
		if (k == strata::work_kind::flush) { return std::make_unique<worker_group>(*this); }
		return open();
	}
	std::uint64_t now() override { return 0; }
	bool sleep_until(std::uint64_t, const task::cancel_token& stop) override { return !stop.requested(); }

	std::atomic<std::uint64_t> posted{0}, ran{0};
	std::atomic<bool> paused{false};  // the workers take no task while set
	bool idle() const noexcept { return ran.load() == posted.load(); }
	static bool on_worker() noexcept { return worker_thread; }
	void resume() {
		paused.store(false);
		wake();
	}

private:
	static inline thread_local bool worker_thread = false;
	int threads_;
	std::function<void()> wake = [] {};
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
		explicit worker_group(worker_executor& e) : e_(e) {
			e_.wake = [this] { cv_.notify_all(); };
			for (int i = 0; i < e_.threads_; ++i) { t_.emplace_back([this] { loop(); }); }
		}
		~worker_group() override {
			{
				std::lock_guard l(mu_);
				quit_ = true;
			}
			cv_.notify_all();
			for (auto& t : t_) { t.join(); }
			e_.wake = [] {};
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
			worker_thread = true;
			std::unique_lock l(mu_);
			for (;;) {
				cv_.wait(l, [&] { return quit_ || (!queue_.empty() && !e_.paused.load()); });
				if (queue_.empty() || (quit_ && e_.paused.load())) { return; }  // quit: the rest is dropped
				work w = std::move(queue_.front());
				queue_.pop_front();
				++busy_;
				l.unlock();
				w(source_.token());
				w = nullptr;
				e_.ran.fetch_add(1);
				l.lock();
				--busy_;
				cv_.notify_all();
			}
		}
		worker_executor& e_;
		std::mutex mu_;
		std::condition_variable cv_;
		std::deque<work> queue_;
		int busy_ = 0;
		bool quit_ = false;
		task::cancel_source source_;
		std::vector<std::thread> t_;  // last: they start once the rest is built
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
		if (name.starts_with("seg-")) { (worker_executor::on_worker() ? worker_segments : other_segments).fetch_add(1); }
		if (const int d = later_delay_ms.load(); d > 0 && worker_executor::on_worker() && name.starts_with("seg-") && !armed.load()) {
			std::this_thread::sleep_for(std::chrono::milliseconds(d));  // a later build slow to end
		}
		if (worker_executor::on_worker() && name.starts_with("seg-") && armed.exchange(false)) {
			if (const int d = gate_delay_ms.load(); d > 0) { std::this_thread::sleep_for(std::chrono::milliseconds(d)); }  // a worker slow between its claim and the gate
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
	std::atomic<int> gate_delay_ms{0}, later_delay_ms{0};
	std::atomic<int> worker_segments{0}, other_segments{0};  // segment files created on the worker, elsewhere

private:
	fl::io& inner_;
	worker_executor& ex_;
	std::mutex mu_;
	std::condition_variable cv_;
	bool released_ = false;
};

enum class mode { after_park, before_park, checkpoint, close, later_first, seal_on_jc, cancel, fence, refill };
const char* const mode_names[] = {"after-park", "before-park", "checkpoint", "close", "later-first", "seal-on-jc", "cancel", "fence", "refill"};

bool inline_drive = false;

void run(mode m, int gate_delay_ms = 0, int later_delay_ms = 0) {
	const bool before_park = m == mode::before_park;
	const bool sealed = m == mode::checkpoint || m == mode::close;
	const bool waiting = m >= mode::later_first && m <= mode::fence;  // the seal's own build blocks or waits (item 2's states)
	const bool refill = m == mode::refill;
	context = std::string(inline_drive ? "inline " : "") + mode_names[int(m)] + (gate_delay_ms ? " slow-gate" : "") + (later_delay_ms ? " slow-later-" + std::to_string(later_delay_ms) : "");
	fl::filesystem host_disk, dir;
	fl::io dir_io{dir};
	strata::byte_budget storage{std::uint64_t(1) << 30};
	blob::app app;
	worker_executor builds(m == mode::later_first ? 2 : 1);  // outlives the index
	gated_io io{dir_io, builds};
	io.gate_delay_ms.store(gate_delay_ms);
	io.later_delay_ms.store(later_delay_ms);

	driven loop_t, chore_t;
	task::inline_scheduler loop_i, chore_i;
	const auto L = inline_drive ? task::scheduler_ref::of(loop_i) : loop_t.ref();
	const auto C = inline_drive ? task::scheduler_ref::of(chore_i) : chore_t.ref();
	if (inline_drive) {
		pump = [&] {
			loop_i.run();
			chore_i.run();
			loop_i.run();
		};
	}
	j::InlineCompletion inline_io;
	auto host = std::make_unique<j::Host>(std::make_shared<group_test::host_io>(host_disk), j::Identity{'B', 'W', 'H'}, j::HostOptions{1, turn_options});
	auto lp = std::make_unique<sg::loop>(L, j::completion_ref::of(inline_io), *host, 0, 3);
	task::cancel_source stop;
	std::atomic<bool> turns_done{false}, driver_done{false};
	task::spawn(L, host->driver(0).run(j::completion_ref::of(inline_io), stop.token()), [&](std::exception_ptr) { turns_done.store(true); });
	task::spawn(L, lp->run(stop.token()), [&](std::exception_ptr) { driver_done.store(true); });
	blob::index_type::options o;
	o.keyed = true;
	o.storage = &storage;
	o.defer_io = true;  // a host's apply: flush_owed answers, so the chore rotates (Xapiand's mode)
	o.background = &builds;
	// sealed: the writes past item 1 stay under rule 4's 2L; later-first: one rotation under it.
	o.buffer_share = m == mode::later_first ? 4096 : sealed || (waiting && m != mode::seal_on_jc) ? 16384 : 2048;
	std::optional<blob::index_type> ix;
	ix.emplace(group_type::open_index(io, o, {'b', 'w'}));
	auto g = std::make_unique<group_type>(*lp, config(), io, *ix, app, C);
	if (!inline_drive) {
		loop_t.begin();
		chore_t.begin();
	}

	// The first wait answer: before-park ends the blocked build there and returns once every
	// posted build has run, its notifier too; after-park only counts it.
	std::atomic<int> waits{0}, seal_waits{0}, rewakes{0};
	sg::seal_wait_hook = [&](int at) { (at == 0 ? seal_waits : at == 1 ? rewakes : waits).fetch_add(at == 2 ? 0 : 1); };
	if (waiting || refill) { io.armed.store(false); }

	// The group's one transaction: each fill's allocations (new counted on the chore), and each
	// writing entry's first fill encoded, which a retry must refill to.
	struct {
		std::mutex mu;
		const void* tx = nullptr;
		bool one = true;
		std::size_t fills = 0, refills = 0, refill_news = 0, retries = 0, retries_same = 0;
		std::map<std::uint64_t, std::string> first;
	} fills;
	std::atomic<bool> hold{false};  // refill: the chore waits at a write while set
	app.before_write = [&](const sg::entry&) {
		while (hold.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
		counted = 0;
		counting = true;
	};
	app.wrote = [&](const sg::entry& e, const blob::transaction& t, bool writes, bool refilled) {
		counting = false;
		const std::size_t news = counted;
		if (!writes) { return; }
		std::string bytes = strata::command::encode(t);
		const std::lock_guard l(fills.mu);
		if (fills.tx && fills.tx != &t) { fills.one = false; }
		fills.tx = &t;
		++fills.fills;
		if (refilled) {
			++fills.refills;
			fills.refill_news += news;
		}
		const auto [it, fresh] = fills.first.try_emplace(e.index, std::move(bytes));
		if (!fresh) {
			++fills.retries;
			fills.retries_same += it->second == strata::command::encode(t);
		}
	};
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
	for (int i = 0; waiting && i < 4; ++i) {
		write();
		check(until([&] { return writes.back()->done.load(); }), "a write before the seal answers");
	}
	while (!waiting && !refill && !io.blocked.load() && n < 4000) {
		write();
		// The worker may claim its build and stall before the gate: a write parked behind it answers at the release.
		if (!check(until([&] { return writes.back()->done.load() || io.blocked.load(); }), "write " + std::to_string(n) + " answers or the build blocks")) { break; }
	}
	check(waiting || refill || io.blocked.load(), "a worker's build blocks inside its segment's create after " + std::to_string(n) + " writes");
	const int first_burst = n;
	std::shared_ptr<started<bool>> closing;
	const auto all_done = [&](std::size_t from) {
		return until([&] {
			for (std::size_t k = from; k < writes.size(); ++k) {
				if (!writes[k]->done.load()) { return false; }
			}
			return true;
		});
	};
	if (refill) {
		// Each wave queues behind the held chore, then applies in one run.
		for (int wave = 0; wave < 4; ++wave) {
			const std::size_t from = writes.size();
			hold.store(true);
			for (int i = 0; i < 20; ++i) { write(); }
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			hold.store(false);
			check(all_done(from), "wave " + std::to_string(wave) + "'s 20 writes answer");
		}
	}
	if (waiting) {
		// The seal's own build blocks on a worker (paused: stays queued); the checkpoint waits off
		// the chore, item 2 not queued.
		check(until([&] { return builds.idle(); }), "no build runs before the seal");
		if (m == mode::seal_on_jc) {
			builds.paused.store(true);
		} else {
			io.armed.store(true);
		}
		task::cancel_source cancel;
		if (m == mode::cancel) { cancel.request(task::cancel_reason::shutdown); }
		const int off_worker = io.other_segments.load();
		auto cp = start(L, g->checkpoint(cancel.token()));
		check(until([&] { return seal_waits.load() > 0 || cp->done.load(); }), "the checkpoint waits for its seal's build");
		check(seal_waits.load() > 0 && !cp->done.load(), "the checkpoint waits off the chore: " + cp->error);
		if (m == mode::later_first) {
			// A later buffer rotates; its build ends on the other worker first. The writes stop at
			// its rotation, so the 8 below fit the next buffer however late that build ends: one more
			// rotation would pass rule 4's 2L, which waits for the blocked seal.
			check(until([&] { return io.blocked.load(); }), "the seal's build blocks on a worker");
			const auto seal_posted = builds.posted.load();
			while (builds.posted.load() == seal_posted && n < 4000) {
				write();
				if (!check(until([&] { return writes.back()->done.load(); }), "a write past item 1 answers")) { break; }
			}
			check(until([&] { return rewakes.load() > 0; }), "a later build's end wakes the wait with the seal not ended (" + std::to_string(n) + " writes)");
			const std::size_t from = writes.size();
			for (int i = 0; i < 8; ++i) { write(); }
			check(all_done(from) && !cp->done.load(), "8 writes apply after the early wake while the seal's build blocks");
			io.release();
			check(until([&] { return cp->done.load(); }) && cp->error.empty(), "the checkpoint completes once the seal's build ends: " + cp->error);
		} else if (m == mode::seal_on_jc) {
			// Past 2L, rule 4 runs the queued builds on the writer, the seal's first.
			while (!cp->done.load() && n < 4000) {
				write();
				if (!check(until([&] { return writes.back()->done.load(); }), "a write past item 1 answers")) { break; }
			}
			check(until([&] { return cp->done.load(); }, 5) && cp->error.empty(), "the seal's build on the writer completes the checkpoint, the worker paused: " + cp->error);
			check(io.other_segments.load() > off_worker, "rule 4 built off the worker");
			builds.resume();
		} else {
			check(until([&] { return io.blocked.load(); }), "the seal's build blocks on a worker");
			if (m == mode::fence) { g->fenced("test: fenced while a checkpoint waits"); }
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			check(!cp->done.load(), "the checkpoint does not return before its seal's build ends");
			io.release();
			check(until([&] { return cp->done.load(); }), "the checkpoint answers once the seal's build ends");
			if (m == mode::fence) {
				check(!cp->error.empty(), "the fenced checkpoint answers an error");
			} else {
				// Cancelled: the seal committed all the same; the close covers the rest.
				closing = start(L, g->close());
			}
		}
	}
	if (sealed) {
		// The sealed form: item 1 seals while the worker's build blocks; the seal's own build waits
		// queued behind it. The checkpoint waits off the chore, item 2 not queued, and the writes
		// apply meanwhile (parallel-ingest "Item 2's lifecycle").
		for (int i = 0; i < 2; ++i) {
			write();
			check(until([&] { return writes.back()->done.load(); }), "a write before the seal answers");
		}
		const int off_worker = io.other_segments.load();
		auto cp = start(L, g->checkpoint());
		check(until([&] { return seal_waits.load() > 0 || cp->done.load(); }), "the checkpoint waits for its seal's build");
		check(seal_waits.load() > 0 && !cp->done.load(), "the checkpoint waits for the worker's build");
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
		check(past && !cp->done.load(), "the 8 writes after item 1 apply while its seal's builds wait for the worker: " + std::to_string(answered) + " answered");
		check(io.other_segments.load() == off_worker, "no segment is built off the worker while the checkpoint waits: " + std::to_string(io.other_segments.load() - off_worker));
		if (m == mode::close) { closing = start(L, g->close()); }  // waits behind the checkpoint
		const auto applied = g->applied();
		io.release();
		check(until([&] { return cp->done.load(); }) && cp->error.empty(), "the checkpoint completes once the build ends: " + cp->error);
		check(cp->value && cp->value->through < applied, "the sealed commit is at item 1's position, below the writes applied past it");
		check(io.other_segments.load() == off_worker, "the worker built the seal's buffers: " + std::to_string(io.other_segments.load() - off_worker) + " built elsewhere");
	}
	// In waves under admission's limit on calls in flight, until an item answers build_wait.
	for (int wave = 0; wave < 40 && !sealed && !waiting && !refill && waits.load() == 0; ++wave) {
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
	check(waiting || sealed || refill || waits.load() > 0, "an item answers build_wait (the worker's build runs past the stall)");
	if (m == mode::after_park) {
		// Parked: nothing applies while the build runs.
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		const auto applied = g->applied();
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		check(g->applied() == applied && !writes.back()->done.load(), "the chore stays parked while the build runs");
		io.release();
	}
	bool all = until([&] {
		for (const auto& w : writes) {
			if (!w->done.load()) { return false; }
		}
		return true;
	});
	if (m == mode::fence) {
		io.release();
		auto c = start(L, g->close());
		check(until([&] { return c->done.load(); }), "close after the fence answers");
		std::printf("fence: the checkpoint answered '%s'\n", "group_fenced");
		closing = c;
		all = false;
	}
	check(all || m == mode::fence, "every write answers once the build ends (" + std::to_string(writes.size()) + " writes, " + std::to_string(waits.load()) + " build waits)");
	std::size_t accepted = 0;
	for (const auto& w : writes) { accepted += w->done.load() && w->error.empty() && w->value && w->value->applied && w->value->applied->result == strata::verdict::accepted; }
	check(m == mode::fence || accepted == writes.size(), "every write is accepted: " + std::to_string(accepted) + " of " + std::to_string(writes.size()));
	for (const auto& w : writes) {
		if (w->done.load() && !(w->error.empty() && w->value && w->value->applied && w->value->applied->result == strata::verdict::accepted)) {
			std::fprintf(stderr, "  first refused write: error '%s', applied %d, result %d\n", w->error.c_str(), int(w->value && w->value->applied), w->value && w->value->applied ? int(w->value->applied->result) : -1);
			break;
		}
	}
	std::fprintf(stderr, "  builds posted %llu, ran %llu\n", (unsigned long long)builds.posted.load(), (unsigned long long)builds.ran.load());
	{
		const std::lock_guard l(fills.mu);
		check(fills.one, "every fill is the group's one transaction");
		check(fills.refill_news == 0, "a refill allocates nothing: " + std::to_string(fills.refill_news) + " news in " + std::to_string(fills.refills) + " refills");
		check(fills.retries_same == fills.retries, "a retried entry refills to the same contents: " + std::to_string(fills.retries_same) + " of " + std::to_string(fills.retries));
		if (refill) {
			check(fills.refills * 2 >= fills.fills, "most fills are refills: " + std::to_string(fills.refills) + " of " + std::to_string(fills.fills));
			check(fills.retries > 0, "an entry is retried (a rotation's flush_owed)");
		}
		std::printf("%s: %zu fills, %zu refills (%zu news%s), %zu retries (%zu the same)\n", context.c_str(), fills.fills, fills.refills, fills.refill_news,
			BUILD_WAIT_COUNTS_NEW ? "" : ", not counted under a sanitizer", fills.retries, fills.retries_same);
	}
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
	if (!inline_drive) { loop_t.wake(); }
	check(until([&] { return turns_done && driver_done; }), "the loop stops");
	if (!inline_drive) {
		loop_t.end();
		chore_t.end();
	}
	pump = nullptr;
	app.before_write = nullptr;
	app.wrote = nullptr;
	sg::before_park = nullptr;
	sg::seal_wait_hook = nullptr;
	g.reset();
	ix.reset();
	lp.reset();
	host.reset();
}

}  // namespace

int main(int argc, char** argv) {
	int a = 1;
	if (argc > a && std::string(argv[a]) == "inline") {
		inline_drive = true;
		++a;
	}
	const std::string which = argc > a ? argv[a] : "";
	if (which.empty() || which == "after-park") { run(mode::after_park); }
	if (which.empty() || which == "after-park-slow") { run(mode::after_park, 20); }  // 20 ms between the claim and the gate
	if (which.empty() || which == "before-park") { run(mode::before_park); }
	if (which.empty() || which == "checkpoint") { run(mode::checkpoint); }
	if (which.empty() || which == "close") { run(mode::close); }
	for (int k = int(mode::later_first); k <= int(mode::fence); ++k) {
		if (which.empty() || which == mode_names[k]) { run(mode(k)); }
	}
	if (!inline_drive && (which.empty() || which == "refill")) { run(mode::refill); }  // the hold blocks the chore's thread
	if (which.empty() || which == "later-first-slow") {  // the later build's create takes 3 ms, 30 ms
		run(mode::later_first, 0, 3);
		run(mode::later_first, 0, 30);
	}
	if (failures) { std::fprintf(stderr, "FAIL: group_build_wait: %d checks failed\n", failures); }
	return failures ? 1 : 0;
}
