// strata::group's re-found (docs/design/refound.md, D188): a lone voter's group founded again
// at its last checkpoint as a new group with new identities, so that it joins another cluster
// and no copy of the old group can vote in the new one. The marker `rf` in the index directory
// is the commit point: before it the old group stays whole; after it recovery only goes forward.
// The marker's codec is refound_marker.hh; the target's open (group.hh) founds the new group.
#pragma once

#include "strata/group/group.hh"
#include "strata/group/refound_marker.hh"

#include <optional>
#include <stdexcept>
#include <string>

namespace strata::group {

// The target: the new group's id, its options (the new cluster's configuration, a lone voter of
// its `local`) and its journal identity.
struct refound_target {
	cs::GroupId id = 0;
	cs::GroupOptions options;
	jn::Identity identity{};
};

// A re-found refused before its marker: nothing written, the old group as it was (R), or closed
// with its records whole and reopened by the host (the close-at-bundle check).
struct refound_refused : std::runtime_error {
	using std::runtime_error::runtime_error;
};


namespace refound_detail {
// R (design, Lifecycle): why `old` may not re-found as `target`, or nothing. On old's loop.
template <class App>
std::optional<std::string> refusal(group<App>& old, const refound_target& target) {
	auto& l = old.owner();
	const auto& mine = old.configuration();
	const auto s = l.driver().state(old.id());
	if (!s) { return "the group is not open"; }
	// The old group: one voter, this replica; a fixed configuration's member is its local.
	const bool lone = s->membership.members.empty()
		? mine.voters.size() == 1 && mine.voters.front() == mine.local
		: s->membership.members.size() == 1 && s->membership.members.front().incarnation == mine.local && s->membership.members.front().role == cs::MemberRole::Voter;
	if (!lone) { return "the group is not a lone voter of this node"; }
	if (old.damaged()) { return "the replica is damaged"; }
	if (staged(old.files().io())) { return "the replica holds a stage"; }
	const auto& theirs = target.options.configuration;
	const auto& founding = target.options.founding;
	const bool target_lone = theirs.local != 0 && theirs.voters.size() == 1 && theirs.voters.front() == theirs.local &&
		(!founding || (founding->members.size() == 1 && founding->members.front().incarnation == theirs.local && founding->members.front().role == cs::MemberRole::Voter));
	if (!target_lone) { return "the target is not a lone voter of its local"; }
	if (theirs.configuration == mine.configuration) { return "the target's configuration identity is the old group's"; }
	if (target.identity == old.identity()) { return "the target's journal identity is the old group's"; }
	if (target.id != old.id() && (l.host().status(target.id) != jn::GroupStatus::none || l.find(target.id))) {
		return "the target's id " + std::to_string(target.id) + " is held by another group";
	}
	if (const auto m = read_marker(old.files().io()); m && m->target != target.id) { return "a marker names another target, group " + std::to_string(m->target); }
	return std::nullopt;
}

// Left: the old group deleted while the host holds it at the marker's incarnation, closed or
// released; else nothing, so a repeat, or a group a later re-found founded at the freed id,
// stays. On `l`'s loop.
inline task::task<void> leave_old(loop& l, const refound_marker& m) {
	const auto status = l.host().status(m.old_id);
	const auto entry = l.host().entry(m.old_id);
	if ((status == jn::GroupStatus::closed || status == jn::GroupStatus::stored) && entry && entry->incarnation == m.old_incarnation) { co_await l.driver().leave(m.old_id); }
}
}  // namespace refound_detail

// On the old group's loop, the group open and a lone voter. Closes it at the bundle, writes the
// marker, leaves the old group; answers the new group's base (P_b, T_b). Then open
// group(to_loop, {target.id, target.options, target.identity}) with no closed record over the same
// directory and index: its open founds it. refound_refused, or a close's own error, before the
// marker: nothing written. After it, refound_finish and the target's open complete it.
template <class App>
task::task<cs::LogBoundary> refound(group<App>& old, refound_target target) {
	auto& l = old.owner();
	if (task::current() != l.scheduler()) { co_await task::schedule_on{l.scheduler()}; }
	if (auto why = refound_detail::refusal(old, target)) { throw refound_refused("strata::group: re-found of group " + std::to_string(old.id()) + " refused: " + *why); }
	auto& directory = old.files().io();  // the host's: the close's teardown lets go of it
	co_await old.close();  // its checkpoints settle both devices around their commits (group-close.md)
	co_await task::schedule_on{l.scheduler()};
	// Closed into the host's table at the bundle (D2): a `none` write durable past the close's
	// checkpoint leaves the group released, with no closed record; its reopen replays the write.
	const auto& b = old.recovered();
	const auto entry = l.host().entry(old.id());
	if (l.host().status(old.id()) != jn::GroupStatus::closed || !entry || !old.closed_record() || old.strata().applied().index != b.position ||
		old.strata().applied_term() != b.term) {
		throw refound_refused("strata::group: re-found of group " + std::to_string(old.id()) + " refused: it did not close at its checkpoint (" +
			std::to_string(b.position) + ", term " + std::to_string(b.term) + "); reopen it, which replays what follows, and re-found again");
	}
	const auto& theirs = target.options.configuration;
	const refound_marker m{old.id(), entry->incarnation, target.id, theirs.cluster, theirs.configuration, theirs.local, target.identity, encode(b)};
	write_marker(directory, m);
	co_await refound_detail::leave_old(l, m);
	co_return cs::LogBoundary{b.position, b.term};
}

// At start, before any group opens over `directory`: the marker's target id, if any.
inline std::optional<cs::GroupId> refound_pending(jn::IO& directory) {
	if (const auto m = read_marker(directory)) { return m->target; }
	return std::nullopt;
}

// Driver::leave of the marker's old id on `from` when the host holds the marker's incarnation
// there (closed or released); else nothing. No marker: nothing. A killed re-found's marker may
// be in the index drive's cache: it is made durable first, as write_marker ends (D3).
inline task::task<void> refound_finish(jn::IO& directory, loop& from) {
	if (task::current() != from.scheduler()) { co_await task::schedule_on{from.scheduler()}; }
	const auto m = read_marker(directory);
	if (!m) { co_return; }
	directory.sync_directory();
	directory.flush_device();
	co_await refound_detail::leave_old(from, *m);
}

}  // namespace strata::group
