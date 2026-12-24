// A5 of docs/design/parallel-ingest.md: a lone-voter strata::group on prospect's search layout
// applying a corpus's documents, a checkpoint every `commit_every` acknowledged documents and one
// at the end, with segment builds and merges on a WorkPool of `threads` workers. Built by
// test/group/ingest_bench.sh against any strata commit (the bench uses only the group's public
// API, so main and the branch run the same source). The loop and the chore are inline schedulers
// this thread drives, so the main thread is JC plus the loop; the device is in-memory faultfs,
// so the run measures CPU, not fsync.
//   group_ingest_bench NDJSON DOCS THREADS PER_GROUP [PER_ENTRY [COMMIT_EVERY [LABEL]]]
// Prints one `row` line: documents a second, wall, main-thread and worker CPU, and the phases.
#include "host_io.hh"

#include "faultlab/faultfs.h"
#include "prospect/index.hh"
#include "strata/core/work_pool_executor.hh"
#include "strata/group/group.hh"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace {

namespace cs = kronuz::consensus;
namespace j = kronuz::journal;
namespace fl = kronuz::faultlab;
namespace sg = strata::group;

// The index's directory, counting segment files created: all, and on the writer's (main) thread.
// A creates every one there; B, those of the builds the writer runs itself: rule 4's claims, the
// one-item form's drain and a synchronous caller's. It counts files, not claims.
class counting_io final : public j::IO {
public:
	explicit counting_io(fl::filesystem& fs) : inner_(fs) {}
	std::unique_ptr<j::OwnerLock> acquire_owner(bool create) override { return inner_.acquire_owner(create); }
	std::unique_ptr<j::OwnerLock> acquire_directory_owner() override { return inner_.acquire_directory_owner(); }
	j::FilesystemClass directory_filesystem() const override { return inner_.directory_filesystem(); }
	j::DirectoryTrust directory_trust() const override { return inner_.directory_trust(); }
	std::unique_ptr<j::File> open_existing(std::string_view n) override { return inner_.open_existing(n); }
	std::unique_ptr<j::File> create_exclusive(std::string_view name) override {
		if (name.starts_with("seg-")) {
			segments.fetch_add(1, std::memory_order_relaxed);
			if (std::this_thread::get_id() == main_thread) { writer_segments.fetch_add(1, std::memory_order_relaxed); }
		}
		return inner_.create_exclusive(name);
	}
	std::unique_ptr<j::File> open_existing_read_only(std::string_view n) override { return inner_.open_existing_read_only(n); }
	void open_existing_read_only_into(std::string_view n, j::File& f) override { inner_.open_existing_read_only_into(n, f); }
	std::unique_ptr<j::File> open_reclaim_candidate_read_only(std::string_view n) override { return inner_.open_reclaim_candidate_read_only(n); }
	bool open_reclaim_candidate_read_only_into(std::string_view n, j::File& f) override { return inner_.open_reclaim_candidate_read_only_into(n, f); }
	void replace(std::string_view a, std::string_view b) override { inner_.replace(a, b); }
	void remove(std::string_view name) override { inner_.remove(name); }
	std::unique_ptr<j::DirectoryCursor> scan_directory() override { return inner_.scan_directory(); }
	std::optional<j::EntryFootprint> entry_footprint(std::string_view name) override { return inner_.entry_footprint(name); }
	void sync_directory() override { inner_.sync_directory(); }
	void flush_device() override { inner_.flush_device(); }
	const std::thread::id main_thread = std::this_thread::get_id();
	std::atomic<std::uint64_t> segments{0}, writer_segments{0};

private:
	fl::io inner_;
};

// The p-th percentile of `v` (sorted in place), 0 when empty.
double percentile(std::vector<double>& v, double p) {
	if (v.empty()) { return 0; }
	std::sort(v.begin(), v.end());
	return v[std::min(v.size() - 1, std::size_t(p * double(v.size() - 1) + 0.5))];
}

[[noreturn]] void die(const std::string& what) {
	std::fprintf(stderr, "FAIL: %s\n", what.c_str());
	std::exit(1);
}
std::string what(std::exception_ptr e) {
	if (!e) { return "no error"; }
	try {
		std::rethrow_exception(e);
	} catch (const cs::rejected& x) {
		return std::string(x.what()) + " (reason " + std::to_string(int(x.reason)) + ")";
	} catch (const std::exception& x) {
		return x.what();
	} catch (...) {}
	return "unknown";
}

// One flat JSON object's members: strings become split text fields with positions, numbers a
// one-term field and an 8-byte big-endian value slot. The key is "id" when present, else the line.
struct doc_spec {
	std::string key, stored;
	std::vector<std::pair<std::uint32_t, std::string>> texts, terms;
	std::vector<prospect::slot_value> values;
};
struct corpus {
	std::vector<strata::field_declaration> fields;
	std::map<std::string, std::uint32_t> by_name;
	std::vector<doc_spec> docs;

