// An install's activation as readers see it (quest install-activation-reads;
// docs/mechanisms/install-activation.md): an index entry a reader can see names bytes the
// replica's volumes hold. `reads` races a reader thread against the activation, stepping it at
// every directory operation; `crash` and `plain` cut the activation at each operation and check
// the index on the device before the repeat and the pin's bytes after it. Cases: `reads`,
// `crash`, `plain`, or all with no argument.
#include "oracle.hh"

#include "strata/group/install.hh"

#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <random>
#include <thread>

namespace {

namespace sg = strata::group;
namespace fl = kronuz::faultlab;
namespace j = kronuz::journal;

int failures = 0;
void check(bool ok, const std::string& what) {
	if (!ok) {
		++failures;
		std::cerr << "FAIL: " << what << '\n';
	}
}

// The log: puts that rotate volumes, uploads, and puts past the bundle that overwrite keys the
// learner holds, so the image's entries name volumes and offsets the learner's own files lack.
std::map<std::uint64_t, blob::app::seen_entry> make_log() {
	std::map<std::uint64_t, blob::app::seen_entry> log;
	std::mt19937_64 rnd(11);
	auto text = [&](std::size_t n) {
		std::string s(n, ' ');
		for (auto& c : s) { c = char('a' + rnd() % 26); }
		return s;
	};
	std::uint64_t i = 0;
	auto add = [&](std::string c) { log[++i] = {1, kronuz::consensus::EntryKind::Command, std::move(c)}; };
	for (int k = 0; k < 10; ++k) { add("P|" + group_test::keys[std::size_t(k)] + "|" + text(9 + std::size_t(k) * 3)); }
	for (std::uint64_t at = 0; at < 3 * 30720; at += 30720) { add("U|1|" + std::to_string(at) + "|" + text(30720)); }
	add("F|1|k");
	for (int k = 0; k < 8; ++k) { add("P|" + group_test::keys[std::size_t(k)] + "|" + text(20 + std::size_t(k))); }
	add("U|2|0|" + text(30720));
	add("D|c");
	add("P|l|" + text(40));
	// The bundle is at 25; the leader goes on.
	add("U|2|30720|" + text(20000));
	add("F|2|m");
	for (int k = 2; k < 12; ++k) { add("P|" + group_test::keys[std::size_t(k)] + "|" + text(31)); }
	return log;
}
const auto the_log = make_log();
constexpr std::uint64_t old_at = 10, bundle_at = 25;
const std::uint64_t last = the_log.rbegin()->first;

strata::basic_index_options<strata::document_layout> index_options() {
	strata::basic_index_options<strata::document_layout> o;
	o.keyed = true;
	return o;
}

// faultfs's io with a hook after each directory operation: the activation's steps.
class hooked_io final : public j::IO {
public:
	explicit hooked_io(fl::io& base) : base_(base) {}
	std::function<void(const char*)> hook;

	std::unique_ptr<j::OwnerLock> acquire_owner(bool create) override { return base_.acquire_owner(create); }
	std::unique_ptr<j::OwnerLock> acquire_directory_owner() override { return base_.acquire_directory_owner(); }
	j::FilesystemClass directory_filesystem() const override { return base_.directory_filesystem(); }
	j::DirectoryTrust directory_trust() const override { return base_.directory_trust(); }
	std::unique_ptr<j::File> open_existing(std::string_view n) override { return base_.open_existing(n); }
	std::unique_ptr<j::File> open_existing_read_only(std::string_view n) override { return base_.open_existing_read_only(n); }
	std::unique_ptr<j::File> open_reclaim_candidate(std::string_view n) override { return base_.open_reclaim_candidate(n); }
	std::unique_ptr<j::File> open_reclaim_candidate_read_only(std::string_view n) override { return base_.open_reclaim_candidate_read_only(n); }
	void open_existing_read_only_into(std::string_view n, j::File& f) override { base_.open_existing_read_only_into(n, f); }
	bool open_reclaim_candidate_read_only_into(std::string_view n, j::File& f) override { return base_.open_reclaim_candidate_read_only_into(n, f); }
	std::unique_ptr<j::DirectoryCursor> scan_directory() override { return base_.scan_directory(); }
	std::optional<j::EntryFootprint> entry_footprint(std::string_view n) override { return base_.entry_footprint(n); }
	std::optional<j::EntryInspection> inspect_entry(std::string_view n) override { return base_.inspect_entry(n); }
	std::unique_ptr<j::File> create_exclusive(std::string_view n) override {
		auto f = base_.create_exclusive(n);
		step("create");
		return f;
	}
	void replace(std::string_view a, std::string_view b) override {
		base_.replace(a, b);
		step("replace");
	}
	void link(std::string_view a, std::string_view b) override {
		base_.link(a, b);
		step("link");
	}
	void remove(std::string_view n) override {
		base_.remove(n);
		step("remove");
	}
	void order_files_and_directory(std::span<j::File* const> files) override {
		base_.order_files_and_directory(files);
		step("order");
	}
	void sync_directory() override {
		base_.sync_directory();
		step("sync_directory");
	}
	void flush_device() override {
		base_.flush_device();
		step("flush_device");
	}

private:
	void step(const char* op) {
		if (hook) { hook(op); }
	}
	fl::io& base_;
};

// A replica on its own faultfs directory, group's apply, checkpoint and recovery steps written
// out (install_test's), the directory seen through hooked_io.
struct replica {
	fl::filesystem fs;
	fl::io base{fs};
	hooked_io io{base};
	std::optional<blob::index_type> ix;
	std::optional<sg::file_set> files;
	blob::app app;
	blob::state s;
	blob::transaction t;
	std::uint64_t applied = 0;

