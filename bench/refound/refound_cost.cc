// The re-found's cost (docs/design/refound.md, C6): COUNT lone voters on one host, one loop and
// one chore (inline schedulers, one thread), each over its own PosixIO directory, one journal
// host for all, each with one write. Each is re-founded as a new group (its own id past COUNT, a
// new cluster) and its target opened over the same directory. Two phases, timed apart: the
// re-founds (R, the close with its flushes, the marker, Left) and the targets' opens (the found
// and the unlink). `serial` runs one group's phase at a time, `batched` the whole
// phase at once, so the journal's turns are shared; each re-found and found flushes its own devices. Per phase it prints wall time,
// file syncs and device flushes, in total and per group, and the time spent in the flushes.
// `checkpoint` times an ordinary checkpoint over each group's write, then a close over a second
// write (a checkpointing close), one group at a time, and re-founds nothing (group-close.md).
// `release` times a superseded pin's release with strata applied past its head: each group pins
// its bundle for a flight, checkpoints and writes past that, then the flight ends (untimed before
// it). Before D199 the release commits strata at the write, a head move of its own; from D199 it
// waits, and the next checkpoint, timed after it, releases the pin at its own head.
// `refound_cost COUNT serial|batched|checkpoint|release [full|plain] [root] [host root]`: the directories
// under `root` (a new one under the current directory, removed at the end); the journal's host
// under `host root` when given (another device), else under `root`. The loop names the layout
// (group-close.md, the rule table): one device without `host root`, full in full mode.
#include "../../test/group/blob_app.hh"
#include "../../test/group/group_catalog_borrow.hh"
#include "strata/group/refound.hh"

#include "completion/posix.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace {

namespace cs = kronuz::consensus;
namespace j = kronuz::journal;
namespace sg = strata::group;
namespace fs = std::filesystem;
using group_type = sg::group<blob::app>;

int failures = 0;
bool check(bool ok, const std::string& what) {
	if (!ok) {
		++failures;
		std::cerr << "FAIL: " << what << '\n';
	}
	return ok;
}
std::string why(std::exception_ptr e) {
	if (!e) { return {}; }
	try {
		std::rethrow_exception(e);
	} catch (const std::exception& x) {
		return x.what();
	} catch (...) {}
	return "unknown";
}

// Every file sync, device flush and barrier PosixIO issues, counted apart; flushes and barriers
// also timed.
std::atomic<std::uint64_t> syncs{0}, flushes{0}, flush_ns{0}, barriers{0}, barrier_ns{0};
template <class F>
int timed_flush(F&& call) {
	++flushes;
	const auto t0 = std::chrono::steady_clock::now();
	const int r = call();
	flush_ns += std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
	return r;
}
int counted_fsync(int fd) {
	++syncs;
	return ::fsync(fd);
}
#ifdef __APPLE__
int counted_fcntl(int fd, int command) {
	if (command == F_FULLFSYNC) { return timed_flush([&] { return ::fcntl(fd, command); }); }
	if (command == F_BARRIERFSYNC) {
		++barriers;
		const auto t0 = std::chrono::steady_clock::now();
		const int r = ::fcntl(fd, command);
		barrier_ns += std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
		return r;
	}
	++syncs;
	return ::fcntl(fd, command);
}
#elif defined(__linux__)
int counted_fdatasync(int fd) {
	++syncs;
	return ::fdatasync(fd);
}
int counted_syncfs(int fd) {  // flush_device's call on Linux
	return timed_flush([&] { return ::syncfs(fd); });
}
#endif
j::FlushMode mode = j::FlushMode::full;
std::unique_ptr<j::PosixIO> directory(const fs::path& p) {
	fs::create_directories(p);
	auto io = std::make_unique<j::PosixIO>(p, j::PosixIOOptions{mode, true, true});
#ifdef __APPLE__
	io->replace_sync_calls(&counted_fsync, &counted_fcntl);
#elif defined(__linux__)
	io->replace_sync_calls(&counted_fsync, &counted_fdatasync, nullptr, &counted_syncfs);  // the writeback hint is no sync
#else
	io->replace_sync_calls(&counted_fsync);
#endif
	return io;
}