	std::uint32_t field(const std::string& name, bool text) {
		auto [it, fresh] = by_name.try_emplace(name, std::uint32_t(fields.size()));
		if (fresh) { fields.push_back({name, strata::field_role::indexed, text ? strata::field_postings::positions : strata::field_postings::docs, false}); }
		return it->second;
	}
	void add(const std::string& line, std::size_t n) {
		doc_spec d;
		d.stored = line;
		std::size_t i = line.find('{');
		auto ws = [&] { while (i < line.size() && (line[i] == ' ' || line[i] == ',' || line[i] == '\t')) { ++i; } };
		auto str = [&] {
			std::string s;
			for (++i; i < line.size() && line[i] != '"'; ++i) {
				if (line[i] == '\\' && i + 1 < line.size()) { ++i; }
				s += line[i];
			}
			++i;
			return s;
		};
		if (i == std::string::npos) { die("not a JSON object: " + line.substr(0, 80)); }
		++i;
		for (ws(); i < line.size() && line[i] != '}'; ws()) {
			if (line[i] != '"') { die("unexpected JSON: " + line.substr(0, 80)); }
			const std::string name = str();
			for (ws(); i < line.size() && line[i] == ':'; ++i) {}
			ws();
			if (line[i] == '"') {
				const std::string v = str();
				if (name == "id") { d.key = v; }
				d.texts.emplace_back(field(name, true), v);
			} else {
				const std::size_t end = line.find_first_of(",}", i);
				const std::string v = line.substr(i, end - i);
				i = end;
				const auto f = field(name, false);
				d.terms.emplace_back(f, v);
				std::uint64_t x = std::uint64_t(std::strtoll(v.c_str(), nullptr, 10)) ^ (std::uint64_t(1) << 63);
				std::string be(8, '\0');
				for (int b = 7; b >= 0; --b, x >>= 8) { be[std::size_t(b)] = char(x & 0xff); }
				d.values.push_back({f, std::move(be)});
			}
		}
		if (d.key.empty()) { d.key = "d" + std::to_string(n); }
		docs.push_back(std::move(d));
	}
};

// The application: "D|first|count" replaces those documents by key; no file effects, no state.
struct app {
	using layout = prospect::search_layout;
	struct state {};
	const corpus* c = nullptr;

	void effects(const state&, const sg::entry&, sg::file_set&) {}
	// Fills `t` (cleared, its capacity kept); its views are the corpus's bytes, alive for the run.
	bool transaction(const state&, const sg::entry& e, prospect::transaction& t) const {
		if (e.kind != cs::EntryKind::Command || e.command.size() < 2 || e.command[0] != 'D') { return false; }
		const std::string cmd(e.command);
		const auto bar = cmd.find('|', 2);
		const std::size_t first = std::stoull(cmd.substr(2, bar - 2)), count = std::stoull(cmd.substr(bar + 1));
		t.fields = c->fields;
		t.ops.reserve(count);
		for (std::size_t n = first; n < first + count; ++n) {
			const doc_spec& d = c->docs[n];
			prospect::operation op;
			op.type = prospect::operation::replace_key;
			op.key = d.key;
			op.doc.key = d.key;
			for (const auto& [f, text] : d.texts) {
				auto& part = op.doc.field(strata::field_ref::declared(f));
				part.text = text;
				part.split_text = true;
			}
			for (const auto& [f, term] : d.terms) { op.doc.field(strata::field_ref::declared(f)).text = term; }
			op.doc.values = d.values;
			op.doc.stored = d.stored;
			t.ops.push_back(std::move(op));
		}
		return true;
	}
	void advance(state&, const sg::entry&) {}
	std::string encode(const state&) { return {}; }
	state decode(std::string_view) { return {}; }
};
using group_type = sg::group<app>;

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
	c.options.limits.log_bytes = 1 << 20;  // 1,024 entries between checkpoints, as a host's are thousands
	c.options.limits.log_entries = 1024;
	c.options.limits.control_entries = 4;
	c.options.limits.rpc_entries = 8;
	c.options.timing = cs::Timing{20, 40, 100, 200, 60000};
	c.options.scheduling = cs::WorkerLimits{16, 128};
	c.identity = j::Identity{'I', 'B'};
	return c;
}

template <class T>
struct started {
	bool done = false;
	std::exception_ptr error;
	std::optional<T> value;
};
template <class T>
std::shared_ptr<started<T>> start(task::scheduler_ref on, task::task<T> work) {
	auto s = std::make_shared<started<T>>();
	task::spawn(on, std::move(work), [s](std::exception_ptr e, std::optional<T> v) {
		s->done = true;
		s->error = e;
		s->value = std::move(v);
	});
	return s;
}
std::shared_ptr<started<bool>> start(task::scheduler_ref on, task::task<void> work) {
	auto wrap = [](task::task<void> w) -> task::task<bool> {
		co_await std::move(w);
		co_return true;
	};
	return start(on, wrap(std::move(work)));
}

