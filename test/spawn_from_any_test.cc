// strata::spawn_from_any starts a task on a scheduler from any thread in one hop: on the
// scheduler's own thread it takes a spawn's place in the scheduler's order (the group's kick,
// so a chore's schedule is a spawn's), from another thread it runs on the driving thread, and
// it links the task into the scheduler's roots.
#include "strata/core/executor.hh"

#include <atomic>
#include <coroutine>
#include <cstdio>
#include <string>
#include <thread>

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
	if (!ok) {
		std::printf("FAIL: %s\n", what.c_str());
		++failures;
	}
}

task::task<void> mark(std::string& order, char c) {
	order.push_back(c);
	co_return;
}

// On the driving thread, inside a run: spawn A, start T, spawn B; T runs between them.
task::task<void> starts(task::inline_scheduler& s, std::string& order) {
	const auto r = task::scheduler_ref::of(s);
	task::spawn(r, mark(order, 'A'));
	strata::spawn_from_any(r, mark(order, 'T'));
	task::spawn(r, mark(order, 'B'));
	co_return;
}

struct never {
	bool await_ready() const noexcept { return false; }
	void await_suspend(std::coroutine_handle<>) const noexcept {}
	void await_resume() const noexcept {}
};
task::task<void> parked() { co_await never{}; }

// An inline scheduler with a root list, as a host's chore that owns its spawned tasks.
struct rooted {
	task::inline_scheduler s;
	task::root_list list;
	void post(std::coroutine_handle<> h) { s.post(h); }
	void post_call(void (*fn)(void*), void* arg) { s.post_call(fn, arg); }
	std::uint64_t now() const { return s.now(); }
	task::root_list* roots() noexcept { return &list; }
};

}  // namespace

int main() {
	{
		task::inline_scheduler s;
		std::string order;
		task::spawn(task::scheduler_ref::of(s), starts(s, order));
		s.run();
		check(order == "ATB", "inside a run, it takes a spawn's place: " + order);
	}
	{
		task::inline_scheduler s;
		s.run();  // the test thread drives it
		std::string order;
		const auto r = task::scheduler_ref::of(s);
		task::spawn(r, mark(order, 'A'));
		strata::spawn_from_any(r, mark(order, 'T'));
		task::spawn(r, mark(order, 'B'));
		s.run();
		check(order == "ATB", "on the driving thread between runs, it takes a spawn's place: " + order);
	}
	{
		task::inline_scheduler s;
		s.run();
		std::atomic<std::thread::id> ran{};
		auto record = [](std::atomic<std::thread::id>& at) -> task::task<void> {
			at.store(std::this_thread::get_id());
			co_return;
		};
		std::thread other([&] { strata::spawn_from_any(task::scheduler_ref::of(s), record(ran)); });
		other.join();
		check(ran.load() == std::thread::id{}, "from another thread, nothing runs before the driver's step");
		s.run();
		check(ran.load() == std::this_thread::get_id(), "from another thread, it runs on the driving thread");
	}
	{
		rooted c;
		strata::spawn_from_any(task::scheduler_ref::of(c), parked());
		c.s.run();
		check(!c.list.empty(), "the task is one of the scheduler's roots");
		c.list.close();
		c.list.destroy_all();
	}
	std::printf("spawn_from_any: %s\n", failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
