// strata::group: one replication group per shard on consensus's Driver (cluster-release D2, D3,
// D11, D16, D18; docs/mechanisms/replication-group.md). A `loop` owns one Driver and its Sink;
// each `group` binds a consensus group to a strata index it borrows (its catalog slot's, D169;
// docs/mechanisms/group-catalog.md), an application file set and an application that turns
// committed commands into file effects, a strata transaction and its own state. Apply runs on
// the group's chore, off the loop; the loop only enqueues.
#pragma once

#include "strata/core/catalog.hh"
#include "strata/core/index.hh"
#include "strata/group/answer.hh"
#include "strata/group/bundle.hh"
#include "strata/group/file_set.hh"
#include "strata/group/install.hh"
#include "strata/group/refound_marker.hh"
#include "strata/group/repair.hh"

#include "consensus/driver.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <concepts>
#include <condition_variable>
#include <coroutine>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>

namespace strata::group {

namespace cs = kronuz::consensus;
namespace jn = kronuz::journal;

#ifdef STRATA_GROUP_TEST_HOOKS
// Tests only (group_build_wait): runs on the chore between an item's build_wait answer and its park.
inline std::function<void()> before_park;
// Tests only: a checkpoint's off-chore wait for its seal's builds, on the caller's scheduler:
// 0 as it suspends, 1 when a build's end woke it with the seal's not all ended, 2 once they ended.
inline std::function<void(int)> seal_wait_hook;
// Tests only (group_adopt_waiters unregistered): awaited by `propose` between its placement and
// its waiter's registration.
inline std::function<task::task<void>()> before_register;
// Tests only (group_propose_token suspend): called by a quorum waiter's await_suspend, past
// await_ready's token check and before its cancel callback registers.
inline std::function<void()> before_cancel_callback;
#endif

// A committed entry as the application sees it. `membership` is the one in force at `index`
// (a Configuration entry's own included), null while unknown, valid for the call only
// (docs/design/leave-rows.md D7).
struct entry {
	cs::Index index = 0;
	cs::Term term = 0;
	cs::EntryKind kind = cs::EntryKind::Command;
	std::string_view command;
	const cs::Membership* membership = nullptr;
};

// The application (Xapiand's command, D3): every function of the entry's starting state, so a
// replica, a replay and a retry agree. `effects` writes the file set positionally (ENOSPC
// throws std::system_error and the entry retries from its start); `transaction` fills the strata
// write into the group's one transaction, emptied with its capacity kept, false for an entry with
// none: its views borrow the entry's bytes and the application's own until apply returns, and a
// retry fills it again (docs/mechanisms/document-views.md); `advance` moves the state whatever
// strata answered. `decode` is a function of its bytes alone, called on the loop too; a state it
// cannot read throws strata::unsupported.
template <class A>
concept application = requires(A& a, const typename A::state& s, typename A::state& m, const entry& e, file_set& f, std::string_view bytes,
	typename basic_index<typename A::layout>::transaction& t) {
	typename A::layout;
	a.effects(s, e, f);
	{ a.transaction(s, e, t) } -> std::same_as<bool>;
	a.advance(m, e);
	{ a.encode(s) } -> std::same_as<std::string>;
	{ a.decode(bytes) } -> std::same_as<typename A::state>;
};

// A group a loop dispatches its Sink's notices to; every call is on the loop. An image is
// borrowed for the call only (DRIVER.md, Install).
class member {
public:
	virtual ~member() = default;
	virtual void committed(cs::Committed range) = 0;
	virtual void fenced(std::string reason) = 0;
	virtual void install_needed(cs::NodeId peer, cs::SnapshotKey key) = 0;
	virtual void install_released(cs::NodeId peer, cs::SnapshotKey key, cs::SnapshotReleaseReason reason) = 0;
	virtual void validate(cs::Token token, cs::LogBoundary boundary, cs::NodeId source, jn::ArtifactReader& image) = 0;
	virtual void activate(cs::Token token, cs::LogBoundary boundary, jn::ArtifactReader& image) = 0;
	// A requested reinstall completed: consensus's application epoch, which every later
	// checkpoint names (consensus refuses one from an older epoch).
	virtual void repaired(std::uint64_t epoch) { (void)epoch; }
};

class loop;

// The loop's Sink: notices to their group. It must not throw (DRIVER.md): what it does is enqueue.
struct dispatch {
	loop* owner;
	void operator()(cs::GroupId, cs::Send) const;
	void operator()(cs::GroupId, cs::Committed) const;
	void operator()(cs::GroupId, cs::RoleChanged) const {}
	void operator()(cs::GroupId, cs::SendTransfer) const;
	void operator()(cs::GroupId, cs::ValidateImage) const;
	void operator()(cs::GroupId, cs::ActivateImage) const;
	void operator()(cs::GroupId, cs::CheckpointPublished) const {}
	void operator()(cs::GroupId, cs::RepairCompleted) const;
	void operator()(cs::GroupId, cs::SnapshotNeeded) const;
	void operator()(cs::GroupId, cs::SnapshotTransmit) const {}
	void operator()(cs::GroupId, cs::SnapshotReleased) const;
	void operator()(cs::GroupId, cs::Fenced) const;
};

// Where the journal host's directory and the loop's groups' directories reach stable storage, as
// the host names it (docs/mechanisms/group-close.md, "The rule table", D199). The default is the
// safe one, two devices in plain mode; naming one device for two drives, or full for a plain IO,
// lets a power cut refuse a group's reopen.
struct durability {
	bool one_device = false;  // the host's directory and every group's on one device: a barrier orders them
	bool full = false;        // both IOs sync in FlushMode::full: each sync is durable on return
};

// One reactor loop's Driver and its groups. Its calls are the loop's (on its scheduler).
class loop {
public:
	using driver_type = cs::Driver<dispatch>;

	loop(task::scheduler_ref scheduler, jn::completion_ref io, jn::Host& host, std::uint32_t index = 0, std::uint64_t seed = 0)
		: sink_{this}, driver_(cs::Seams{scheduler, io, host, index, seed}, sink_), host_(&host), scheduler_(scheduler) {}
	loop(const loop&) = delete;
	loop& operator=(const loop&) = delete;

	driver_type& driver() noexcept { return driver_; }
	jn::Host& host() noexcept { return *host_; }
	task::scheduler_ref scheduler() const noexcept { return scheduler_; }
	task::task<void> run(task::cancel_token stop = {}) { return driver_.run(std::move(stop)); }

	// The transport's (quest 4); a lone voter sends nothing.
	std::function<void(cs::GroupId, cs::Send)> send;
	// The host's view of a group's followers (health): one applied through `index`, if it knows
	// one. A leader stalled on space hands leadership to it (D3); unset, it hands off to no one.
	std::function<std::optional<cs::NodeId>(cs::GroupId, cs::Index)> applied_past;
	// Install (docs/mechanisms/group-install.md). The transport's transfer frames, a data frame on
	// the Bulk connection (consensus transport::send_transfer); and the fetch lane (consensus
	// transport/fetch.h): `name`, below the group's own routing, from the replica of `peer`, the
	// incarnation that sent the image. `done` may run on any thread. Unset, installs fail and retry.
	std::function<void(cs::GroupId, cs::SendTransfer)> send_transfer;
	std::function<void(cs::GroupId, cs::NodeId peer, std::string name, fetch_done done)> fetch;
	// The host's layout, read at each commit site; set it before the groups open.
	strata::group::durability durability;

	void attach(cs::GroupId id, member& m) {
		if (!members_.emplace(id, &m).second) { throw std::logic_error("strata::group: the group is attached to this loop"); }
	}
	void detach(cs::GroupId id) noexcept { members_.erase(id); }
	member* find(cs::GroupId id) const noexcept {
		auto it = members_.find(id);
		return it == members_.end() ? nullptr : it->second;
	}

private:
	dispatch sink_;
	driver_type driver_;
	jn::Host* host_;
	task::scheduler_ref scheduler_;
	std::unordered_map<cs::GroupId, member*> members_;
};

inline void dispatch::operator()(cs::GroupId id, cs::Send s) const {
	if (owner->send) { owner->send(id, std::move(s)); }
}
inline void dispatch::operator()(cs::GroupId id, cs::Committed c) const {
	if (auto* m = owner->find(id)) { m->committed(std::move(c)); }
}
inline void dispatch::operator()(cs::GroupId id, cs::SnapshotNeeded s) const {
	if (auto* m = owner->find(id)) { m->install_needed(s.peer, s.key); }
}
inline void dispatch::operator()(cs::GroupId id, cs::SnapshotReleased s) const {
	if (auto* m = owner->find(id)) { m->install_released(s.peer, s.key, s.reason); }
}
inline void dispatch::operator()(cs::GroupId id, cs::SendTransfer t) const {
	if (owner->send_transfer) { owner->send_transfer(id, std::move(t)); }
}
inline void dispatch::operator()(cs::GroupId id, cs::ValidateImage v) const {
	if (auto* m = owner->find(id)) {
		m->validate(v.token, v.boundary, v.source, v.image);
	} else {
		owner->driver().validation_failed(id, v.token);
	}
}
inline void dispatch::operator()(cs::GroupId id, cs::ActivateImage a) const {
	if (auto* m = owner->find(id)) {
		m->activate(a.token, a.boundary, a.image);
	} else {
		owner->driver().activation_failed(id, a.token, "strata::group: no group to activate the install");
	}
}
inline void dispatch::operator()(cs::GroupId id, cs::RepairCompleted r) const {
	if (auto* m = owner->find(id)) { m->repaired(r.epoch); }
}
inline void dispatch::operator()(cs::GroupId id, cs::Fenced f) const {
	if (auto* m = owner->find(id)) { m->fenced(std::move(f.reason)); }
}

// The replica fenced: a reopen recovers it (cluster-release D3, D16 step 2).
struct group_fenced : std::runtime_error {
	using std::runtime_error::runtime_error;
};

template <class App>
	requires application<App>
class group final : public member {
public:
	using layout = typename App::layout;
	using index_type = basic_index<layout>;
	using state_type = typename App::state;
	using transaction = typename index_type::transaction;

	struct config {
		cs::GroupId id = 0;
		cs::GroupOptions options;
		jn::Identity identity{};          // the journal group's, at create
		std::optional<std::string> closed;  // the last close's closed_record(), if the host kept it
	};

	// The index a group recovers on, which its host opens and lends (the catalog's open_index):
	// the durable one, else a deferred create, written first by the first checkpoint's commit; a
	// crash before it recreates the index from the log (D112). A damaged one marks the replica
	// damaged first, then its names are set aside and a deferred index takes the reinstall; the
	// set-aside bytes go once an activation replaced them (repair.hh).
	static index_type open_index(jn::IO& directory, const typename index_type::options& o, const std::array<char, 16>& uuid) {
		try {
			return index_type::open(directory, o);
		} catch (const index_not_created&) {
		} catch (...) {
			const auto e = std::current_exception();
			if (!damage(e)) { throw; }
			mark_damaged(directory, error_text(e));
			quarantine_strata(directory);
		}
		return index_type::create_deferred(directory, o, uuid);
	}

	// Both borrowed, for the group's life (D169): `index` is opened over `directory`, which the
	// file set shares under its prefix; the host closes both after the group's close. The chore
	// runs apply, the capture, the checkpoint's syncs and commit, and recovery, one item at a time.
	group(loop& l, config c, jn::IO& directory, index_type& index, App& app, task::scheduler_ref chore)
		: loop_(&l), id_(c.id), configuration_(c.options.configuration), identity_(c.identity), log_bound_(cs::checkpoint_detail::maximum_size(c.options.limits)), replacement_pool_(c.options.admission.replacement_pool.logical_bytes),
		  handoff_after_(c.options.timing.election_max * 1'000'000), opening_(std::make_unique<config>(std::move(c))), files_(directory), app_(&app), chore_(chore), ix_(&index) {
		handoff_.self = this;
		handoff_.fire = &handoff_fired;
		built_ = group_access<layout>::on_built(*ix_, [this] { build_done(); });
	}
	group(const group&) = delete;
	group& operator=(const group&) = delete;
	// Destroyed with its chore idle and no call in flight: never opened, after close() or a failed
	// open(), or once fenced and the chore has drained (a stopped process). Only open() joins the
	// loop's table and close() or a failed open() leaves it, both on the loop, so a host may
	// destroy a group it never opened, closed or failed to open on any thread (the catalog does).
	~group() override {
		group_access<layout>::clear(built_);  // no build's notifier reaches the group from here on; the index may be gone
		if (!attached_) { return; }
		if (handoff_.armed()) { loop_->scheduler().cancel(handoff_); }
		loop_->detach(id_);
	}

	cs::GroupId id() const noexcept { return id_; }
	loop& owner() const noexcept { return *loop_; }
	// The identities it opened with: the configuration's (cluster, configuration, local) and the
	// journal group's.
	const cs::FixedConfiguration& configuration() const noexcept { return configuration_; }
	const jn::Identity& identity() const noexcept { return identity_; }