double cpu_s(clockid_t id) {
	timespec t{};
	clock_gettime(id, &t);
	return double(t.tv_sec) + double(t.tv_nsec) * 1e-9;
}
using steady = std::chrono::steady_clock;
double since(steady::time_point t) { return std::chrono::duration<double>(steady::now() - t).count(); }

}  // namespace

int main(int argc, char** argv) {
	if (argc < 5) { die("usage: group_ingest_bench NDJSON DOCS THREADS PER_GROUP [PER_ENTRY [COMMIT_EVERY [LABEL]]]"); }
	const std::string path = argv[1];
	const std::size_t want = std::stoull(argv[2]);
	const unsigned threads = unsigned(std::stoul(argv[3])), per_group = unsigned(std::stoul(argv[4]));
	const std::size_t per_entry = argc > 5 ? std::stoull(argv[5]) : 100, commit_every = argc > 6 ? std::stoull(argv[6]) : 1000;
	const std::string label = argc > 7 ? argv[7] : "-";
	const auto t_setup = steady::now();

	corpus c;
	{
		std::ifstream in(path);
		if (!in) { die("cannot read " + path); }
		for (std::string line; c.docs.size() < want && std::getline(in, line);) {
			if (!line.empty()) { c.add(line, c.docs.size()); }
		}
	}
	const std::size_t n = c.docs.size();
	if (n == 0 || threads == 0 || per_group == 0 || per_entry == 0) { die("nothing to run"); }

	WorkPool::Options po;
	po.threads = threads;
	po.reserve = 0;  // no queries here: every worker may take builds and merges
	WorkPool pool(po);
	auto exec = std::make_unique<strata::work_pool_executor>(pool, per_group);

	fl::filesystem host_fs, dir_fs;
	strata::byte_budget storage{std::uint64_t(1) << 40};
	task::inline_scheduler loop_s, chore_s;
	j::HeldCompletion held;
	j::InlineCompletion inline_io;
	task::cancel_source stop;
	bool turns_done = false, driver_done = false;
	const auto loop_ref = task::scheduler_ref::of(loop_s);
	auto host = std::make_unique<j::Host>(std::make_shared<group_test::host_io>(host_fs), j::Identity{'H', 'O', 'S', 'T'}, j::HostOptions{1, turn_options});
	auto lp = std::make_unique<sg::loop>(loop_ref, j::completion_ref::of(inline_io), *host, 0, 1);
	task::spawn(loop_ref, host->driver(0).run(j::completion_ref::of(held), stop.token()), [&](std::exception_ptr) { turns_done = true; });
	task::spawn(loop_ref, lp->run(stop.token()), [&](std::exception_ptr) { driver_done = true; });
	app a;
	a.c = &c;
	group_type::index_type::options o;
	o.keyed = true;
	o.storage = &storage;
	o.background = exec.get();
	auto dir = std::make_unique<counting_io>(dir_fs);
	std::optional<group_type::index_type> ix;
	ix.emplace(group_type::open_index(*dir, o, {'i', 'n', 'g', 'e', 's', 't'}));
	auto g = std::make_unique<group_type>(*lp, config(), *dir, *ix, a, task::scheduler_ref::of(chore_s));

	// One pass over everything ready; idle, the manual clock moves 1 ms and a build may be due.
	std::uint64_t idle_passes = 0;
	auto pump = [&] {
		bool any = loop_s.run() > 0;
		while (held.held()) {
			held.complete(held.tickets().front());
			any = true;
		}
		any = chore_s.run() > 0 || any;
		any = loop_s.run() > 0 || any;
		if (!any) {
			++idle_passes;
			std::this_thread::sleep_for(std::chrono::microseconds(20));
			loop_s.advance(1'000'000);
		}
	};
	auto until = [&](auto done, const char* what_for) {
		for (std::uint64_t i = 0; !done(); ++i) {
			if (i > 50'000'000) { die(std::string("stuck: ") + what_for); }
			pump();
		}
	};

	{
		auto opened = start(loop_ref, g->open());
		until([&] { return opened->done; }, "open");
		if (opened->error) { die("open: " + what(opened->error)); }
		until([&] { auto s = lp->driver().state(gid); return s && s->role == cs::Role::Leader; }, "election");
	}
	const double setup_s = since(t_setup);

	const auto t0 = steady::now();
	const double main0 = cpu_s(CLOCK_THREAD_CPUTIME_ID), proc0 = cpu_s(CLOCK_PROCESS_CPUTIME_ID);
	const std::uint64_t idle0 = idle_passes;
	const std::uint64_t segs0 = dir->segments.load(), writer_segs0 = dir->writer_segments.load();
	std::vector<double> cp_ms;  // each periodic checkpoint, from its call to its answer
	steady::time_point cp_start{};
	std::vector<std::tuple<std::size_t, std::size_t, std::shared_ptr<started<sg::answer>>>> flying;
	std::shared_ptr<started<cs::CheckpointPublished>> k;
	std::size_t next = 0, acked = 0, committed_at = 0, checkpoints = 0, full = 0;
	// A full log answers LogFull: as a host does, the range is proposed again once a checkpoint
	// published (Xapiand's propose_entry), and `full` counts those refusals.
	std::vector<std::pair<std::size_t, std::size_t>> again;  // (first, count)
	bool log_full = false;
	auto checkpoint_done = [&] {
		if (!k || !k->done) { return; }
		if (k->error) { die("checkpoint: " + what(k->error)); }
		if (cp_start != steady::time_point{}) { cp_ms.push_back(std::chrono::duration<double, std::milli>(steady::now() - cp_start).count()); }
		cp_start = {};
		++checkpoints;
		log_full = false;
		k.reset();
	};
	auto propose = [&](std::size_t first, std::size_t count) {
		flying.emplace_back(first, count, start(loop_ref, g->propose("D|" + std::to_string(first) + "|" + std::to_string(count))));
	};
	while (acked < n) {
		while (!log_full && !again.empty() && flying.size() < 16) {
			propose(again.back().first, again.back().second);
			again.pop_back();
		}
		while (!log_full && next < n && flying.size() < 16) {
			const std::size_t count = std::min(per_entry, n - next);
			propose(next, count);
			next += count;
		}
		pump();
		std::erase_if(flying, [&](auto& f) {
			auto& [first, count, s] = f;
			if (!s->done) { return false; }
			if (s->error) {
				try {
					std::rethrow_exception(s->error);
				} catch (const cs::rejected& r) {
					if (r.reason != cs::RejectReason::LogFull) { die("propose: " + what(s->error)); }
				} catch (...) {
					die("propose: " + what(s->error));
				}
				++full;
				log_full = true;
				again.emplace_back(first, count);
				return true;
			}
			const auto& v = s->value->applied;
			if (!v || v->result != strata::verdict::accepted || v->docids.size() != count) { die("an entry was not accepted whole"); }
			acked += count;
			return true;
		});
		checkpoint_done();
		if (!k && (log_full || acked >= committed_at + commit_every) && acked < n) {
			committed_at = acked;
			cp_start = steady::now();
			k = start(loop_ref, g->checkpoint());
		}
	}
	until([&] { checkpoint_done(); return !k; }, "the last periodic checkpoint");
	k = start(loop_ref, g->checkpoint());
	until([&] { checkpoint_done(); return !k; }, "the final checkpoint");
	const double wall = since(t0);
	const double main_cpu = cpu_s(CLOCK_THREAD_CPUTIME_ID) - main0, proc_cpu = cpu_s(CLOCK_PROCESS_CPUTIME_ID) - proc0;
	const std::uint64_t idle = idle_passes - idle0;
	const std::uint64_t segs = dir->segments.load() - segs0, writer_segs = dir->writer_segments.load() - writer_segs0;
	const double cp_p50 = percentile(cp_ms, 0.5), cp_p99 = percentile(cp_ms, 0.99);

	const auto t_down = steady::now();
	stop.request(task::cancel_reason::shutdown);
	until([&] { return turns_done && driver_done; }, "the loop's stop");
	g->fenced("the bench ended");
	for (int r = 0; r < 100000 && (loop_s.run() || chore_s.run() || held.held()); ++r) {
		if (held.held()) { held.complete(held.tickets().front()); }
	}
	g.reset();
	ix->close();
	ix.reset();
	dir.reset();
	lp.reset();
	host.reset();
	exec.reset();
	const double teardown_s = since(t_down);

	std::printf("row label=%s docs=%zu threads=%u per_group=%u per_entry=%zu commit_every=%zu checkpoints=%zu log_full=%zu docs_per_s=%.0f wall_s=%.3f main_cpu_s=%.3f main_busy=%.3f workers_cpu_s=%.3f workers_busy=%.3f idle_passes=%llu setup_s=%.3f teardown_s=%.3f cp_p50_ms=%.2f cp_p99_ms=%.2f seg_files=%llu writer_seg_files=%llu\n",
		label.c_str(), n, threads, per_group, per_entry, commit_every, checkpoints, full, double(n) / wall, wall, main_cpu, main_cpu / wall, proc_cpu - main_cpu, (proc_cpu - main_cpu) / wall,
		(unsigned long long)idle, setup_s, teardown_s, cp_p50, cp_p99, (unsigned long long)segs, (unsigned long long)writer_segs);
	return 0;
}