// The layout the loop names, where strata has `loop::durability` (D199); a build before it has
// none, and flushes as two plain devices.
template <class Loop>
void name_layout(Loop& l, bool one_device, bool full) {
	if constexpr (requires { l.durability.one_device; }) { l.durability = {one_device, full}; }
}

const j::TurnLogOptions turn_options{16 * 1024, 1024, 1, 4, 4096};
const j::AdmissionLimits admission{{256u << 20, 8192}, {256 * 1024, 3}, {64u << 20, 4}, 32, 3};

// A lone voter of node 1 in cluster `cluster`, its journal identity from its id.
group_type::config config(cs::GroupId id, char cluster) {
	group_type::config c;
	c.id = id;
	c.options.configuration.local = 1;
	c.options.configuration.voters = {1};
	c.options.configuration.cluster[0] = cluster;
	c.options.configuration.configuration[0] = 'G';
	c.options.configuration.configuration[1] = cluster;
	c.options.admission = admission;
	c.options.limits.command_bytes = 4096;
	c.options.limits.rpc_bytes = 8192;
	c.options.limits.log_bytes = 64 * 1024;
	c.options.limits.log_entries = 64;
	c.options.limits.control_entries = 4;
	c.options.limits.rpc_entries = 8;
	c.options.timing = cs::Timing{20, 40, 100, 200, 60000};
	c.options.scheduling = cs::WorkerLimits{16, 128};
	for (unsigned b = 0; b < 8; ++b) { c.identity[b] = char(id >> (8 * b)); }
	c.identity[14] = cluster;
	c.identity[15] = 'R';
	return c;
}

}  // namespace