	// The founding membership, by Core's rule at create: the options' when given, else the fixed
	// voters' when this node is one of them, else unknown (a joiner).
	static std::optional<cs::Membership> founding(const cs::GroupOptions& o) {
		if (o.founding) { return o.founding; }
		const auto& c = o.configuration;
		if (std::find(c.voters.begin(), c.voters.end(), c.local) != c.voters.end()) { return cs::fixed_membership(c); }
		return std::nullopt;
	}

	// Opens the group: joins the loop's table, then recovers it when the host's table holds it,
	// else creates it. A bounded group (damage to its log) recovers too: the Store loses it and the
	// open fails (journal's lost-bound.md). On the loop. A failed open fences the group, closes its row
	// in `teardown`'s mode (docs/mechanisms/group-close.md), so the id opens again on this Driver, and
	// tears down as close() does before it throws. Started on the loop, its Driver call enters before a
	// request started after it, which so rides the reopen's turn (consensus quiescence.md).
	task::task<void> open(cs::Close teardown = cs::Close::now) {
		if (task::current() != loop_->scheduler()) { co_await task::schedule_on{loop_->scheduler()}; }
		if (!opening_) { throw std::logic_error("strata::group: the group was opened"); }
		loop_->attach(id_, *this);  // another group with this id: refused, nothing begun
		attached_ = true;
		auto& driver = loop_->driver();
		std::exception_ptr failed;
		bool row = false;
		try {
			auto seed = founding(opening_->options);
			driver.open(id_, std::move(opening_->options));
			row = true;
			// The binding (D2), read before the journal is: what the recovered log must hold.
			opening_binding b;
			co_await on_chore([&] { b = binding(); });
			const bool marked = b.marker.has_value();
			if (marked) {
				refound_rules(*b.marker);
				opening_->closed.reset();  // one kept by id names the old group's identity
			}
			// Recovery goes first: the ranges Core delivers meanwhile wait behind it.
			hold_.store(true);
			std::optional<whole> restored;
			bool founded = false;
			const auto status = loop_->host().status(id_);
			if (marked && status == jn::GroupStatus::none) {
				// Rule 3: the found at the marker's bundle, strata's head on it, else nothing written.
				auto base = decode_whole(b.marker->bundle);
				auto& bb = base.b;
				bb.membership = seed;  // the new group's at its base, not the old group's
				if (b.head != cs::LogBoundary{bb.position, bb.term}) {
					throw group_fenced("strata::group: strata's durable head (" + std::to_string(b.head.index) + ", term " + std::to_string(b.head.term) +
						") is not the re-found's base (" + std::to_string(bb.position) + ", term " + std::to_string(bb.term) + "): put its index back");
				}
				co_await driver.create_from_capture(id_, opening_->identity, source{encode(bb), 0, bb.position, bb.term, 0}, bb.term + refound_term_shift);
				restored = std::move(base);
				founded = true;
			} else if (status == jn::GroupStatus::stored || status == jn::GroupStatus::closed || status == jn::GroupStatus::bounded) {
				// With the last close's record, a matching one resumes its term with no election.
				// The gate refuses before Start, so a refused journal stays as recovered (D3).
				std::optional<std::string> image;
				try {
					co_await driver.recover(
						id_,
						[&](jn::ArtifactReader& r) { image = read_image(r); },
						std::move(opening_->closed),
						b.accept);
				} catch (const cs::recover_refused& r) {
					throw group_fenced(refusal(b, r));
				}
				// Judged whole before adopt changes a byte; a refusal here is a failed open, whose
				// teardown closes the row in the open's mode.
				if (image) { restored = decode_whole(*image); }
			} else if (b.head.index != 0 && !b.damaged) {
				// D4: a journal that holds no group under an index with state; nothing created.
				throw group_fenced("strata::group: the journal holds no group under strata's durable head P_H = " + std::to_string(b.head.index) +
					": put its journal back, or replace this member");
			} else {
				co_await driver.create(id_, opening_->identity);
			}
			co_await on_chore(
				[this, b = std::move(restored), marked, founded, seed = std::move(seed)]() mutable {
					try {
						recover(std::move(b), std::move(seed));
						// The new group whole, then the marker goes, before any range applies (D3). A
						// found that returned is durable, the old group's delete with it (journal's
						// Store::found flushes the device); one recovered after a cut may be cached.
						if (marked) {
							if (!founded) { settle_journal(); }
							remove_marker(files_.io());
						}
					} catch (...) {
						fence_local(error_text(std::current_exception()));  // before any range applies
						throw;
					}
				},
				true);
		} catch (...) {
			failed = std::current_exception();
		}
		opening_.reset();
		if (!failed) {
			if (damaged_.load()) { begin_repair(); }
			co_return;
		}
		closing_.store(true);
		fence_local(error_text(failed));
		co_await task::schedule_on{loop_->scheduler()};
		// The open's error is the answer; a close that fails too leaves the row, which a reopen
		// then refuses ("open on this Driver").
		if (row) {
			try {
				co_await close_row(teardown);
			} catch (...) {}
		}
		co_await leave();
		std::rethrow_exception(failed);
	}

	// Proposes a command. `none` answers at ProposalPlaced; `quorum` when this replica applies
	// the placement, with apply's verdict, or `superseded` when another term's entry is there, or
	// `compacted` when an install's image covers it unapplied (its outcome unknown here).
	// `token` bounds the whole call: once it fires, a placed wait answers task::cancelled, as
	// consensus's committed() does: the outcome is unknown, the entry may still commit, and its
	// apply answers no one (docs/mechanisms/group-propose-wait.md). `placed`, if any, hears the
	// placement on the loop first.
	task::task<answer> propose(std::string command, ack level = ack::quorum, task::cancel_token token = {}, std::function<void(cs::Placement)> placed = {}) {
		if (closing_.load()) { throw cs::closed{}; }
		if (damaged_.load()) { throw replica_damaged("strata::group: the replica is damaged and reinstalls"); }
		if (level == ack::none) {
			const auto at = co_await place(std::move(command), std::move(token));
			if (placed) { placed(at); }
			co_return answer{at, std::nullopt};
		}
		pending p{*this, token};
		p.placement = co_await place(std::move(command), std::move(token));
		if (placed) { placed(p.placement); }
#ifdef STRATA_GROUP_TEST_HOOKS
		if (before_register) { co_await before_register(); }
#endif
		co_await p;
		co_return answer{p.placement, std::move(p.result)};
	}

	// A linearizable read (D4): the Driver's quorum probe gives a read index at or past every
	// write committed before the call; `fn` runs on the chore once this replica applied it,
	// between two entries, and its result is the answer. `token` bounds the probe and the apply
	// wait alike: once it fires, task::cancelled (group-propose-wait.md, read_applied).
	template <class F>
	task::task<std::invoke_result_t<F&, index_type&>> read_applied(F fn, task::cancel_token token = {}) {
		using R = std::invoke_result_t<F&, index_type&>;
		if (damaged_.load()) { throw replica_damaged("strata::group: the replica is damaged and reinstalls"); }
		const auto ready = co_await loop_->driver().read(id_, token);
		co_await applied_at(ready.index, std::move(token));
		// A read that meets damaged bytes answers none of them: the replica reinstalls.
		auto guarded = [&](auto&& run) {
			try {
				run();
			} catch (...) {
				const auto e = std::current_exception();
				if (damage(e) && become_damaged(error_text(e))) { throw replica_damaged(error_text(e)); }
				throw;
			}
		};
		if constexpr (std::is_void_v<R>) {
			co_await on_chore([&] { guarded([&] { fn(*ix_); }); });
		} else {
			std::optional<R> out;
			co_await on_chore([&] { guarded([&] { out.emplace(fn(*ix_)); }); });
			co_return std::move(*out);
		}
	}

	// A checkpoint (D16): capture on the chore between two entries, sync the named files and
	// the directory, commit strata, publish, then unlink what an earlier bundle the journal
	// flushed omits (unlink_through). One at a time:
	// consensus refuses a second while one is pending, which would fail a close racing it.
	// Once a close began it never waits for a flight (Busy), and once the close tore down, it
	// answers `closed`.
	task::task<cs::CheckpointPublished> checkpoint(task::cancel_token token = {}) {
		auto serial = co_await checkpoints_.lock();
		co_return co_await checkpoint_held(std::move(token));
	}

	// Closes the group once a checkpoint covers everything committed (D11): proposals are
	// refused from here, then checkpoints repeat until one covers the commit index. A `quorum`
	// waiter whose placement this replica never applied answers `closed`: not acknowledged. It
	// holds the checkpoints through the teardown, so a checkpoint racing it answers `closed`.
	// At rest, it keeps consensus's closed state (closed_record) for a reopen without election.
	// It never waits on a peer: a checkpoint refused Busy (a flight Sending) ends the checkpoints,
	// and the row closes with its log, which the reopen replays.
	// The teardown always runs: a fenced group publishes nothing and throws group_fenced, a
	// failed checkpoint throws its error, and either way its log and last bundle stand. On return
	// the chore is idle and the group touches neither the index nor the directory again (both stay
	// the host's, D169); a second close returns once the first tore down. `mode` is the Store's
	// close: Close::now commits the host's table record before the close returns, Close::deferred
	// stages it for Host::commit_closes. Joined closes take now if any asks for it before the
	// Store closes (docs/mechanisms/group-close.md, Joined closes).
	task::task<void> close(cs::Close mode = cs::Close::now) {
		closing_.store(true);
		wake_publication();  // a checkpoint waiting for a flight's release answers Busy
		std::exception_ptr joined;
		if (mode == cs::Close::now) {
			close_now_.store(true);
			try {
				co_await join_now();
			} catch (...) {
				joined = std::current_exception();
			}
		}
		auto serial = co_await checkpoints_.lock();
		if (torn_down()) {
			if (joined) { std::rethrow_exception(joined); }
			co_return;
		}
		std::exception_ptr failed;
		if (!fenced_.load() && !damaged_.load()) {
			try {
				for (;;) {
					auto published = co_await checkpoint_held();
					co_await task::schedule_on{loop_->scheduler()};
					auto s = loop_->driver().state(id_);
					if (!s || published.through >= s->committed) { break; }
				}
				closed_record_ = loop_->driver().closed_state(id_);
			} catch (const cs::rejected& r) {
				if (r.reason != cs::RejectReason::Busy) { failed = std::current_exception(); }
			} catch (...) {
				failed = std::current_exception();
			}
		}
		co_await task::schedule_on{loop_->scheduler()};
		try {
			co_await close_row(mode);
		} catch (...) {
			if (!failed) { failed = std::current_exception(); }
		}
		// The row closed, no notice pins again: every pin goes while strata is the group's.
		if (!fenced_.load() && !damaged_.load()) {
			try {
				co_await on_chore([this] { release_pins_held(); });
			} catch (...) {
				if (!failed) { failed = std::current_exception(); }
			}
		}
		co_await leave();
		if (failed) { std::rethrow_exception(failed); }
		if (fenced_.load()) { throw group_fenced("strata::group: closed fenced: " + fence_reason()); }
		if (damaged_.load()) { throw replica_damaged("strata::group: closed damaged: " + damage_reason()); }
	}

	// open() and close() for a synchronous host (the catalog's open_payload and close_payload):
	// block the calling thread until they end. The caller must be none of what they wait on: the
	// loop, the group's chore, or a holder of the index's write lease, which apply and commit take.
	void open_blocking(cs::Close teardown = cs::Close::now) { blocking(open(teardown), "open"); }
	void close_blocking(cs::Close mode = cs::Close::now) { blocking(close(mode), "close"); }

	// The host freed space: a stalled apply retries.
	void resume() {
		{
			std::lock_guard lock(mu_);
			stalled_ = false;
		}
		kick();
	}

#ifdef STRATA_GROUP_TEST_HOOKS
	// Tests only (group_close_mode joined): on the loop as a close passes its mode to Driver::close.
	static inline std::function<void(cs::Close)> close_row_hook;
	// Tests only: read_applied's apply wait alone, which parks until applied reaches `index`.
	auto wait_applied(cs::Index index, task::cancel_token token) { return applied_at(index, std::move(token)); }
#endif

	// --- observers ------------------------------------------------------------------------