	void create() {
		ix.emplace(blob::index_type::create(io, index_options(), {'a', 'c', 't'}));
		files.emplace(io);
	}
	void apply(std::uint64_t through) {
		for (auto i = applied + 1; i <= through; ++i) {
			const auto& e = the_log.at(i);
			const sg::entry view{i, e.term, e.kind, e.command};
			app.effects(s, view, *files);
			if (t.clear(); app.transaction(s, view, t)) { ix->apply(t, strata::files::position{i, 1}); }
			app.advance(s, view);
			applied = i;
		}
	}
	sg::bundle checkpoint() {
		if (ix->applied() < strata::files::position{applied, 1}) { ix->apply(blob::transaction{}, strata::files::position{applied, 1}); }
		sg::bundle b{applied, 1, files->capture(), app.encode(s)};
		files->sync(b.files);
		ix->commit();
		return b;
	}
	void open_index() {
		ix.reset();
		files.reset();
		ix.emplace(blob::index_type::open(io, index_options()));
	}
	// group's adopt on the open index: install's resume, then the set as the bundle names it.
	void adopt(const sg::bundle& b) {
		sg::resume(io, b, *ix);
		if (b.position > ix->applied().index) { throw std::runtime_error("P_b > P_H"); }
		if (!files) { files.emplace(io); }
		files->recover(b.files);
		s = app.decode(b.state);
		applied = b.position;
	}
	void recover(const sg::bundle& b) {
		open_index();
		adopt(b);
	}
	void stop() {
		fs.power_off_after(0);
		ix.reset();
		files.reset();
	}
	group_test::digest of() {
		group_test::digest out;
		group_test::documents(*ix, [&](const std::string& n, std::uint64_t o, std::size_t l) { return files->read(n, o, l); }, out);
		for (const auto& [name, f] : files->capture()) { out.files[name] = {f.crc, files->read(name, 0, std::size_t(f.length))}; }
		out.state = app.encode(s);
		return out;
	}
};

struct leader_state {
	replica r;
	sg::bundle b;
	sg::install_pin pin;
	leader_state() {
		r.create();
		r.apply(bundle_at);
		b = r.checkpoint();
		pin = sg::make_pin(*r.ix, r.io, b);
		r.apply(last);
	}
};
leader_state& leader() {
	static leader_state l;
	return l;
}
sg::fetcher fetch() {
	return [](std::string name, sg::fetch_done done) { done({}, sg::serve(leader().r.io, leader().pin, name)); };
}

template <class T>
T run(task::task<T> work) {
	task::inline_scheduler s;
	std::optional<T> out;
	std::exception_ptr error;
	task::spawn(task::scheduler_ref::of(s), std::move(work), [&](std::exception_ptr e, std::optional<T> v) {
		error = e;
		out = std::move(v);
	});
	while (s.run()) {}
	if (error) { std::rethrow_exception(error); }
	return std::move(*out);
}

// A learner at old_at, checkpointed and recovered there, its stage of the leader's pin complete.
void staged_learner(replica& r) {
	r.create();
	r.apply(old_at);
	r.recover(r.checkpoint());
	(void)run(sg::stage(r.io, leader().pin, fetch()));
}

// What a reader reads of one record: its bytes through the locator, or why it cannot.
enum class got { bytes, missing, short_read };
got read_locator(j::IO& io, const std::string& loc, std::string& out) {
	const auto a = loc.find(':'), b = loc.find(':', a + 1);
	const auto volume = std::stoull(loc.substr(0, a)), offset = std::stoull(loc.substr(a + 1, b - a - 1)), length = std::stoull(loc.substr(b + 1));
	std::unique_ptr<j::File> f;
	try {
		f = io.open_existing_read_only(std::string(sg::bundle_detail::prefix) + blob::volume_name(volume));
	} catch (const std::system_error&) {
		return got::missing;
	}
	out.assign(std::size_t(length), '\0');
	for (std::size_t done = 0; done < out.size();) {
		const auto n = f->read_at(offset + done, std::span<char>(out.data() + done, out.size() - done));
		if (!n) { return got::short_read; }
		done += n;
	}
	return got::bytes;
}

// Every key's bytes through `get`, against the old content and the new: one of them whole.
// `which` names the content matched; a locator past its volume or a missing one is a FAIL.
template <class Get>
void read_all(j::IO& io, Get&& get, const group_test::digest& old_d, const group_test::digest& new_d, const std::string& what, int& which) {
	std::map<std::string, std::string> seen;
	for (const auto& key : group_test::keys) {
		const auto loc = get(key);
		if (!loc) { continue; }
		std::string bytes;
		const auto r = read_locator(io, *loc, bytes);
		check(r != got::missing, what + ": key " + key + "'s locator " + *loc + " names a volume the replica lacks");
		check(r != got::short_read, what + ": key " + key + "'s locator " + *loc + " is past its volume");
		if (r == got::bytes) { seen[key] = bytes; }
	}
	auto bytes_of = [](const group_test::digest& d) {
		std::map<std::string, std::string> out;
		for (const auto& [k, v] : d.documents) { out[k] = v.second; }
		return out;
	};
	which = seen == bytes_of(old_d) ? 1 : seen == bytes_of(new_d) ? 2 : 0;
	check(which != 0, what + ": the reads are neither the old content nor the new");
}

// A reader thread steps through the activation and adopt's recovery: at every directory
// operation the activating thread waits while the reader reads every key through a view
// acquired now and through each view acquired at an earlier step.
void reads() {
	const auto old_d = group_test::replay(the_log, old_at), new_d = group_test::replay(the_log, bundle_at);
	replica r;
	staged_learner(r);
	auto handle = r.ix->reader();

	std::mutex mu;
	std::condition_variable cv;
	std::string step;  // the step to read at; empty: none
	bool stop = false;
	std::uint64_t steps = 0, olds = 0, news = 0;
	std::vector<blob::index_type::view_guard> held;
	std::thread reader([&] {
		std::unique_lock lock(mu);
		for (;;) {
			cv.wait(lock, [&] { return stop || !step.empty(); });
			if (stop) { return; }
			auto g = handle.acquire();
			int which = 0;
			read_all(r.base, [&](const std::string& k) { return g->get(k); }, old_d, new_d, step + ", a view acquired now", which);
			olds += which == 1;
			news += which == 2;
			held.push_back(std::move(g));
			for (std::size_t i = 0; i + 1 < held.size(); ++i) {
				read_all(r.base, [&](const std::string& k) { return held[i]->get(k); }, old_d, new_d, step + ", a view acquired at step " + std::to_string(i), which);
			}
			step.clear();
			cv.notify_all();
		}
	});
	r.io.hook = [&](const char* op) {
		std::unique_lock lock(mu);
		step = "step " + std::to_string(steps++) + " (" + op + ")";
		cv.notify_all();
		if (!cv.wait_for(lock, std::chrono::seconds(30), [&] { return step.empty(); })) {
			std::cerr << "FAIL: the reader blocked at " << step << '\n';
			std::_Exit(1);
		}
	};
	try {
		r.adopt(leader().b);
	} catch (const std::exception& e) {
		check(false, std::string("the activation failed: ") + e.what());
	}
	r.io.hook = nullptr;
	{
		std::lock_guard lock(mu);
		stop = true;
		held.clear();
		cv.notify_all();
	}
	reader.join();
	check(olds > 0 && news > 0, "the reader saw both contents: " + std::to_string(olds) + " old, " + std::to_string(news) + " new of " + std::to_string(steps) + " steps");
	r.apply(last);
	check(r.of() == group_test::replay(the_log, last), "the catch-up's digest equals a replay");
	std::cout << "reads: " << steps << " steps, " << olds << " old, " << news << " new\n";
}

// The state a cut left, before the repeat: the index on the device names bytes its volumes
// hold, and the directory holds the whole staged checkpoint or strata at the pin's bundle.
void check_cut(replica& r, const std::string& what) {
	const auto& p = leader().pin;
	const auto old_d = group_test::replay(the_log, old_at), new_d = group_test::replay(the_log, bundle_at);
	int which = 0;
	read_all(r.base, [&](const std::string& k) { return r.ix->get(k); }, old_d, new_d, what + ", the index on the device", which);
	const bool strata_holds = r.ix->applied().index == bundle_at;
	bool stage_whole = sg::staged(r.io) == p;
	for (const auto& f : p.strata) {
		auto file = sg::install_detail::open_if(r.base, std::string(sg::install_detail::strata_prefix) + f.name);
		stage_whole = stage_whole && file && file->size() >= f.length && sg::install_detail::crc_of(*file, f.length) == f.crc;
	}
	check(strata_holds || stage_whole, what + ": neither the whole staged checkpoint nor strata at the bundle");
	check(which == (strata_holds ? 2 : 1), what + ": the index's content is not its head's");
}
// After the repeat: each set file the pin names equals the pin's bytes, the stage is gone, and
// the catch-up's digest equals a replay's.
void check_repeat(replica& r, const std::string& what) {
	for (const auto& f : leader().pin.files) {
		auto file = sg::install_detail::open_if(r.base, std::string(sg::bundle_detail::prefix) + f.name);
		check(file && file->size() == f.length && sg::install_detail::crc_of(*file, f.length) == f.crc, what + ": " + f.name + " is not the pin's bytes");
	}
	check(!sg::staged(r.io) && !sg::marked_damaged(r.io), what + ": the stage left pending or the replica marked damaged");
	r.apply(last);
	check(r.of() == group_test::replay(the_log, last), what + ": the catch-up's digest equals a replay");
}

// The activation cut at each operation, a process crash or a power loss at four seeds (full
// mode), or plain mode's cache kept by the coin at eight; each repeated by the next open.
void cut_each(bool plain) {
	std::uint64_t ops = 0;
	{
		replica r;
		staged_learner(r);
		if (plain) { r.fs.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos); }
		r.io.flush_device();
		const auto before = r.fs.mutations();
		r.recover(leader().b);
		ops = r.fs.mutations() - before;
	}
	check(ops > 10, "the activation mutates " + std::to_string(ops) + " times");
	std::uint64_t runs = 0;
	const std::vector<int> modes = plain ? std::vector<int>{1, 2, 3, 4, 5, 6, 7, 8} : std::vector<int>{0, 1, 2, 3, 4};
	for (std::uint64_t n = 0; n <= ops + (plain ? 1 : 0); ++n) {
		for (const int seed : modes) {
			replica r;
			staged_learner(r);
			if (plain) { r.fs.set_flush_mode(fl::flush_mode::plain, fl::sync_platform::macos); }
			r.io.flush_device();
			if (n <= ops) { r.fs.power_off_after(n); }
			try {
				r.recover(leader().b);
			} catch (...) {
			}
			r.stop();
			if (seed) {
				r.fs.crash(n * 59 + std::uint64_t(seed));
			} else {
				r.fs.power_on();
			}
			const std::string what = std::string(plain ? "plain " : "") + "activation cut at " + std::to_string(n) + (seed ? ", seed " + std::to_string(seed) : " (process)");
			try {
				r.open_index();
				check_cut(r, what);
				r.adopt(leader().b);
				check_repeat(r, what);
			} catch (const std::exception& e) {
				check(false, what + ": recovery failed: " + e.what());
			}
			++runs;
		}
	}
	std::cout << (plain ? "plain" : "crash") << ": " << runs << " cuts over " << ops << " operations\n";
}
void crash() { cut_each(false); }
void plain() { cut_each(true); }

}  // namespace

int main(int argc, char** argv) {
	const std::string only = argc > 1 ? argv[1] : "";
	const std::vector<std::pair<std::string, void (*)()>> cases = {{"reads", reads}, {"crash", crash}, {"plain", plain}};
	try {
		for (const auto& [name, fn] : cases) {
			if (only.empty() || only == name) {
				fn();
				std::cout << name << (failures ? ": failures so far " + std::to_string(failures) : ": ok") << '\n';
			}
		}
	} catch (const std::exception& e) {
		std::cerr << "FAIL: " << e.what() << '\n';
		return 1;
	}
	return failures ? 1 : 0;
}