int main(int argc, char** argv) {
	if (argc < 3) {
		std::fprintf(stderr, "usage: refound_cost COUNT serial|batched|checkpoint|release [full|plain] [root] [host root]\n");
		return 2;
	}
	const std::size_t count = std::stoull(argv[1]);
	const bool batched = std::string(argv[2]) == "batched", checkpoints = std::string(argv[2]) == "checkpoint", releases = std::string(argv[2]) == "release";
	mode = argc > 3 && std::string(argv[3]) == "plain" ? j::FlushMode::plain : j::FlushMode::full;
	const fs::path root = argc > 4 ? fs::path(argv[4]) : fs::current_path() / ("refound-cost-" + std::to_string(::getpid()));
	const fs::path host_root = argc > 5 ? fs::path(argv[5]) / ("refound-cost-host-" + std::to_string(::getpid())) : root / "host";
	fs::remove_all(root);
	fs::create_directories(root);
	fs::remove_all(host_root);
	strata::byte_budget storage{std::uint64_t(1) << 40};
	blob::app app;

	task::inline_scheduler loop_s, chore_s;
	auto loop_ref = task::scheduler_ref::of(loop_s), chore_ref = task::scheduler_ref::of(chore_s);
	const auto settle = [&] {
		for (std::size_t ran = 1; ran;) { ran = loop_s.run() + chore_s.run(); }
	};
	const auto wait = [&](const std::function<bool()>& done, const char* what) {
		settle();
		for (int i = 0; i < 100000 && !done(); ++i) {
			loop_s.advance(1'000'000);
			settle();
		}
		if (!done()) {
			std::cerr << "stuck: " << what << '\n';
			std::exit(2);
		}
	};

	j::InlineCompletion inline_io;
	task::cancel_source stop;
	bool turns_done = false, driver_done = false;
	auto host = std::make_unique<j::Host>(std::shared_ptr<j::IO>(directory(host_root)), j::Identity{'R', 'F', 'N', 'D'}, j::HostOptions{1, turn_options});
	auto lp = std::make_unique<sg::loop>(loop_ref, j::completion_ref::of(inline_io), *host, 0, 7);
	name_layout(*lp, argc <= 5, mode == j::FlushMode::full);
	task::spawn(loop_ref, host->driver(0).run(j::completion_ref::of(inline_io), stop.token()), [&](std::exception_ptr) { turns_done = true; });
	task::spawn(loop_ref, lp->run(stop.token()), [&](std::exception_ptr) { driver_done = true; });
	settle();

	// COUNT lone voters, open, one write each (untimed).
	std::vector<group_test::borrowed<group_type>> members(count);
	{
		std::size_t opened = 0, written = 0;
		for (std::size_t i = 0; i < count; ++i) {
			members[i].emplace(*lp, config(cs::GroupId(i + 1), 'A'), directory(root / "groups" / std::to_string(i)), storage, {'r', 'f'}, app, chore_ref);
			task::spawn(loop_ref, members[i]->open(), [&](std::exception_ptr e) {
				check(!e, "open: " + why(e));
				++opened;
			});
		}
		wait([&] { return opened == count; }, "open");
		for (std::size_t i = 0; i < count; ++i) {
			task::spawn(loop_ref, members[i]->propose("P|a|alpha"), [&](std::exception_ptr e, std::optional<sg::answer>) {
				check(!e, "the write: " + why(e));
				++written;
			});
		}
		wait([&] { return written == count; }, "write");
	}
	const auto target_of = [&](std::size_t i) {
		auto c = config(cs::GroupId(count + i + 1), 'B');
		return sg::refound_target{c.id, c.options, c.identity};
	};

	// One phase over every group, one at a time or all at once: wall time, syncs and flushes.
	const auto phase = [&](const char* name, const std::function<void(std::size_t, std::size_t&)>& begin) {
		const auto s0 = syncs.load(), f0 = flushes.load(), n0 = flush_ns.load(), b0 = barriers.load(), bn0 = barrier_ns.load();
		const auto t0 = std::chrono::steady_clock::now();
		std::size_t done = 0;
		const std::size_t step = batched ? count : 1;
		for (std::size_t first = 0; first < count; first += step) {
			const std::size_t last = std::min(count, first + step);
			for (std::size_t i = first; i < last; ++i) { begin(i, done); }
			wait([&] { return done == last; }, name);
		}
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		const auto ds = syncs.load() - s0, df = flushes.load() - f0, db = barriers.load() - b0;
		const double flush_ms = double(flush_ns.load() - n0) / 1e6, barrier_ms = double(barrier_ns.load() - bn0) / 1e6;
		std::printf("%-10s %-10s %-5s %zu groups: %.1f ms (%.3f ms per group), %llu syncs (%.2f per group), %llu device flushes (%.2f per group, %.3f ms per group in them), %llu barriers (%.2f per group, %.3f ms per group in them)\n", name,
			checkpoints ? "checkpoint" : releases ? "release" : batched ? "batched" : "serial", mode == j::FlushMode::full ? "full" : "plain", count, ms, ms / double(count), (unsigned long long)ds, double(ds) / double(count), (unsigned long long)df,
			double(df) / double(count), flush_ms / double(count), (unsigned long long)db, double(db) / double(count), barrier_ms / double(count));
	};

	// Untimed: every group checkpointed, or a write at every group.
	const auto checkpoint_each = [&] {
		std::size_t done = 0;
		for (std::size_t i = 0; i < count; ++i) {
			task::spawn(loop_ref, members[i]->checkpoint(), [&done](std::exception_ptr e, std::optional<cs::CheckpointPublished>) {
				check(!e, "the checkpoint: " + why(e));
				++done;
			});
		}
		wait([&] { return done == count; }, "checkpoint");
	};
	const auto write_each = [&](const char* command) {
		std::size_t written = 0;
		for (std::size_t i = 0; i < count; ++i) {
			task::spawn(loop_ref, members[i]->propose(command), [&written](std::exception_ptr e, std::optional<sg::answer>) {
				check(!e, "the write: " + why(e));
				++written;
			});
		}
		wait([&] { return written == count; }, "write");
	};

	if (releases) {
		// A flight to peer 9 pins each group's bundle at strata's head; a write and a checkpoint
		// supersede it, and a second write applies past that checkpoint.
		checkpoint_each();
		std::vector<cs::SnapshotKey> keys(count);
		for (std::size_t i = 0; i < count; ++i) {
			const auto& b = members[i]->recovered();
			keys[i] = cs::SnapshotKey{b.term, 1, cs::LogBoundary{b.position, b.term}};
			members[i]->install_needed(9, keys[i]);
		}
		settle();
		for (std::size_t i = 0; i < count; ++i) { check(members[i]->strata().manifest().pins.size() == 1, "the flight pins the bundle"); }
		write_each("P|b|beta");
		checkpoint_each();
		write_each("P|c|gamma");
		std::vector<std::uint64_t> flight_pins(count);
		for (std::size_t i = 0; i < count; ++i) { flight_pins[i] = members[i]->strata().manifest().pins.front(); }
		const auto holds = [&](std::size_t i) {
			const auto& pins = members[i]->strata().manifest().pins;
			return std::find(pins.begin(), pins.end(), flight_pins[i]) != pins.end();
		};
		phase("release", [&](std::size_t i, std::size_t& done) {
			const auto head = members[i]->strata().manifest().applied_index;
			members[i]->install_released(9, keys[i], cs::SnapshotReleaseReason::Installed);
			settle();
			const auto moved = members[i]->strata().manifest().applied_index > head;
			check(holds(i) ? !moved : moved, "the release commits strata past its head (before D199), or waits with the head kept");
			++done;
		});
		// The next checkpoint: before D199 an ordinary one (the head already at the write); from
		// D199 the one that moves the head and releases the pin there.
		phase("next", [&](std::size_t i, std::size_t& done) {
			task::spawn(loop_ref, members[i]->checkpoint(), [&done](std::exception_ptr e, std::optional<cs::CheckpointPublished>) {
				check(!e, "the next checkpoint: " + why(e));
				++done;
			});
		});
		for (std::size_t i = 0; i < count; ++i) { check(!holds(i), "the flight's pin is released"); }
	} else if (checkpoints) {
		phase("checkpoint", [&](std::size_t i, std::size_t& done) {
			task::spawn(loop_ref, members[i]->checkpoint(), [&done](std::exception_ptr e, std::optional<cs::CheckpointPublished> p) {
				check(!e && p && p->through > 0, "the checkpoint publishes a new artifact: " + why(e));
				++done;
			});
		});
		std::size_t written = 0;
		for (std::size_t i = 0; i < count; ++i) {
			task::spawn(loop_ref, members[i]->propose("P|b|beta"), [&](std::exception_ptr e, std::optional<sg::answer>) {
				check(!e, "the second write: " + why(e));
				++written;
			});
		}
		wait([&] { return written == count; }, "second write");
		phase("close", [&](std::size_t i, std::size_t& done) {
			task::spawn(loop_ref, members[i]->close(), [&done](std::exception_ptr e) {
				check(!e, "the close: " + why(e));
				++done;
			});
		});
		for (std::size_t i = 0; i < count; ++i) { check(host->status(cs::GroupId(i + 1)) == j::GroupStatus::closed, "the group closed"); }
	} else {
		phase("refound", [&](std::size_t i, std::size_t& done) {
			task::spawn(loop_ref, sg::refound(*members[i].get(), target_of(i)), [&done](std::exception_ptr e, std::optional<cs::LogBoundary>) {
				check(!e, "refound: " + why(e));
				++done;
			});
		});
		phase("open", [&](std::size_t i, std::size_t& done) {
			const auto t = target_of(i);
			members[i].emplace(*lp, group_type::config{t.id, t.options, t.identity}, directory(root / "groups" / std::to_string(i)), storage, {'r', 'f'}, app, chore_ref);
			task::spawn(loop_ref, members[i]->open(), [&done](std::exception_ptr e) {
				check(!e, "the target's open: " + why(e));
				++done;
			});
		});
		for (std::size_t i = 0; i < count; ++i) {
			const auto t = target_of(i);
			check(members[i]->id() == t.id && members[i]->identity() == t.identity && !sg::read_marker(members[i]->files().io()), "the target serves, its marker gone");
			check(host->status(cs::GroupId(i + 1)) == j::GroupStatus::none, "the old group is gone");
		}
	}

	for (auto& m : members) {
		bool closed = false;
		task::spawn(loop_ref, m->close(), [&](std::exception_ptr) { closed = true; });
		wait([&] { return closed; }, "close");
		m.reset();
	}
	stop.request(task::cancel_reason::shutdown);
	for (int i = 0; i < 1000 && !(turns_done && driver_done); ++i) { settle(); }
	lp.reset();
	host.reset();
	fs::remove_all(root);
	fs::remove_all(host_root);
	std::printf("refound_cost: %s\n", failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