	cs::Index applied() const noexcept { return applied_.load(std::memory_order_acquire); }
	// Reads open once applied reaches strata's durable head P_H: below it, strata's documents
	// may name file bytes the replay has not rewritten (D16 recovery step 4).
	bool readable() const noexcept { return applied() >= readable_at_.load(std::memory_order_acquire); }
	bool stalled() const {
		std::lock_guard lock(mu_);
		return stalled_;
	}
	bool fenced() const noexcept { return fenced_.load(); }
	// Linearizable reads parked until apply reaches their read index.
	std::size_t reads_waiting() const {
		std::lock_guard lock(mu_);
		return readers_.size();
	}
	// Quorum proposals parked until apply, an install, a refusal or their token answers them.
	std::size_t proposals_waiting() const {
		std::lock_guard lock(mu_);
		return waiters_.size();
	}
	// Damaged bytes found (repair.hh): reads, writes and checkpoints refused, delivered ranges
	// acknowledged unapplied, until a reinstall's activation replaces them.
	bool damaged() const noexcept { return damaged_.load(); }
	std::string damage_reason() const {
		std::lock_guard lock(mu_);
		return damage_reason_;
	}
	// Peers this leader's log no longer reaches, while an install flight to each is in progress:
	// each installs this leader's latest bundle from its pin.
	std::set<cs::NodeId> installs_needed() const {
		std::lock_guard lock(mu_);
		std::set<cs::NodeId> out;
		if (sources_) {
			for (const auto& [peer, transfer] : sources_->needed) { out.insert(peer); }
		}
		return out;
	}
	std::string fence_reason() const {
		std::lock_guard lock(mu_);
		return fence_reason_;
	}
	// What the last stage refused as unsupported, naming it; empty if none. A refusal, not a fence.
	std::string stage_refusal() const {
		std::lock_guard lock(mu_);
		return stage_refusal_;
	}
	// The chore's state, for a host or a test once the chore is idle.
	index_type& strata() { return *ix_; }
	file_set& files() noexcept { return files_; }
	const state_type& state() const noexcept { return state_; }
	// The replica's latest bundle: the one it restored or installed, then each it published.
	const bundle& recovered() const noexcept { return recovered_; }
	// Installs this replica activated, and the boundary of the last one (0: none).
	std::uint64_t installs() const noexcept { return installs_.load(); }
	cs::Index installed_at() const noexcept { return installed_at_.load(); }
	// The fetch lane's answer for `name`, below the group's routing (install's serve): the pin of
	// a bundle this leader pinned, or up to 64 KiB of one of its files; nullopt for anything else,
	// a pin released, a read that fails, or once closed. On any thread, while the group lives.
	std::optional<std::string> serve(std::string_view name) const {
		cs::Index position = 0;
		const auto slash = name.find('/');
		if (slash == std::string_view::npos || std::from_chars(name.data(), name.data() + slash, position).ptr != name.data() + slash) { return std::nullopt; }
		const serve_scope counted{serving_};  // the teardown waits for it: the directory is borrowed
		std::shared_ptr<const pinned> p;
		{
			std::lock_guard lock(mu_);
			if (closed_ || !sources_ || damaged_.load()) { return std::nullopt; }
			if (auto it = sources_->pins.find(position); it != sources_->pins.end()) { p = it->second; }
		}
		if (!p) { return std::nullopt; }
		try {
			return ::strata::group::serve(files_.io(), p->pin, name);
		} catch (...) {
			return std::nullopt;
		}
	}
	// consensus's closed state (RFTCLOS1) at the close, if it rested: the host hands it to the
	// reopen's config.closed, so the reopened replica resumes its term (quiescence.md).
	const std::optional<std::string>& closed_record() const noexcept { return closed_record_; }
	files::position durable_head() const noexcept { return head_; }

	// --- the loop's notices ---------------------------------------------------------------

	void committed(cs::Committed range) override {
		if (range.entries.empty()) { return; }
		push(new range_work(*this, std::move(range)));
	}
	void fenced(std::string reason) override { fence_local(std::move(reason)); }
	void repaired(std::uint64_t epoch) override { epoch_.store(epoch); }
	// The leader: a flight to `peer` sends the bundle at the key's boundary; pin it on the chore.
	void install_needed(cs::NodeId peer, cs::SnapshotKey key) override {
		{
			std::lock_guard lock(mu_);
			auto& s = made_sources();
			s.needed[peer] = key.transfer;
			s.awaiting.insert(peer);
		}
		push(new notice_work([this, peer, key] {
			pin_for(peer, key);
			return step::done;
		}));
	}
	void install_released(cs::NodeId peer, cs::SnapshotKey key, cs::SnapshotReleaseReason reason) override {
		// Every flight ends in one release, whatever its reason (a lost leadership's too); a retry
		// is a new flight, which names the peer again. The peer awaits an install across flights
		// until it installed, caught up or left, or this leader's term ended (D5).
		{
			std::lock_guard lock(mu_);
			if (sources_) {
				if (auto it = sources_->needed.find(peer); it != sources_->needed.end() && it->second == key.transfer) { sources_->needed.erase(it); }
				using reason_t = cs::SnapshotReleaseReason;
				if (reason == reason_t::Installed || reason == reason_t::CaughtUp || reason == reason_t::Removed || reason == reason_t::LeadershipLost || reason == reason_t::Fenced) {
					sources_->awaiting.erase(peer);
				}
			}
			trim_sources();
			++releases_;
		}
		wake_publication();
		// A learner's failed validation carries no durable term: consensus releases it Unavailable
		// (Rejected is its core refusing validated bytes), as it does a lost transfer.
		push(new notice_work([this, peer, key, refused = reason == cs::SnapshotReleaseReason::Unavailable, ended = false]() mutable {
			if (!ended) {
				if (refused) { check_refused_pin(key); }
				unpin_for(peer, key);
				ended = true;
			}
			return release_superseded();
		}));
	}
	// The learner: the image is the leader's bundle; stage its pin, then answer.
	void validate(cs::Token token, cs::LogBoundary boundary, cs::NodeId source, jn::ArtifactReader& image) override {
		// At or below what a sound replica applied, consensus refuses the image (caught up): only
		// a damaged replica's request installs there. Nothing is staged that would stay behind.
		if (!damaged_.load() && boundary.index <= applied_.load()) {
			loop_->driver().validated(id_, token);
			return;
		}
		std::optional<bundle> b;
		try {
			b = decode_whole(read_image(image)).b;
		} catch (const ::strata::unsupported& e) {
			fence(e.what());  // no build of this one reads it: refused before anything is staged
			loop_->driver().validation_failed(id_, token);
			return;
		} catch (...) {}
		if (!b || b->position != boundary.index || !loop_->fetch) {
			loop_->driver().validation_failed(id_, token);
			return;
		}
		started_task();
		task::spawn(loop_->scheduler(), stage_image(std::move(*b), source, token));
	}
	// consensus persisted the install: the replica becomes its bundle, on the chore after what
	// it queued below the boundary.
	void activate(cs::Token token, cs::LogBoundary boundary, jn::ArtifactReader& image) override {
		std::optional<whole> b;
		try {
			b = decode_whole(read_image(image));
		} catch (const ::strata::unsupported& e) {
			fence_local(e.what());  // refused before the activation changes a byte
			loop_->driver().activation_failed(id_, token, e.what());
			return;
		} catch (...) {}
		if (!b || b->b.position != boundary.index) {
			loop_->driver().activation_failed(id_, token, "strata::group: the install's image is not a bundle at its boundary");
			return;
		}
		started_task();
		task::spawn(loop_->scheduler(), activate_image(std::move(*b), token));
	}

private:
	// A bundle and its application state, both judged: every site that takes a bundle's bytes
	// decodes them here, so a version this build cannot read is refused before a byte changes.
	struct whole {
		bundle b;
		state_type state;
	};
	whole decode_whole(std::string_view bytes) const {
		auto b = decode(bytes);
		auto state = app_->decode(b.state);
		return {std::move(b), std::move(state)};
	}

	// --- the chore ------------------------------------------------------------------------

	// build_wait: the item waits for a segment build a worker runs; it stays at the front, and the
	// build's notifier resumes the chore (parallel-ingest "Waits").
	enum class step : std::uint8_t { done, more, stall, build_wait };
	// A chore item. A range is the queue's, freed once applied; a call is its awaiter's, and
	// finish() or abort() resumes the awaiter after the queue let go of it.
	struct work {
		virtual ~work() = default;
		virtual step run() = 0;
		virtual void finish() {}
		virtual void abort(std::exception_ptr) {}
		// A delivered range's last index, which a damaged replica acknowledges unapplied; 0 else.
		virtual cs::Index delivered() const noexcept { return 0; }
		work* next = nullptr;
		bool queued_owns = true;
		bool install = false;  // an install's own call: it runs while the replica is damaged
	};
	// The chore's queue, linked through its items: an idle group holds no block for it.
	struct work_queue {
		work *head = nullptr, *tail = nullptr;
		bool empty() const noexcept { return !head; }
		work* front() const noexcept { return head; }
		void push_back(work* w) noexcept {
			w->next = nullptr;
			(tail ? tail->next : head) = w;
			tail = w;
		}
		void push_front(work* w) noexcept {
			w->next = head;
			head = w;
			if (!tail) { tail = w; }
		}
		work* pop_front() noexcept {
			auto* w = head;
			head = w->next;
			if (!head) { tail = nullptr; }
			w->next = nullptr;
			return w;
		}
		// Everything, or everything after the front, leaves for the queue returned.
		work_queue take(bool keep_front) noexcept {
			work_queue out;
			if (keep_front && head) {
				out.head = head->next;
				out.tail = out.head ? tail : nullptr;
				head->next = nullptr;
				tail = head;
			} else {
				std::swap(out, *this);
			}
			return out;
		}
	};

	struct range_work final : work {
		range_work(group& g, cs::Committed c) : self(&g), range(std::move(c)) {}
		step run() override {
			const auto r = self->apply_entry(range.entries[next]);
			if (r != step::done) { return r; }
			if (++next < range.entries.size()) { return step::more; }
			self->notify_applied(range.entries.back().index);
			return step::done;
		}
		cs::Index delivered() const noexcept override { return range.entries.back().index; }
		group* self;
		cs::Committed range;
		std::size_t next = 0;
	};

	// A loop notice the chore carries out between entries, the queue's; a stall repeats it.
	struct notice_work final : work {
		explicit notice_work(std::function<step()> f) : fn(std::move(f)) {}
		step run() override { return fn(); }
		std::function<step()> fn;
	};

	// A call the chore runs for an awaiting task, which resumes on its own scheduler.
	struct call_work final : work {
		std::function<step()> fn;
		std::coroutine_handle<> handle;
		task::scheduler_ref home;
		std::exception_ptr error;
		step run() override {
			try {
				return fn();
			} catch (...) {
				error = std::current_exception();
				return step::done;
			}
		}
		void finish() override { home.post(handle); }
		void abort(std::exception_ptr e) override {
			error = std::move(e);
			home.post(handle);
		}
	};
	struct chore_awaiter {
		group* self;
		std::unique_ptr<call_work> w;
		bool front = false;
		call_work* raw = nullptr;
		bool await_ready() const noexcept { return false; }
		void await_suspend(std::coroutine_handle<> h) {
			w->handle = h;
			w->home = task::current();
			w->queued_owns = false;
			raw = w.get();
			self->push(raw, front);
		}
		void await_resume() const {
			if (raw->error) { std::rethrow_exception(raw->error); }
		}
	};
	// Resumes once the chore is idle: no item running, none to come once the group refuses them,
	// and no install task of the group's in flight (they hold the chore and touch the directory).
	struct idle_awaiter {
		group* self;
		std::coroutine_handle<> handle;
		task::scheduler_ref home;
		idle_awaiter* next = nullptr;
		bool await_ready() const {
			std::lock_guard lock(self->mu_);
			return !self->running_ && !self->tasks_;
		}
		bool await_suspend(std::coroutine_handle<> h) {
			handle = h;
			home = task::current();
			std::lock_guard lock(self->mu_);
			if (!self->running_ && !self->tasks_) { return false; }
			next = std::exchange(self->idle_, this);
			return true;
		}
		void await_resume() const noexcept {}
	};
	idle_awaiter chore_idle() { return idle_awaiter{this, {}, {}}; }

	// On the loop: the row's close, in now if the caller or any close(now) asks for it. The
	// row's close in flight is marked, so a close(now) arriving meanwhile joins it.
	task::task<void> close_row(cs::Close mode) {
		const auto taken = close_now_.load() ? cs::Close::now : mode;
		row_closing_ = true;
		row_mode_ = taken;
#ifdef STRATA_GROUP_TEST_HOOKS
		if (close_row_hook) { close_row_hook(taken); }
#endif
		try {
			co_await loop_->driver().close(id_, taken);
		} catch (...) {
			row_closing_ = false;
			throw;
		}
		row_closing_ = false;
	}
	// A close(now) that meets the row's close in flight in the deferred mode joins it: consensus
	// takes now while its Store has not closed (its joined closes).
	task::task<void> join_now() {
		if (task::current() != loop_->scheduler()) { co_await task::schedule_on{loop_->scheduler()}; }
		if (!row_closing_ || row_mode_ == cs::Close::now) { co_return; }
		row_mode_ = cs::Close::now;
		co_await loop_->driver().close(id_, cs::Close::now);
	}
	// The end of close() and of a failed open(): the group leaves the loop's table on the loop and
	// tears down, so the host may destroy it on any thread once it returns.
	task::task<void> leave() {
		if (task::current() != loop_->scheduler()) { co_await task::schedule_on{loop_->scheduler()}; }
		if (handoff_.armed()) { loop_->scheduler().cancel(handoff_); }
		loop_->detach(id_);
		attached_ = false;
		co_await tear_down();
	}
	// On the loop: items refused from here, the queue answered `closed`, every waiter failed; once
	// the chore is idle the file set closes, exclusive by then.
	task::task<void> tear_down() {
		work_queue left;
		{
			std::lock_guard lock(mu_);
			closed_ = true;
			if (!running_) { left = queue_.take(false); }  // stalled or held: no drain will drop them
		}
		while (!left.empty()) { drop(left.pop_front(), true); }
		fail_waiters(std::make_exception_ptr(cs::closed{}));
		wake_publication();
		co_await chore_idle();
		// No build's end reaches a closed group: the notifier goes with the index it belongs to.
		group_access<layout>::clear(built_);
		built_.reset();
		for (auto n = serving_.load(); n; n = serving_.load()) { serving_.wait(n); }
		files_.close();
	}
	bool torn_down() const {
		std::lock_guard lock(mu_);
		return closed_;
	}

