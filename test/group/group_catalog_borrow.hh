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

namespace group_test {

// STRATA_GROUP_BUILDS=1 puts the groups' indexes on parallel ingest's path, deterministically
// (docs/design/parallel-ingest.md): a small buffer share, so flush_owed rotates often, and an
// executor that holds every segment build, so the writer claims each (at the stall or a
// checkpoint's drain); other work runs at once on the poster's thread.
class held_builds_executor final : public strata::executor {
public:
	std::unique_ptr<group> open() override { return std::make_unique<eager_group>(); }
	std::unique_ptr<group> open_for(strata::work_kind k) override {
		if (k == strata::work_kind::flush) { return std::make_unique<held_group>(); }
		return open();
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
	// Never run: the writer claims each build. The work is dropped with the group.
	class held_group final : public group {
	public:
		void post(work w) override { held_.push_back(std::move(w)); }
		void cancel() noexcept override { held_.clear(); }
		void wait() override {}

	private:
		std::vector<work> held_;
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

private:
	held_builds_executor builds_;  // outlives the index
	std::unique_ptr<kronuz::journal::IO> io_;
	std::optional<index_type> ix_;
	std::unique_ptr<G> g_;
};

}  // namespace group_test
