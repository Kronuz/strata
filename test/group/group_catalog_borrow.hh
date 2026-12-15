// What a catalog slot holds for a group (D169), for the tests that run groups without a catalog:
// the directory, the index opened over it and the group that borrows both, destroyed in that
// order reversed. emplace() destroys the last ones first, so a reopen meets no directory lock.
#pragma once

#include "strata/core/budget.hh"
#include "strata/core/executor.hh"
#include "strata/group/group.hh"

#include <array>
#include <cstdlib>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace group_test {

// STRATA_GROUP_BUILDS=1 puts the groups' indexes on parallel ingest's path, deterministically
// (docs/design/parallel-ingest.md): a small buffer share, so flush_owed rotates often, and an
// executor that runs each segment build as its own task on the group's chore scheduler, the
// test's worker: one step, a crash point, between chore items; the writer claims a build still
// queued at the stall or a pin's drain. Other work runs at once on the poster's thread.
class held_builds_executor final : public strata::executor {
public:
	std::unique_ptr<group> open() override { return std::make_unique<eager_group>(); }
	std::unique_ptr<group> open_for(strata::work_kind k) override {
		if (k == strata::work_kind::flush) { return std::make_unique<held_group>(*this); }
		return open();
	}
	task::scheduler_ref on;  // the chore's, set before the index opens
	// While set, posted builds wait in `held` (still queued: the writer may claim them) until release().
	bool hold = false;
	std::vector<work> held;
	void release() {
		hold = false;
		for (auto& w : std::exchange(held, {})) { task::spawn(on, run(std::move(w), {}), [](std::exception_ptr) {}); }
	}
	std::uint64_t now() override { return 0; }
	bool sleep_until(std::uint64_t, const task::cancel_token& stop) override { return !stop.requested(); }

private:
	class eager_group final : public group {
	public:
		void post(work w) override { w(source_.token()); }
		void cancel() noexcept override { source_.request(); }
		void wait() override {}

	private:
		task::cancel_source source_;
	};
	static task::task<void> run(work w, task::cancel_token stop) {
		w(stop);
		co_return;
	}
	// Each build a task on `on`; one the writer claimed first finds nothing to run.
	class held_group final : public group {
	public:
		explicit held_group(held_builds_executor& e) : e_(e) {}
		void post(work w) override {
			if (e_.hold) {
				e_.held.push_back(std::move(w));
				return;
			}
			task::spawn(e_.on, run(std::move(w), source_.token()), [](std::exception_ptr) {});
		}
		void cancel() noexcept override { source_.request(); }
		void wait() override {}

	private:
		held_builds_executor& e_;
		task::cancel_source source_;
	};
};

inline bool group_builds() noexcept {
	const char* e = std::getenv("STRATA_GROUP_BUILDS");
	return e && *e && *e != '0';
}

template <class G>
class borrowed {
public:
	using index_type = typename G::index_type;

	borrowed() = default;
	borrowed(const borrowed&) = delete;
	borrowed& operator=(const borrowed&) = delete;
	~borrowed() { reset(); }

	// A keyed index on `storage`, opened (or created deferred, D112) as group::open_index does.
	template <class App>
	G& emplace(strata::group::loop& l, typename G::config c, std::unique_ptr<kronuz::journal::IO> directory, strata::byte_budget& storage, const std::array<char, 16>& uuid, App& app, task::scheduler_ref chore) {
		reset();
		typename index_type::options o;
		o.keyed = true;
		o.storage = &storage;
		if (group_builds()) {
			builds_.on = chore;
			o.background = &builds_;
			o.buffer_share = 2048;
		}
		io_ = std::move(directory);
		ix_.emplace(G::open_index(*io_, o, uuid));
		g_ = std::make_unique<G>(l, std::move(c), *io_, *ix_, app, chore);
		return *g_;
	}
	// The host's close after the group's, as the catalog's close and retire do: the index closed,
	// then it and the directory gone; the group stays until reset().
	void close_index() {
		ix_->close();
		ix_.reset();
		io_.reset();
	}
	void reset() {
		g_.reset();
		ix_.reset();
		io_.reset();
	}

	G* get() const noexcept { return g_.get(); }
	G* operator->() const noexcept { return g_.get(); }
	G& operator*() const noexcept { return *g_; }
	explicit operator bool() const noexcept { return g_ != nullptr; }
	index_type& index() noexcept { return *ix_; }
	held_builds_executor& builds() noexcept { return builds_; }

private:
	held_builds_executor builds_;  // outlives the index
	std::unique_ptr<kronuz::journal::IO> io_;
	std::optional<index_type> ix_;
	std::unique_ptr<G> g_;
};

}  // namespace group_test