	void blocking(task::task<void> work, const char* what) {
		const auto here = task::current();  // a scheduler pumped inline is not runs_here()
		if (loop_->scheduler().runs_here() || chore_.runs_here() || here == loop_->scheduler() || here == chore_ || ix_->lease().held_here()) {
			throw std::logic_error(std::string("strata::group: a blocking ") + what + " on the loop, the group's chore or under the index's write lease waits on itself");
		}
		handoff h;
		task::spawn(loop_->scheduler(), handed(std::move(work), h), [](std::exception_ptr) {});
		std::unique_lock lock(h.m);
		h.cv.wait(lock, [&] { return h.done; });
		if (h.error) { std::rethrow_exception(h.error); }
	}
	struct handoff {
		std::mutex m;
		std::condition_variable cv;
		bool done = false;
		std::exception_ptr error;
	};
	// The work's frame and every reference to its error end on the loop before the waiter wakes,
	// so the waiter holds the error's only reference and may destroy the group at once.
	static task::task<void> handed(task::task<void> work, handoff& h) {
		std::exception_ptr e;
		{
			task::task<void> w = std::move(work);
			try {
				co_await std::move(w);
			} catch (...) {
				e = std::current_exception();
			}
		}
		std::lock_guard lock(h.m);
		h.error = std::move(e);
		h.done = true;
		h.cv.notify_one();  // under the lock: the waiter's frame outlives it
	}

	// The awaiter keeps the item alive until it resumes: the queue hands it back, never frees it.
	chore_awaiter on_chore(std::function<void()> fn, bool front = false, bool install = false) {
		auto w = std::make_unique<call_work>();
		w->fn = [f = std::move(fn)] {
			f();
			return step::done;
		};
		w->install = install;
		return chore_awaiter{this, std::move(w), front};
	}
	chore_awaiter on_chore_step(std::function<step()> fn, bool front = false, bool install = false) {
		auto w = std::make_unique<call_work>();
		w->fn = std::move(fn);
		w->install = install;
		return chore_awaiter{this, std::move(w), front};
	}

	void push(work* w, bool front = false) {
		bool closed = false;
		{
			std::lock_guard lock(mu_);
			closed = closed_;
			if (!fenced_.load() && !closed) {
				if (front) {
					queue_.push_front(w);
					hold_.store(false);
				} else {
					queue_.push_back(w);
				}
				w = nullptr;
			}
		}
		if (w) { drop(w, closed); }
		kick();
	}
	// A refused item: a range is freed; a call answers `closed` once the close tore down, else
	// group_fenced.
	static void drop(work* w, bool closed) {
		if (w->queued_owns) {
			delete w;
		} else if (closed) {
			w->abort(std::make_exception_ptr(cs::closed{}));
		} else {
			w->abort(std::make_exception_ptr(group_fenced("strata::group: the replica fenced")));
		}
	}
	void kick() {
		{
			std::lock_guard lock(mu_);
			if (running_ || stalled_ || build_parked_ || hold_.load() || installing_.load() || queue_.empty()) { return; }
			running_ = true;
		}
		// Any thread (a build's end kicks from its builder): the drain starts on the chore, which
		// running_ keeps from tearing down first; one hop, as a spawn on the chore's thread.
		strata::spawn_from_any(chore_, drain());
	}
	// A build ended, on the thread that ended it: a parked item and a waiting checkpoint look again.
	void build_done() {
		seal_awaiter* sealing = nullptr;
		{
			std::lock_guard lock(mu_);
			build_parked_ = false;
			sealing = std::exchange(seal_waiter_, nullptr);
		}
		if (sealing) { strata::wake(sealing->home, sealing->handle); }
		kick();
	}
	// A checkpoint between its items, off the chore: resumes after a build's end once the seal's
	// builds' states were read under mu_ (no lost wakeup: build_done takes mu_ after the store).
	struct seal_awaiter {
		group* self;
		const std::vector<typename group_access<layout>::build_handle>* builds;
		std::coroutine_handle<> handle;
		task::scheduler_ref home;
		bool await_ready() const noexcept { return group_access<layout>::ended(*builds); }
		bool await_suspend(std::coroutine_handle<> h) {
			handle = h;
			home = task::current();
			std::lock_guard lock(self->mu_);
			if (group_access<layout>::ended(*builds)) { return false; }
			self->seal_waiter_ = this;
			return true;
		}
		void await_resume() const noexcept {}
	};
	// Every one of the seal's builds ended, built or failed, wherever it ran; a later build's end
	// wakes it early, and it waits again (parallel-ingest "Item 2's lifecycle").
	task::task<void> seal_built(const std::vector<typename group_access<layout>::build_handle>& builds) {
		for (;;) {
#ifdef STRATA_GROUP_TEST_HOOKS
			if (seal_wait_hook && !group_access<layout>::ended(builds)) { seal_wait_hook(0); }
#endif
			co_await seal_awaiter{this, &builds, {}, {}};
			if (group_access<layout>::ended(builds)) { break; }
#ifdef STRATA_GROUP_TEST_HOOKS
			if (seal_wait_hook) { seal_wait_hook(1); }
#endif
		}
#ifdef STRATA_GROUP_TEST_HOOKS
		if (seal_wait_hook) { seal_wait_hook(2); }
#endif
	}
	// The builds' count before a rotate or a drain, so a build that ends after it unparks.
	void note_builds() noexcept { build_seen_ = group_access<layout>::builds_finished(*ix_); }
	static step rotation_step(typename group_access<layout>::rotation r) {
		using rotation = typename group_access<layout>::rotation;
		return r == rotation::ready ? step::more : r == rotation::wait ? step::build_wait : step::stall;
	}
	task::task<void> drain() {
		for (;;) {
			work* w = nullptr;
			work* refused = nullptr;  // damaged: an item that does not run (refuse_damaged)
			work_queue left;  // a fence kept the running item, or the close tore down: they go now
			idle_awaiter* idle = nullptr;
			bool closed = false;
			transaction spent;  // a stopping chore's transaction, freed outside the lock
			{
				std::lock_guard lock(mu_);
				closed = closed_ && !fenced_.load();
				if (fenced_.load() || closed_) { left = queue_.take(false); }
				if (queue_.empty() || stalled_ || build_parked_ || hold_.load() || installing_.load()) {
					// An idle or closed group holds no transaction: its blocks and op capacity go
					// before another chore may start (millions of open groups per host).
					spent = std::exchange(tx_, {});
					running_ = false;
					if (!tasks_) { idle = std::exchange(idle_, nullptr); }
				} else {
					w = queue_.front();
					if (damaged_.load() && !w->install) { refused = queue_.pop_front(); }
				}
			}
			if (refused) {
				refuse_damaged(refused);
				continue;
			}
			if (!w) {
				// Neither touches the group: a resumed idle waiter may destroy it.
				while (!left.empty()) { drop(left.pop_front(), closed); }
				while (idle) {
					auto* i = std::exchange(idle, idle->next);
					i->home.post(i->handle);
				}
				co_return;
			}
			step r;
			try {
				const payload_work mark;  // the slot payload's own call (D169; catalog CT-R15)
				r = w->run();
			} catch (...) {
				// Damaged bytes: the item stays, and the next look refuses it (a range acknowledged).
				const auto e = std::current_exception();
				if (damage(e) && become_damaged(error_text(e))) {
					r = step::more;
				} else {
					fence(error_text(e));
					r = step::done;
				}
			}
#ifdef STRATA_GROUP_TEST_HOOKS
			if (r == step::build_wait && before_park) { before_park(); }
#endif
			{
				std::lock_guard lock(mu_);
				if (r == step::stall) { stalled_ = true; }
				// Parked unless a build ended since the item read the count (no lost wakeup).
				if (r == step::build_wait && group_access<layout>::builds_finished(*ix_) == build_seen_) { build_parked_ = true; }
				if (r == step::done) { queue_.pop_front(); }  // fence_local keeps the running item
			}
			if (r == step::stall && loop_->applied_past) { task::spawn(loop_->scheduler(), stall_on_loop(loop_, id_)); }
			if (r == step::done) {
				if (w->queued_owns) {
					delete w;
				} else {
					w->finish();
				}
			}
			co_await task::yield();
		}
	}

	// --- apply (D3, D18) ------------------------------------------------------------------

	step apply_entry(const cs::Entry& e) {
		if (e.kind == cs::EntryKind::Configuration) { membership_ = std::make_unique<const cs::Membership>(cs::decode_membership(e.payload)); }
		const entry view{e.index, e.term, e.kind, e.payload, membership_.get()};
		if (phase_ == phase::effects) {
			// 1. File effects from the entry's starting state, whatever strata will answer.
			try {
				app_->effects(state_, view, files_);
			} catch (const std::system_error& x) {
				if (x.code() == std::errc::no_space_on_device) { return step::stall; }
				throw;
			}
			phase_ = phase::strata;
		}
		verdict v;
		if (phase_ == phase::strata) {
			// 2. The strata write: a retryable answer repeats only this, filling the transaction again.
			tx_.clear();
			if (app_->transaction(state_, view, tx_)) {
				const auto r = write(tx_, e.index, e.term, v);
				if (r != step::done) { return r; }
			}
			phase_ = phase::effects;
		}
		// 3. The application state, verdict-independent; 4. the applied position, after strata's
		// write is visible; 5. the placement's quorum waiter.
		app_->advance(state_, view);
		applied_term_ = e.term;
		applied_.store(e.index, std::memory_order_release);
		answer_waiter(e.index, e.term, v);
		wake_readers(e.index);
		return step::done;
	}
	// One strata attempt at entry `at`'s position (index, 1), with the entry's term.
	step write(const transaction& t, cs::Index at, std::uint64_t term, verdict& v) {
		try {
			v = ix_->apply(t, files::position{at, 1}, term);
		} catch (const index_fenced&) {
			throw;
		} catch (...) {
			// A stage-1 throw rolled back with the position unmoved: retried after the chore
			// yields; the third at one entry fences the replica. Damage repairs at once.
			if (damage(std::current_exception()) || ++throws_ >= 3) { throw; }
			return step::more;
		}
		throws_ = 0;
		switch (v.result) {
		case verdict::flush_owed:
			// Installs what is built, freezes and queues the build; waits only under the memory bound.
			note_builds();
			return rotation_step(group_access<layout>::rotate(*ix_));
		case verdict::drain_owed:
			ix_->reclaim_for_space();
			return step::more;
		case verdict::map_owed:
			ix_->promote();
			return step::more;
		case verdict::no_space:
			// Retryable with the position unmoved (strata-nospace-position's contract).
			return step::stall;
		case verdict::skipped:
			// Only replay at or below P_H skips; above it, strata moved its position on a
			// retryable answer, which the contract forbids.
			if (files::position{at, 1} > head_) { throw group_fenced("strata::group: strata skipped an entry above its durable head"); }
			return step::done;
		default:
			return step::done;
		}
	}

	// The journal's closed-group answer (journal group_closed: the group closed before the
	// record was durable) is the group's `closed`, as consensus's own is.
	task::task<cs::Placement> place(std::string command, task::cancel_token token) {
		try {
			co_return co_await loop_->driver().propose(id_, std::move(command), std::move(token));
		} catch (const jn::group_closed&) {
			throw cs::closed{};
		}
	}

	// --- applied waiters (D4) -------------------------------------------------------------

	// Parked in readers_ until applied reaches `index`. Its entry is the claim: whoever takes it
	// out under mu_ (a wake, a refusal, the token's cancel) posts the one resume.
	struct applied_waiter {
		struct cancel {
			applied_waiter* w;
			void operator()() const noexcept { w->cancelled(); }
		};
		applied_waiter(group& g, cs::Index at, task::cancel_token t) : self(&g), index(at), token(std::move(t)) {}
		applied_waiter(const applied_waiter&) = delete;
		applied_waiter& operator=(const applied_waiter&) = delete;
		~applied_waiter() {
			if (!handle) { return; }
			{
				std::lock_guard lock(self->mu_);
				unlink();  // a frame destroyed while parked: before the callback can post it
			}
			callback.reset();
		}
		bool await_ready() {
			std::lock_guard lock(self->mu_);
			return settled();
		}
		// The callback registers before the waiter parks: a request it misses is seen here.
		bool await_suspend(std::coroutine_handle<> h) {
			handle = h;
			home = task::current();
			callback.emplace(token, cancel{this});
			std::lock_guard lock(self->mu_);
			if (settled()) { return false; }
			self->readers_.emplace(index, this);
			linked = true;
			return true;
		}
		void await_resume() {
			callback.reset();  // waits for a cancel running on another thread
			handle = {};   // resumed: the destructor needs no more of the group
			if (error) { std::rethrow_exception(error); }
		}
		// Under mu_: refused, applied, or cancelled (the Driver's error), in that order.
		bool settled() {
			if (self->refused_) {
				error = self->refused_;
				return true;
			}
			if (self->applied_.load() >= index) { return true; }
			if (token.requested()) {
				error = std::make_exception_ptr(task::cancelled{});
				return true;
			}
			return false;
		}
		void cancelled() noexcept {
			std::lock_guard lock(self->mu_);
			if (!linked) { return; }
			unlink();
			error = std::make_exception_ptr(task::cancelled{});
			home.post(handle);
		}
		// Under mu_: only its own entry.
		void unlink() noexcept {
			if (!linked) { return; }
			auto at = self->readers_.lower_bound(index);
			while (at->second != this) { ++at; }
			self->readers_.erase(at);
			linked = false;
		}
		group* self;
		cs::Index index;
		task::cancel_token token;
		std::coroutine_handle<> handle;
		task::scheduler_ref home;
		std::exception_ptr error;
		bool linked = false;  // in readers_, under mu_
		std::optional<task::cancel_callback<cancel>> callback;
	};
	applied_waiter applied_at(cs::Index index, task::cancel_token token = {}) { return applied_waiter(*this, index, std::move(token)); }
	// After applied moved to `through`: the reads waiting at or below it resume.
	void wake_readers(cs::Index through) {
		std::lock_guard lock(mu_);
		auto end = readers_.upper_bound(through);
		for (auto it = readers_.begin(); it != end; ++it) {
			it->second->linked = false;
			it->second->home.post(it->second->handle);
		}
		readers_.erase(readers_.begin(), end);
	}

	// --- quorum waiters (D4) --------------------------------------------------------------

	struct outcome {
		cs::Term term = 0;
		verdict v;
	};
	// A quorum waiter: its entry in waiters_ is the claim, and whoever takes it out under mu_
	// (apply, an install's cover, a refusal, the token's cancel) answers it and posts the one resume.
	struct pending {
		struct cancel {
			pending* p;
			void operator()() const noexcept { p->cancelled(); }
		};
		pending(group& g, task::cancel_token t) : self(&g), token(std::move(t)) {
			std::lock_guard lock(self->mu_);
			since = self->applied_.load();
			self->outstanding_.insert(since);
		}
		pending(const pending&) = delete;
		pending& operator=(const pending&) = delete;
		~pending() {
			{
				std::lock_guard lock(self->mu_);
				unlink();  // a frame destroyed while parked: before the callback can post it
				unclaim();
			}
			callback.reset();
		}
		// Registered or answered: apply need not keep outcomes for it any more.
		void unclaim() {
			if (!counted) { return; }
			counted = false;
			self->outstanding_.erase(self->outstanding_.find(since));
			const auto floor = self->outstanding_.empty() ? ~cs::Index(0) : *self->outstanding_.begin();
			self->recent_.erase(self->recent_.begin(), self->recent_.upper_bound(floor));
		}
		bool await_ready() {
			std::lock_guard lock(self->mu_);
			if (self->refused_) {
				error = self->refused_;
				return true;
			}
			if (auto it = self->recent_.find(placement.index); it != self->recent_.end()) {
				take(it->second);
				unclaim();
				return true;
			}
			if (placement.index <= self->covered_) {
				error = std::make_exception_ptr(cs::compacted{});
				unclaim();
				return true;
			}
			if (token.requested()) {
				error = std::make_exception_ptr(task::cancelled{});
				unclaim();
				return true;
			}
			return false;
		}
		// The callback registers before the waiter links: a request it misses is seen here.
		void await_suspend(std::coroutine_handle<> h) {
			handle = h;
			home = task::current();
#ifdef STRATA_GROUP_TEST_HOOKS
			if (before_cancel_callback) { before_cancel_callback(); }
#endif
			callback.emplace(token, cancel{this});
			std::lock_guard lock(self->mu_);
			// Between await_ready and here the chore may have applied it, or the group refused.
			if (auto it = self->recent_.find(placement.index); it != self->recent_.end()) {
				take(it->second);
				unclaim();
				home.post(handle);
				return;
			}
			if (self->refused_) {
				error = self->refused_;
				unclaim();
				home.post(handle);
				return;
			}
			if (placement.index <= self->covered_) {
				error = std::make_exception_ptr(cs::compacted{});
				unclaim();
				home.post(handle);
				return;
			}
			if (token.requested()) {
				error = std::make_exception_ptr(task::cancelled{});
				unclaim();
				home.post(handle);
				return;
			}
			self->waiters_.emplace(placement.index, this);
			linked = true;
			unclaim();
		}
		void await_resume() {
			callback.reset();  // waits for a cancel running on another thread
			if (error) { std::rethrow_exception(error); }
		}
		// The token fired: unanswered, it leaves waiters_ and answers the unknown outcome.
		void cancelled() noexcept {
			std::lock_guard lock(self->mu_);
			if (!linked) { return; }
			unlink();
			error = std::make_exception_ptr(task::cancelled{});
			home.post(handle);
		}
		// Under mu_: only its own entry.
		void unlink() noexcept {
			if (!linked) { return; }
			auto at = self->waiters_.lower_bound(placement.index);
			while (at->second != this) { ++at; }
			self->waiters_.erase(at);
			linked = false;
		}
		void take(const outcome& o) {
			if (o.term != placement.term) {
				error = std::make_exception_ptr(cs::superseded{});
			} else {
				result = o.v;
			}
		}
		group* self;
		task::cancel_token token;
		cs::Placement placement;
		std::optional<verdict> result;
		std::exception_ptr error;
		std::coroutine_handle<> handle;
		task::scheduler_ref home;
		cs::Index since = 0;  // applied when it started: its placement is above
		bool linked = false, counted = true;  // linked: in waiters_, under mu_
		std::optional<task::cancel_callback<cancel>> callback;
	};
	// Every waiter at `index` answers: a later term may place again at an index whose earlier
	// placement this replica has not yet applied, and only the entry's own term takes `v`.
	void answer_waiter(cs::Index index, cs::Term term, const verdict& v) {
		std::lock_guard lock(mu_);
		auto [at, end] = waiters_.equal_range(index);
		for (auto it = at; it != end; ++it) {
			auto* p = it->second;
			p->linked = false;
			p->take(outcome{term, v});
			p->home.post(p->handle);
		}
		waiters_.erase(at, end);
		// A proposal not yet registered is placed above the applied index it started at.
		if (!outstanding_.empty() && index > *outstanding_.begin()) { recent_[index] = outcome{term, v}; }
	}
	// Applied moved to `through` past entries it never applied (adopt): the image holds each
	// covered index's entry or another term's, so its quorum waiters, registered now or later,
	// answer `compacted`, and the reads waiting at or below it resume.
	void answer_covered(cs::Index through) {
		{
			std::lock_guard lock(mu_);
			covered_ = std::max(covered_, through);
			auto end = waiters_.upper_bound(through);
			for (auto it = waiters_.begin(); it != end; ++it) {
				auto* p = it->second;
				p->linked = false;
				p->error = std::make_exception_ptr(cs::compacted{});
				p->home.post(p->handle);
			}
			waiters_.erase(waiters_.begin(), end);
		}
		wake_readers(through);
	}

	// --- checkpoint (D16) -----------------------------------------------------------------

	// Step 1, between two entries: P_b is the applied position. If strata's position is below
	// it (chunks, NoOps), an empty transaction there moves it; it retries like any entry.
	std::function<step()> capture_work(bundle& b) {
		return [this, &b] {
			const cs::Index at = applied_.load();
			if (ix_->applied() < files::position{at, 1}) {
				verdict v;
				const auto r = write(transaction{}, at, applied_term_, v);  // the term of the entry at P_b
				if (r != step::done) { return r; }
			}
			b.position = at;
			b.term = applied_term_;
			b.files = files_.capture();
			b.state = app_->encode(state_);
			b.membership = membership_ ? std::optional<cs::Membership>(*membership_) : std::nullopt;
			return step::done;
		};
	}
	// The checkpoint's chore items (D5; parallel-ingest "The group's driver"). Item 1 captures
	// P_b, seals strata there and takes the seal's builds; off the chore the checkpoint waits for
	// them to end (seal_built), then queues item 2, which installs them, syncs the named files and
	// writes the sealed commit, with entries above P_b applied meanwhile. While a peer
	// awaits an install, or a release waits for a commit, item 1 does it all, as one item: the
	// commit and the pin or the releases with no apply between (D199).
	struct made_checkpoint {
		bool fresh = false, fits = true, captured = false;
		bool voided = false;  // an image install superseded the seal (D209): no commit, no publication
		std::uint64_t sealed = 0;  // the seal's freeze number, for item 2; 0 in the one-item form
		std::vector<typename group_access<layout>::build_handle> builds;  // the seal's, item 1 took them
		std::string bytes;
		std::exception_ptr failed;
	};
	std::function<step()> checkpoint_work(bundle& b, made_checkpoint& out) {
		return [this, &b, &out, capture = capture_work(b)] {
			if (!out.captured) {
				if (const auto r = capture(); r != step::done) { return r; }
				// Nothing applied past the last bundle: it is this checkpoint (consensus refuses a
				// capture at or below its base).
				if (b.position <= published_.load()) { return step::done; }
				out.fresh = true;
				out.bytes = encode(b);
				// The admission reserves at least the bundle and the log's bound from its replacement
				// pool: one that cannot hold them would wait forever, so it fails here, before any sync.
				if (log_bound_ + out.bytes.size() > replacement_pool_) {
					out.fits = false;
					return step::done;
				}
				out.captured = true;
				if (!pin_wanted(b) && !release_owed()) {
					try {
						out.sealed = group_access<layout>::seal(*ix_);
						out.builds = group_access<layout>::seal_builds(*ix_, out.sealed);
					} catch (...) {
						out.failed = std::current_exception();
					}
					return step::done;
				}
			}
			// The one-item form: every build in place (claim, then wait), then the commit.
			note_builds();
			if (const auto r = rotation_step(group_access<layout>::drain_builds(*ix_)); r != step::more) { return r; }
			try {
				sync_and_commit(b);
				// The releases that waited for a head move run at this commit's head (D199).
				if (release_pins(b.position) == step::stall) { release_later(); }
			} catch (...) {
				out.failed = std::current_exception();
			}
			return step::done;
		};
	}
	// Item 2, queued once the seal's builds ended: they install (a range's rotate or a synchronous
	// caller may have installed them first), the named files synced, the sealed commit at P_b (P_H
	// >= P_b) and its finish, then the index's device settled, as sync_and_commit does. Its claim
	// finds none queued. It never pins or releases: a flight or a release that starts meanwhile
	// waits for the one-item form.
	std::function<step()> complete_work(bundle& b, made_checkpoint& out) {
		return [this, &b, &out] {
			// An image installed while the seal was pending ended it: the newer image wins (D209).
			if (group_access<layout>::seal_void(*ix_, out.sealed)) {
				out.voided = true;
				return step::done;
			}
			note_builds();
			if (const auto r = rotation_step(group_access<layout>::settle_seal(*ix_, out.sealed)); r != step::more) { return r; }
			try {
				sync_and_commit(b, out.sealed);
			} catch (...) {
				out.failed = std::current_exception();
			}
			return step::done;
		};
	}
	// Whether a release waits for a commit that keeps the head (release_pins' work, D199).
	bool release_owed() const {
		std::lock_guard lock(mu_);
		if (!sources_) { return false; }
		if (!sources_->stale.empty()) { return true; }
		for (const auto& [at, p] : sources_->pins) {
			if (at != recovered_.position && p->flights.empty()) { return true; }
		}
		return false;
	}
	// A bundle's bytes as consensus's capture: a checkpoint's, or the re-found's base.
	struct source {
		std::string bytes;
		std::size_t at = 0;
		cs::Index through;
		cs::Term term;
		std::uint64_t epoch;
		cs::CaptureMetadata metadata() const { return {0, through, term, epoch}; }
		std::size_t read(std::span<char> out) {
			const auto n = std::min(out.size(), bytes.size() - at);
			std::copy_n(bytes.data() + at, n, out.data());
			at += n;
			return n;
		}
	};
	// A checkpoint, its serializer held. The close tears down under it, so a checkpoint after the
	// teardown is refused at its capture (`closed`) and none is torn down mid-way.
	task::task<cs::CheckpointPublished> checkpoint_held(task::cancel_token token = {}) {
		forget_awaiting();
		bundle b;
		made_checkpoint made;
		co_await on_chore_step(checkpoint_work(b, made));
		if (made.sealed && !made.failed) {
			// Not cancellable: the serializer stays held until the seal commits, so one seal is
			// pending at most; `token` reaches only the publication.
			co_await seal_built(made.builds);
			co_await on_chore_step(complete_work(b, made));
		}
		if (!made.fresh || made.voided) { co_return cs::CheckpointPublished{0, published_.load()}; }
		if (!made.fits) { throw std::length_error("strata::group: a checkpoint cannot fit the admission's replacement pool (size it to the group's limits)"); }
		if (made.failed) {
			if (!damaged_.load()) { fence(error_text(made.failed)); }
			std::rethrow_exception(made.failed);
		}
		const auto cap = made.bytes.size();
		// consensus refuses a checkpoint past a Sending flight's bundle (Busy): the publication
		// waits for the next release and retries the same bundle, its pin kept (D5); once a close
		// began it answers Busy at once.
		cs::CheckpointPublished published{};
		for (;;) {
			std::uint64_t seen = 0;
			{
				std::lock_guard lock(mu_);
				seen = releases_;
			}
			std::exception_ptr refused;
			bool busy = false;
			try {
				published = co_await loop_->driver().checkpoint(id_, cap, source{made.bytes, 0, b.position, b.term, epoch_.load()}, token);
			} catch (const cs::rejected& r) {
				refused = std::current_exception();
				busy = r.reason == cs::RejectReason::Busy;
			} catch (...) {
				refused = std::current_exception();
			}
			if (!refused) { break; }
			if (busy && flight_since(seen)) { co_await release_since(seen); }
			if (!busy || closing_.load() || !flight_since(seen) || fenced_.load() || torn_down()) {
				release_later();  // an unpublished bundle's pin goes
				std::rethrow_exception(refused);
			}
		}
		published_.store(std::max(published_.load(), published.through));
		co_await on_chore([&] {
			if (published.through == b.position) { recovered_ = b; }
			files_.unlink_retired(unlink_through(b.position));
			release_later();
		});
		co_return published;
	}
	// Steps 2 and 3: the named files and the directory synced, then strata committed at P_b
	// (P_H >= P_b). While a peer awaits an install and strata is at P_b, that commit is the pin
	// of the bundle (make_pin's checkpoint commits and pins it). The index's device is settled
	// after the commit, so the checkpoint's and the close's records never forget a log the index
	// lacks (group-close.md); commit_at settled the journal's before it.
	// With `sealed`, item 2's: that seal's commit, which never pins.
	void sync_and_commit(const bundle& b, std::uint64_t sealed = 0) {
		files_.sync(b.files);
		std::shared_ptr<pinned> p;
		commit_at(b.position, [&] {
			if (sealed) {
				group_access<layout>::commit_sealed(*ix_, sealed);
				return;
			}
			if (!pin_wanted(b)) {
				ix_->commit();
				return;
			}
			try {
				p = std::make_shared<pinned>(pinned{make_pin(*ix_, files_.io(), b), {}});
			} catch (...) {
				// A segment that fails its footer check: damaged, as make_pinned's; else the commit
				// failed, and the checkpoint fences.
				const auto e = std::current_exception();
				if (damage(e) && become_damaged("strata::group: the checkpoint's pin met damage: " + error_text(e))) { throw replica_damaged(error_text(e)); }
				throw;
			}
		});
		settle(files_.io());
		if (p) {
			std::lock_guard lock(mu_);
			made_sources().pins.emplace(b.position, std::move(p));
		}
	}

	// Every strata commit of the group's that moves its head, at the head `head` it records (D197,
	// group-close.md): past strata's durable head, the journal's device is settled first, so the
	// index never names a log a cut loses. A commit that keeps the head issues nothing.
	template <class F>
	decltype(auto) commit_at(cs::Index head, F&& commit) {
		if (head > ix_->manifest().applied_index) { settle_journal(); }
		return std::forward<F>(commit)();
	}
	// What `io`'s syncs pushed, put ahead of every later write (the rule table, D199): a device
	// flush on two devices in plain mode, a barrier on one, nothing in full mode.
	void settle(jn::IO& io) {
		const auto named = loop_->durability;
		if (named.full) { return; }
		if (named.one_device) {
			io.order_files_and_directory({});
		} else {
			io.flush_device();
		}
	}
	// The journal's device settled: every bundle published before the call is ahead of what
	// follows, so a cut restores none older, and the set files they retired may go (unlink_through).
	void settle_journal() {
		const auto published = published_.load();
		settle(loop_->host().io());
		if (published > journal_settled_.load()) { journal_settled_.store(published); }
	}
	// Whether a strata commit now would record a head past the durable one.
	bool head_moves() const { return ix_->applied().index > ix_->manifest().applied_index; }

	// --- recovery (D16) -------------------------------------------------------------------

	// What the open's recover gate accepts (journal-binding.md D2): strata's head H = (P_H, T_H),
	// and a complete stage's bundle S only above P_H (a stage a crash left below P_H would admit a
	// journal older than the index: design check G1). A replica marked damaged binds nothing.
	struct opening_binding {
		cs::LogBoundary head{0, 0};
		std::vector<cs::LogBoundary> accept;
		bool damaged = false;
		std::optional<refound_marker> marker;  // a re-found's, until the target's open unlinks it
	};
	opening_binding binding() {
		opening_binding b;
		b.head = {ix_->applied().index, ix_->applied_term()};
		b.marker = read_marker(files_.io());
		b.damaged = marked_damaged(files_.io());
		if (b.damaged) { return b; }
		b.accept.push_back(b.head);
		if (auto s = staged(files_.io()); s && s->base.position > b.head.index) { b.accept.push_back({s->base.position, s->base.term}); }
		return b;
	}
	// The open's rules 1 and 2 with a re-found's marker (refound.md), and the old group still held
	// at the marker's incarnation under this id, which refound_finish leaves first. On the loop.
	void refound_rules(const refound_marker& m) const {
		const auto hex = [](const auto& bytes) {
			static constexpr char digits[] = "0123456789abcdef";
			std::string out;
			for (const char c : bytes) {
				out.push_back(digits[(static_cast<unsigned char>(c) >> 4) & 0xf]);
				out.push_back(digits[static_cast<unsigned char>(c) & 0xf]);
			}
			return out;
		};
		const auto named = [&](const cs::Identity& cluster, const cs::Identity& configuration, cs::NodeId local, const jn::Identity& journal) {
			return "cluster " + hex(cluster) + ", configuration " + hex(configuration) + ", local " + std::to_string(local) + ", journal " + hex(journal);
		};
		if (m.target != id_) {
			throw group_fenced("strata::group: group " + std::to_string(id_) + " was re-founded as group " + std::to_string(m.target) + " of cluster " + hex(m.cluster));
		}
		if (m.cluster != configuration_.cluster || m.configuration != configuration_.configuration || m.local != configuration_.local || m.identity != identity_) {
			throw group_fenced("strata::group: the open's identities (" + named(configuration_.cluster, configuration_.configuration, configuration_.local, identity_) +
				") differ from the re-found marker's (" + named(m.cluster, m.configuration, m.local, m.identity) + ")");
		}
		if (m.old_id == id_ && loop_->host().status(id_) != jn::GroupStatus::none) {
			if (const auto e = loop_->host().entry(id_); e && e->incarnation == m.old_incarnation) {
				throw group_fenced("strata::group: the host still holds the re-found's old group " + std::to_string(id_) + " at incarnation " + std::to_string(m.old_incarnation) +
					": refound_finish leaves it first");
			}
		}
	}
	// The gate's refusal, naming H, the log's base and last, and the remedy (D6).
	static std::string refusal(const opening_binding& b, const cs::recover_refused& r) {
		const auto h = "strata's durable head P_H = " + std::to_string(b.head.index) + " (term " + std::to_string(b.head.term) + ")";
		const auto log = "base (" + std::to_string(r.base.index) + ", term " + std::to_string(r.base.term) + "), last " + std::to_string(r.last);
		if (b.head.index > 0 && b.head.term == 0) {  // no entry past base 0 has term 0: H matches nothing
			return "strata::group: " + h + " predates the applied term (the index was written before strata kept it); " + log +
				"; a replacement snapshot is owed: reinstall it, or replace this member";
		}
		if (b.head.index > r.last) {
			return "strata::group: " + h + " is past the recovered log's end E = " + std::to_string(r.last) + ": the journal is older than the index; " + log +
				"; put its journal back, or replace this member";
		}
		if (b.head.index < r.base.index) {
			return "strata::group: " + h + " is below the recovered log's " + log + ": the index is older than the journal; put its index back, or reinstall it";
		}
		return "strata::group: the recovered log holds another term at " + h + ": another history; " + log + "; replace this member";
	}

	// strata at its head P_H, the borrowed index's (its durable head once opened, or past it when
	// an earlier group over it closed); the file set as the bundle names it; the application state
	// loaded. Core then delivers every committed entry above P_b: file effects re-run, strata
	// skips at or below P_H; the open's gate checked that the recovered log holds P_H's entry.
	// With no bundle, the membership in force is the founding one (`seed`), as consensus's Core
	// takes it at create; a joiner's is unknown until its install or its join's entry.
	void recover(std::optional<whole> restored, std::optional<cs::Membership> seed) {
		if (!restored) {
			bundle none;
			none.membership = std::move(seed);
			adopt(none, state_type{});
		} else {
			adopt(restored->b, std::move(restored->state));
		}
		// A pin outlives its process in strata's manifest; no flight does. Its release commits,
		// so it waits on the chore, where short of space it stalls and never fails the open.
		auto stale = held_pins(files_.io());
		if (stale.empty()) { return; }
		{
			std::lock_guard lock(mu_);
			made_sources().stale = std::move(stale);
		}
		release_later();
	}
	// The replica as bundle `b` names it, strata open: a complete stage for `b` activates first
	// (install's resume), then strata at P_H >= P_b, the set at the bundle's lengths, the state.
	// Recovery's, and an install's activation, which so is what a restore after a crash does.
	// A replica marked damaged, or whose set fails its checks, adopts the bundle's position only,
	// damaged, and reinstalls (repair.hh); an activation that replaced its bytes ends the damage.
	// `state` is the bundle's, decoded by decode_whole before any of this changed a byte.
	void adopt(const bundle& b, state_type state) {
		recovered_ = b;
		try {
			if (commit_at(b.position, [&] { return ::strata::group::resume(files_.io(), b, *ix_); })) {
				installs_.fetch_add(1);
				installed_at_.store(b.position);
			}
		} catch (const replica_damaged& e) {  // a staged file failed its check: marked, stage swept
			if (marked_damaged(files_.io())) { return adopt_damaged(b, e.what()); }
		}
		if (marked_damaged(files_.io())) { return adopt_damaged(b); }
		release_quarantine(files_.io());
		head_ = ix_->applied();
		if (b.position > head_.index) { throw group_fenced("strata::group: the bundle is past strata's durable head (P_b > P_H)"); }
		// The restored bundle may be in the journal drive's cache only (a kill's reopen): the journal's
		// device is settled before recovery removes a name it omits, so no cut restores an older
		// bundle that names it (group-close.md, the removals' row 3).
		try {
			files_.recover(b.files, [this] { settle_journal(); });
		} catch (const file_set_damage& e) {
			mark_damaged(files_.io(), e.what());
			return adopt_damaged(b, e.what());
		}
		state_ = std::move(state);
		membership_ = b.membership ? std::make_unique<const cs::Membership>(*b.membership) : nullptr;
		applied_term_ = b.term;
		phase_ = phase::effects;
		throws_ = 0;
		readable_at_.store(head_.index, std::memory_order_release);
		applied_.store(b.position, std::memory_order_release);
		published_.store(b.position);
		if (damaged_.load()) {
			std::lock_guard lock(mu_);
			damaged_.store(false);
			if (refused_by_damage_) {
				refused_ = nullptr;
				refused_by_damage_ = false;
			}
		}
		answer_covered(b.position);
	}
	// The damage's reason: the newest found, else the marker's text (a reopen's).
	void adopt_damaged(const bundle& b, std::optional<std::string> found = std::nullopt) {
		state_ = state_type{};
		membership_.reset();  // unknown until the reinstall's activation
		applied_term_ = b.term;
		phase_ = phase::effects;
		throws_ = 0;
		applied_.store(b.position, std::memory_order_release);
		published_.store(b.position);
		answer_covered(b.position);
		std::string reason = "strata::group: the replica is marked damaged";
		if (found) {
			reason = std::move(*found);
		} else if (auto f = repair_detail::open_if(files_.io(), repair_detail::marker)) {
			try {
				if (auto text = index_detail::read_all(*f); !text.empty()) { reason = std::move(text); }
			} catch (...) {}
		}
		enter_damaged(std::move(reason));
	}

	// --- install (docs/mechanisms/group-install.md) ---------------------------------------

	// The learner's fetches in flight at once, each up to 64 KiB.
	static constexpr std::size_t install_window = 4;
	struct pinned {
		install_pin pin;
		std::set<std::pair<cs::NodeId, cs::Token>> flights;  // (peer, transfer) holding it
	};
	// A leader's install state, made at its first install notice and freed once it holds
	// nothing, so an idle group carries one pointer for it. Under mu_.
	struct sources {
		std::map<cs::NodeId, cs::Token> needed;              // peers below the base, by their flight in progress
		std::set<cs::NodeId> awaiting;                       // peers awaiting an install, across flights (D5)
		std::map<cs::Index, std::shared_ptr<pinned>> pins;  // by P_b
		std::vector<std::uint64_t> stale;                    // generations an earlier process pinned
	};
	sources& made_sources() {
		if (!sources_) { sources_ = std::make_unique<sources>(); }
		return *sources_;
	}
	void trim_sources() {
		if (sources_ && sources_->needed.empty() && sources_->awaiting.empty() && sources_->pins.empty() && sources_->stale.empty()) { sources_.reset(); }
	}
	static std::string read_image(jn::ArtifactReader& r) {
		std::string bytes(std::size_t(r.descriptor().length), '\0');
		for (std::size_t at = 0; at < bytes.size();) {
			const auto n = r.read_at(at, std::span<char>(bytes.data() + at, std::min<std::size_t>(bytes.size() - at, 65536)));
			if (!n) { throw std::runtime_error("strata::group: an image ends before its length"); }
			at += n;
		}
		return bytes;
	}
	// On the chore, between entries: the flight's pin of the latest bundle, made once per bundle
	// and kept until a later one supersedes it. consensus sends the image as the flight starts,
	// so a learner's fetch can outrun this pin; its validation fails and the next flight finds
	// the pin. A key at another boundary (a later bundle published) pins nothing. A pin holds
	// strata at the bundle itself (D5): with strata past it, a pinning checkpoint publishes a
	// new bundle pinned, and the next flight installs that one.
	void pin_for(cs::NodeId peer, cs::SnapshotKey key) {
		if (key.boundary.index != recovered_.position || !recovered_.position || damaged_.load()) { return; }
		std::shared_ptr<pinned> p;
		{
			std::lock_guard lock(mu_);
			if (sources_) {
				if (auto it = sources_->pins.find(key.boundary.index); it != sources_->pins.end()) { p = it->second; }
			}
		}
		if (!p && ix_->applied().index != recovered_.position) {
			start_pinning();
			return;
		}
		if (!p && !(p = make_pinned(recovered_))) { return; }
		std::lock_guard lock(mu_);
		p->flights.emplace(peer, key.transfer);
		made_sources().pins.emplace(key.boundary.index, std::move(p));
	}
	// The pin of bundle `b`, strata at it; null when strata is elsewhere, its generation is not
	// retained, or a segment fails its footer check: this source is damaged then, and repairs as
	// a read that met it would (it hands leadership off first).
	std::shared_ptr<pinned> make_pinned(const bundle& b) {
		try {
			return std::make_shared<pinned>(pinned{commit_at(b.position, [&] { return make_pin(*ix_, files_.io(), b); }), {}});
		} catch (...) {
			const auto e = std::current_exception();
			if (damage(e) && !become_damaged("strata::group: the pin met damage: " + error_text(e))) { fence(error_text(e)); }
			return nullptr;
		}
	}
	// While a peer awaits an install, a checkpoint at strata's own position pins (D5).
	bool pin_wanted(const bundle& b) const {
		if (damaged_.load() || ix_->applied().index != b.position) { return false; }
		std::lock_guard lock(mu_);
		return sources_ && !sources_->awaiting.empty();
	}
	// One pinning checkpoint at a time, on the loop, counted as an install task: the teardown
	// waits for it, and it starts nothing once the close began.
	void start_pinning() {
		{
			std::lock_guard lock(mu_);
			if (pinning_ || closed_) { return; }
			pinning_ = true;
			++tasks_;
		}
		task::spawn(loop_->scheduler(), pinning_checkpoint());
	}
	task::task<void> pinning_checkpoint() {
		const task_scope counted{this};
		if (task::current() != loop_->scheduler()) { co_await task::schedule_on{loop_->scheduler()}; }
		if (!closing_.load() && !fenced_.load()) {
			try {
				(void)co_await checkpoint();
			} catch (...) {}  // the next flight's SnapshotNeeded starts another
		}
		std::lock_guard lock(mu_);
		pinning_ = false;
	}
	// On the loop, at each checkpoint: a peer awaits only this leader's install while it is a
	// member; a replica that no longer leads forgets every one (no release names a peer between
	// two flights).
	void forget_awaiting() {
		if (!loop_->scheduler().runs_here() && task::current() != loop_->scheduler()) { return; }
		const auto s = loop_->driver().state(id_);
		std::lock_guard lock(mu_);
		if (!sources_ || sources_->awaiting.empty()) { return; }
		if (!s || s->role != cs::Role::Leader) {
			sources_->awaiting.clear();
		} else if (!s->membership.members.empty()) {
			std::erase_if(sources_->awaiting, [&](cs::NodeId peer) {
				return std::none_of(s->membership.members.begin(), s->membership.members.end(), [&](const cs::Member& m) { return m.node == peer || m.incarnation == peer; });
			});
		}
		trim_sources();
	}
	// A flight that can explain a Busy refusal: one in progress, or one released since `seen`.
	bool flight_since(std::uint64_t seen) const {
		std::lock_guard lock(mu_);
		return releases_ != seen || (sources_ && !sources_->needed.empty());
	}
	// Resumes once a flight was released after `seen`, or a close began, or the group fenced or
	// tore down.
	struct release_awaiter {
		group* self;
		std::uint64_t seen;
		bool done() const { return self->releases_ != seen || self->closed_ || self->closing_.load() || self->fenced_.load(); }
		bool await_ready() const {
			std::lock_guard lock(self->mu_);
			return done();
		}
		bool await_suspend(std::coroutine_handle<> h) {
			std::lock_guard lock(self->mu_);
			if (done()) { return false; }
			self->publication_ = h;
			self->publication_home_ = task::current();
			return true;
		}
		void await_resume() const noexcept {}
	};
	release_awaiter release_since(std::uint64_t seen) { return release_awaiter{this, seen}; }
	void wake_publication() {
		std::coroutine_handle<> h;
		task::scheduler_ref home;
		{
			std::lock_guard lock(mu_);
			h = std::exchange(publication_, nullptr);
			home = publication_home_;
		}
		if (h) { home.post(h); }
	}
	// On the chore: the flight failed (the learner may have refused its bytes), so the pin is read
	// again; bytes that changed since it was made are this source's damage, and it hands off.
	void check_refused_pin(cs::SnapshotKey key) {
		if (damaged_.load()) { return; }
		std::shared_ptr<pinned> p;
		{
			std::lock_guard lock(mu_);
			if (sources_) {
				if (auto it = sources_->pins.find(key.boundary.index); it != sources_->pins.end()) { p = it->second; }
			}
		}
		if (!p) { return; }
		try {
			check_pin(files_.io(), p->pin);
		} catch (...) {
			const auto e = std::current_exception();
			if (damage(e) && !become_damaged("strata::group: a refused pin fails its check: " + error_text(e))) { fence(error_text(e)); }
		}
	}
	// The flight ended: its pin stays while its bundle is the latest, for the next flight.
	void unpin_for(cs::NodeId peer, cs::SnapshotKey key) {
		std::lock_guard lock(mu_);
		if (!sources_) { return; }
		if (auto it = sources_->pins.find(key.boundary.index); it != sources_->pins.end()) { it->second->flights.erase({peer, key.transfer}); }
	}
	// Releases the pins an earlier process left, then each pin no flight holds whose bundle a
	// later one superseded, then the set's retired files it held.
	step release_superseded() {
		if (const auto r = release_pins(); r != step::done) { return r; }
		files_.unlink_retired(unlink_through(published_.load()));
		return step::done;
	}
	// The releases, each a strata commit, only with strata at its durable head, so none moves it
	// (D199): one that would waits, and the next checkpoint runs it right after its commit. A pin
	// at `keep` stays (that checkpoint's own). Short of space it stalls as an apply does, the pin
	// kept for the retry after resume().
	step release_pins(cs::Index keep = 0) {
		for (;;) {
			std::uint64_t generation = 0;
			{
				std::lock_guard lock(mu_);
				if (!sources_ || sources_->stale.empty()) { break; }
				generation = sources_->stale.back();
			}
			if (head_moves()) { return step::done; }
			try {
				ix_->release(generation);
			} catch (const std::system_error& x) {
				if (x.code() == std::errc::no_space_on_device) { return step::stall; }
				throw;
			}
			std::lock_guard lock(mu_);
			if (sources_ && !sources_->stale.empty()) { sources_->stale.pop_back(); }
			trim_sources();
		}
		for (;;) {
			std::shared_ptr<pinned> gone;
			{
				std::lock_guard lock(mu_);
				if (!sources_) { break; }
				for (const auto& [at, p] : sources_->pins) {
					if (at != recovered_.position && at != keep && p->flights.empty()) {
						gone = p;
						break;
					}
				}
			}
			if (!gone) { break; }
			if (head_moves()) { return step::done; }
			try {
				release_pin(*ix_, gone->pin);
			} catch (const std::system_error& x) {
				if (x.code() == std::errc::no_space_on_device) { return step::stall; }
				throw;
			}
			std::lock_guard lock(mu_);
			if (sources_) { sources_->pins.erase(gone->pin.base.position); }
			trim_sources();
		}
		return step::done;
	}
	void release_later() {
		push(new notice_work([this] { return release_superseded(); }));
	}
	// A learner's install tasks (stage, activation), counted on the loop before each starts; the
	// scope's end is the task's last touch of the group, so a teardown it wakes may destroy it.
	void started_task() {
		std::lock_guard lock(mu_);
		++tasks_;
	}
	struct task_scope {
		group* self;
		~task_scope() {
			idle_awaiter* idle = nullptr;
			{
				std::lock_guard lock(self->mu_);
				if (!--self->tasks_ && !self->running_) { idle = std::exchange(self->idle_, nullptr); }
			}
			while (idle) {
				auto* i = std::exchange(idle, idle->next);
				i->home.post(i->handle);
			}
		}
	};
	// A serve in flight, counted while it may read the directory.
	struct serve_scope {
		std::atomic<unsigned>& n;
		explicit serve_scope(std::atomic<unsigned>& c) : n(c) { n.fetch_add(1); }
		~serve_scope() {
			if (n.fetch_sub(1) == 1) { n.notify_all(); }
		}
	};
	// The close's, once its row closed: every pin released with strata at its durable head; one
	// that fails, or that would move the head (a close that published nothing past it), stays in
	// strata's manifest for the next open to release (D199).
	void release_pins_held() {
		std::map<cs::Index, std::shared_ptr<pinned>> held;
		std::vector<std::uint64_t> stale;
		{
			std::lock_guard lock(mu_);
			if (sources_) {
				held.swap(sources_->pins);
				stale.swap(sources_->stale);
			}
			trim_sources();
		}
		for (const auto& [at, p] : held) { stale.push_back(p->pin.generation); }
		for (const auto g : stale) {
			if (head_moves()) { return; }
			try {
				ix_->release(g);
			} catch (...) {}
		}
	}
	// A retired set file goes once a bundle past its retire is settled in the journal, so no cut
	// restores one that names it (group-close.md, the removals' row 1), and no live pin names it.
	cs::Index unlink_through(cs::Index through) const {
		through = std::min(through, journal_settled_.load());
		std::lock_guard lock(mu_);
		return !sources_ || sources_->pins.empty() ? through : std::min(through, sources_->pins.begin()->first);
	}
	// The learner's stage: the pin from the image's source, then the chore held for the stage
	// alone (apply waits behind it), then the answer on the loop. A failure answers
	// validation_failed with what was staged kept, so the leader's retry fetches the rest.
	task::task<void> stage_image(bundle image, cs::NodeId source, cs::Token token) {
		const task_scope counted{this};
		bool ok = false;
		try {
			fetcher fetch = [l = loop_, id = id_, source](std::string name, fetch_done done) { l->fetch(id, source, std::move(name), std::move(done)); };
			auto pin = co_await fetch_pin(fetch, std::move(image));
			co_await on_chore_step(
				[this] {
					installing_.store(true);
					return step::done;
				},
				false, true);
			co_await task::schedule_on{chore_};
			bool complete = false;
			try {
				(void)co_await ::strata::group::stage(files_.io(), pin, fetch, install_window);
				complete = true;
				check_stage<layout>(files_.io(), pin);  // a refusal here: the source checks its pin
				// The answer lets consensus record the image as the journal's base: the stage is
				// settled on the index's device first (group-close.md, D197).
				settle(files_.io());
				ok = true;
			} catch (...) {
				try {
					throw;
				} catch (const ::strata::unsupported& e) {
					std::lock_guard lock(mu_);
					stage_refusal_ = e.what();  // a newer source's files: named, the leader's retry stays refused
				} catch (...) {}
				if (complete) {
					try {
						sweep(files_.io());  // bytes the pin vouches for but strata refuses: none kept
					} catch (...) {}
				}
			}
			installing_.store(false);
			kick();
		} catch (...) {}
		co_await task::schedule_on{loop_->scheduler()};
		if (ok) {
			loop_->driver().validated(id_, token);
		} else {
			loop_->driver().validation_failed(id_, token);
		}
	}
	// Activation on the chore, then the answer on the loop; a failure fences the replica.
	task::task<void> activate_image(whole b, cs::Token token) {
		const task_scope counted{this};
		std::optional<std::string> failed;
		try {
			co_await on_chore(
				[this, &b] {
					adopt(b.b, std::move(b.state));  // the image replaces the index: check_stage checked its head
					release_later();
				},
				false, true);
		} catch (...) {
			failed = error_text(std::current_exception());
		}
		co_await task::schedule_on{loop_->scheduler()};
		if (!failed) {
			// A staged file that failed its check left the replica damaged: consensus holds the
			// image as its base all the same, and the replica asks for a new one.
			loop_->driver().activated(id_, token);
			if (damaged_.load()) { begin_repair(); }
			co_return;
		}
		if (torn_down()) { co_return; }  // a close refused it: the row is closed, the group not damaged
		fence_local(*failed);
		loop_->driver().activation_failed(id_, token, *failed);
	}

	// --- fencing --------------------------------------------------------------------------

	static std::string error_text(std::exception_ptr e) {
		try {
			std::rethrow_exception(e);
		} catch (const std::exception& x) {
			return x.what();
		} catch (...) {}
		return "unknown";
	}
	// A failure apply cannot retry: the group fences here and in Core.
	void fence(std::string reason) {
		const auto at = applied_.load();
		fence_local(reason);
		task::spawn(loop_->scheduler(), report_failure(at, std::move(reason)));
	}
	task::task<void> report_failure(cs::Index at, std::string reason) {
		loop_->driver().application_failed(id_, at, std::move(reason));
		co_return;
	}
	void fence_local(std::string reason) {
		work_queue dropped;
		{
			std::lock_guard lock(mu_);
			if (fenced_.exchange(true)) { return; }
			fence_reason_ = reason;
			// The running item, if any, stays: drain() ends at its next look.
			dropped = queue_.take(running_);
		}
		fail_waiters(std::make_exception_ptr(cs::fenced(reason)));
		wake_publication();
		while (!dropped.empty()) { drop(dropped.pop_front(), false); }
	}
	// Every `quorum` waiter, linked now or later, resumes with the first such error.
	// A damage's error gives way to a later fence's or close's, and goes at the repair.
	void fail_waiters(std::exception_ptr error, bool by_damage = false) {
		std::lock_guard lock(mu_);
		if (!refused_ || (refused_by_damage_ && !by_damage)) {
			refused_ = std::move(error);
			refused_by_damage_ = by_damage;
		}
		for (auto& [i, p] : waiters_) {
			p->linked = false;
			p->error = refused_;
			p->home.post(p->handle);
		}
		waiters_.clear();
		for (auto& [i, r] : readers_) {
			r->linked = false;
			r->error = refused_;
			r->home.post(r->handle);
		}
		readers_.clear();
	}

	// --- repair (repair.hh; docs/mechanisms/group-install.md, Repair) ---------------------

	// On the chore: damaged bytes found. The marker first, so a crash reopens damaged; a marker
	// that cannot be written leaves the caller to fence. Then the local fence, and the request.
	bool become_damaged(std::string reason) {
		if (damaged_.load()) { return true; }
		try {
			mark_damaged(files_.io(), reason);
		} catch (...) {
			return false;
		}
		enter_damaged(std::move(reason));
		task::spawn(loop_->scheduler(), repair_on_loop(loop_, id_));
		return true;
	}
	// Reads, writes and checkpoints refused from here, every waiter answered: nothing the replica
	// holds is served until a reinstall's activation replaces it.
	void enter_damaged(std::string reason) {
		readable_at_.store(~cs::Index(0), std::memory_order_release);
		{
			std::lock_guard lock(mu_);
			damaged_.store(true);
			stalled_ = false;
			damage_reason_ = reason;
		}
		fail_waiters(std::make_exception_ptr(replica_damaged(reason)), true);
	}
	// An item a damaged replica does not run: a delivered range is acknowledged unapplied, so
	// consensus can ask for the image (it refuses while a range is outstanding) and re-delivers
	// past the image's boundary from this replica's log; a call answers replica_damaged.
	void refuse_damaged(work* w) {
		if (const auto through = w->delivered()) { notify_applied(through); }
		if (w->queued_owns) {
			delete w;
		} else {
			w->abort(std::make_exception_ptr(replica_damaged("strata::group: the replica is damaged and reinstalls")));
		}
	}
	// Holds the loop and the id, not the group, which a stopped process may destroy first.
	static task::task<void> repair_on_loop(loop* l, cs::GroupId id) {
		if (auto* g = dynamic_cast<group*>(l->find(id))) { g->begin_repair(); }
		co_return;
	}
	// On the loop: one reinstall call at a time, and the timer that repeats it while damaged.
	void begin_repair() {
		if (!damaged_.load() || fenced_.load() || closing_.load()) { return; }
		arm_handoff();
		if (repairing_) { return; }
		repairing_ = true;
		started_task();
		task::spawn(loop_->scheduler(), reinstall_once());
	}
	// consensus ships the leader's image through install's path (validate, activate); `Current`,
	// `NotLeader` and `Busy` wait for the timer; a leader hands off first.
	task::task<void> reinstall_once() {
		const task_scope counted{this};
		try {
			const auto done = co_await loop_->driver().reinstall(id_);
			epoch_.store(done.epoch);  // later checkpoints name it: consensus refuses an older epoch's
		} catch (const cs::rejected& r) {
			if (r.reason == cs::RejectReason::LeaderMustTransfer) { hand_leadership_away(); }
		} catch (...) {}
		if (task::current() != loop_->scheduler()) { co_await task::schedule_on{loop_->scheduler()}; }
		repairing_ = false;
	}
	// A damaged leader serves nothing: each try hands leadership to the next data voter in the
	// membership's ring after itself, one further per try. Damaged leaders handing to each other
	// so reach a sound one within one turn of the ring, and a target that is down is passed by.
	void hand_leadership_away() {
		const auto s = loop_->driver().state(id_);
		if (!s || s->role != cs::Role::Leader) { return; }
		std::vector<cs::NodeId> ring;
		for (const auto& m : s->membership.members) {
			if (m.role == cs::MemberRole::Voter) { ring.push_back(m.incarnation); }
		}
		std::sort(ring.begin(), ring.end());
		const auto self = std::find(ring.begin(), ring.end(), s->leader);
		if (self == ring.end() || ring.size() < 2) { return; }
		const auto hop = 1 + handoffs_++ % (ring.size() - 1);
		const auto target = ring[(std::size_t(self - ring.begin()) + hop) % ring.size()];
		task::spawn(loop_->scheduler(), transfer_on_loop(loop_, id_, target));
	}

	// --- a stalled leader's hand-off (D3) -------------------------------------------------

	struct handoff_timer : wheel::timer_entry {
		group* self = nullptr;
	};
	// One timer for both: a stall's hand-off and a damaged replica's next reinstall call.
	static void handoff_fired(wheel::timer_entry& e, bool expired) noexcept {
		if (!expired) { return; }
		auto* self = static_cast<handoff_timer&>(e).self;
		self->hand_off();
		self->begin_repair();
	}
	// Holds the loop and the id, not the group, which a stopped process may destroy first.
	static task::task<void> stall_on_loop(loop* l, cs::GroupId id) {
		if (auto* g = dynamic_cast<group*>(l->find(id))) { g->arm_handoff(); }
		co_return;
	}
	void arm_handoff() {
		if (!handoff_.armed()) { loop_->scheduler().arm(handoff_, loop_->scheduler().now() + handoff_after_); }
	}
	// One election timeout into a stall, a leader hands leadership to a follower applied past the
	// stalled entry. The timer re-arms each timeout while the stall lasts, whatever the role: a
	// replica elected while stalled hands off within one timeout of leading.
	void hand_off() noexcept {
		if (!stalled() || fenced_.load()) { return; }
		const auto s = loop_->driver().state(id_);
		if (s && s->role == cs::Role::Leader) {
			std::optional<cs::NodeId> target;
			try {
				target = loop_->applied_past(id_, applied() + 1);
			} catch (...) {}
			if (target) { task::spawn(loop_->scheduler(), transfer_on_loop(loop_, id_, *target)); }
		}
		arm_handoff();
	}
	// A refused or aborted transfer is tried again at the next timeout while the stall lasts.
	static task::task<void> transfer_on_loop(loop* l, cs::GroupId id, cs::NodeId target) {
		try {
			co_await l->driver().transfer_leadership(id, target);
		} catch (...) {}
	}

	// Holds the loop and the id, not the group, which a stopped process may destroy first.
	static task::task<void> notify_applied_on_loop(loop* l, cs::GroupId id, cs::Index through) {
		l->driver().applied(id, cs::Applied{through});
		co_return;
	}
	void notify_applied(cs::Index through) { task::spawn(loop_->scheduler(), notify_applied_on_loop(loop_, id_, through)); }

	loop* loop_;
	cs::GroupId id_;
	cs::FixedConfiguration configuration_;  // the open's: its identities and local member
	jn::Identity identity_;
	std::size_t log_bound_;            // the checkpoint's least reservation past its bundle
	std::uint64_t replacement_pool_;   // the admission's pool that reservation comes from
	std::uint64_t handoff_after_;      // one election timeout, ns: a stalled leader's hand-off
	handoff_timer handoff_;            // armed on the loop only while stalled
	bool attached_ = false;            // in the loop's table: the loop's, from open() until close() or its failure
	std::unique_ptr<config> opening_;  // what open() needs, freed once it returns
	std::optional<std::string> closed_record_;  // the loop's: taken at close
	file_set files_;
	App* app_;
	task::scheduler_ref chore_;
	transaction tx_;  // the running chore's: each entry's strata write, refilled; empty while idle (document-views.md)

	// The chore's alone; the index is borrowed (D169).
	index_type* ix_;
	state_type state_{};
	bundle recovered_;
	std::unique_ptr<const cs::Membership> membership_;  // in force at the applied index (D7); null while unknown
	files::position head_{};  // P_H at the last recovery
	cs::Term applied_term_ = 0;
	enum class phase : std::uint8_t { effects, strata } phase_ = phase::effects;
	unsigned throws_ = 0;

	// Shared, under mu_ or atomic.
	mutable std::mutex mu_;
	work_queue queue_;
	idle_awaiter* idle_ = nullptr;  // close's, waiting for the chore to go idle
	seal_awaiter* seal_waiter_ = nullptr;  // a checkpoint waiting for its seal's builds (one: the serializer)
	bool running_ = false, stalled_ = false, build_parked_ = false, closed_ = false;  // closed_: torn down, chore items refused
	std::uint64_t build_seen_ = 0;  // on the chore
	typename group_access<layout>::notifier built_;  // the index's build notifier, cleared at the end
	std::atomic<bool> hold_{false}, fenced_{false}, closing_{false};
	std::atomic<bool> close_now_{false};  // a close(now) asked: the row's close takes now
	bool row_closing_ = false;            // the loop's: the row's close in flight, in row_mode_
	cs::Close row_mode_ = cs::Close::now;
	task::async_mutex checkpoints_;
	std::string fence_reason_, stage_refusal_;
	std::exception_ptr refused_;  // fenced, closed or damaged: every waiter's answer
	bool refused_by_damage_ = false;  // refused_ is a damage's, which the repair clears
	std::string damage_reason_;
	std::multimap<cs::Index, pending*> waiters_;  // a multimap: an index can hold placements of two terms
	std::multimap<cs::Index, applied_waiter*> readers_;
	std::map<cs::Index, outcome> recent_;
	std::multiset<cs::Index> outstanding_;  // the `since` of each proposal not yet registered
	cs::Index covered_ = 0;  // the highest P_b adopt passed unapplied, under mu_: placements at or below answer compacted
	std::unique_ptr<sources> sources_;
	std::atomic<bool> installing_{false};                // a stage holds the chore
	std::atomic<bool> damaged_{false};                   // repair.hh: marked damaged, until reinstalled
	bool repairing_ = false;                             // the loop's: a reinstall call in flight
	std::uint8_t handoffs_ = 0;                          // the loop's: a damaged leader's hand-offs tried
	unsigned tasks_ = 0;                                  // install tasks in flight, under mu_
	bool pinning_ = false;                                // a pinning checkpoint started, under mu_
	std::uint64_t releases_ = 0;                          // flights released, under mu_
	std::coroutine_handle<> publication_;                 // a Busy publication waiting for a release, under mu_
	task::scheduler_ref publication_home_;
	mutable std::atomic<unsigned> serving_{0};            // serves reading the directory
	std::atomic<std::uint64_t> installs_{0};
	std::atomic<std::uint64_t> epoch_{0};  // consensus's application epoch: each repair advances it
	std::atomic<cs::Index> applied_{0}, readable_at_{0}, published_{0}, installed_at_{0};  // published_: the last bundle's P_b
	std::atomic<cs::Index> journal_settled_{0};  // the last bundle published before the journal's device settled
};

}  // namespace strata::group
