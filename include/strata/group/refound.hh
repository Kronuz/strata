// strata::group's re-found (docs/design/refound.md, D188): a lone voter's group founded again
// at its last checkpoint as a new group with new identities, so that it joins another cluster
// and no copy of the old group can vote in the new one. The marker `rf` in the index directory
// is the commit point: before it the old group stays whole; after it recovery only goes forward.
#pragma once

#include "strata/group/bundle.hh"
#include "strata/group/group.hh"
#include "strata/group/install.hh"

#include <crc32c/crc32c.hh>

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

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

// A marker that fails its checks, or names a version this build does not know.
struct corrupt_refound_marker : std::runtime_error {
	using std::runtime_error::runtime_error;
};

// The marker (design D2): the old group by id and host-table incarnation, the target's id and
// identities, and the bundle of the close's checkpoint, the new group's base.
struct refound_marker {
	cs::GroupId old_id = 0;
	std::uint64_t old_incarnation = 0;
	cs::GroupId target = 0;
	cs::Identity cluster{}, configuration{};
	cs::NodeId local = 0;
	jn::Identity identity{};
	std::string bundle;  // encode(bundle): the close checkpoint's
	bool operator==(const refound_marker&) const = default;
};

namespace refound_detail {
// Little-endian: magic and version, the ids, identities and local, the bundle's length and
// bytes, then a CRC32C of everything before it.
inline constexpr char magic[4] = {'S', 'T', 'R', 'F'};
inline constexpr std::uint32_t version = 1;
inline constexpr std::string_view marker = "rf", marker_tmp = "rf.tmp";

inline void put(std::string& out, std::uint64_t v, int bytes) {
	for (int i = 0; i < bytes; ++i) { out.push_back(char((v >> (8 * i)) & 0xff)); }
}
struct reader {
	std::string_view in;
	std::size_t at = 0;
	std::string_view take(std::size_t n) {
		if (n > in.size() - at) { throw corrupt_refound_marker("strata::group: re-found marker truncated"); }
		auto out = in.substr(at, n);
		at += n;
		return out;
	}
	std::uint64_t get(int bytes) {
		auto b = take(std::size_t(bytes));
		std::uint64_t v = 0;
		for (int i = 0; i < bytes; ++i) { v |= std::uint64_t(static_cast<unsigned char>(b[std::size_t(i)])) << (8 * i); }
		return v;
	}
	template <std::size_t N>
	std::array<char, N> identity() {
		std::array<char, N> out{};
		std::memcpy(out.data(), take(N).data(), N);
		return out;
	}
};
inline std::unique_ptr<jn::File> open_if(jn::IO& io, std::string_view name) {
	try {
		return io.open_existing(name);
	} catch (const std::system_error& e) {
		if (e.code() == std::errc::no_such_file_or_directory) { return nullptr; }
		throw;
	}
}
}  // namespace refound_detail

inline std::string encode(const refound_marker& m) {
	namespace d = refound_detail;
	if (m.bundle.size() > 0xffffffffu) { throw std::length_error("strata::group: re-found marker's bundle too large"); }
	std::string out(d::magic, sizeof d::magic);
	d::put(out, d::version, 4);
	d::put(out, m.old_id, 8);
	d::put(out, m.old_incarnation, 8);
	d::put(out, m.target, 8);
	out.append(m.cluster.data(), m.cluster.size());
	out.append(m.configuration.data(), m.configuration.size());
	d::put(out, m.local, 8);
	out.append(m.identity.data(), m.identity.size());
	d::put(out, m.bundle.size(), 4);
	out += m.bundle;
	d::put(out, kronuz::crc32c::crc32c(out), 4);
	return out;
}

// Decodes a marker; an unknown version is refused, naming it.
inline refound_marker decode_marker(std::string_view bytes) {
	namespace d = refound_detail;
	d::reader r{bytes};
	if (std::memcmp(r.take(sizeof d::magic).data(), d::magic, sizeof d::magic) != 0) { throw corrupt_refound_marker("strata::group: re-found marker magic"); }
	if (const auto v = r.get(4); v != d::version) { throw corrupt_refound_marker("strata::group: re-found marker version " + std::to_string(v) + " is unknown"); }
	refound_marker m;
	m.old_id = r.get(8);
	m.old_incarnation = r.get(8);
	m.target = r.get(8);
	m.cluster = r.identity<16>();
	m.configuration = r.identity<16>();
	m.local = r.get(8);
	m.identity = r.identity<16>();
	m.bundle = std::string(r.take(std::size_t(r.get(4))));
	const auto body = r.at;
	if (r.get(4) != kronuz::crc32c::crc32c(bytes.substr(0, body))) { throw corrupt_refound_marker("strata::group: re-found marker CRC32C"); }
	if (r.at != bytes.size()) { throw corrupt_refound_marker("strata::group: re-found marker has bytes past its CRC32C"); }
	return m;
}

// The marker in `dir`, if any; one that fails its checks throws.
inline std::optional<refound_marker> read_marker(jn::IO& dir) {
	auto f = refound_detail::open_if(dir, refound_detail::marker);
	if (!f) { return std::nullopt; }
	return decode_marker(index_detail::read_all(*f));
}

// Writes the marker as repair's is: `rf.tmp` written and synced, renamed, the directory synced.
inline void write_marker(jn::IO& dir, const refound_marker& m) {
	namespace d = refound_detail;
	const auto bytes = encode(m);
	{
		auto f = d::open_if(dir, d::marker_tmp);
		if (f) {
			f->truncate(0);
		} else {
			f = dir.create_exclusive(d::marker_tmp);
		}
		for (std::size_t done = 0; done < bytes.size();) { done += f->write_at(done, std::string_view(bytes).substr(done)); }
		f->sync();
	}
	dir.replace(d::marker_tmp, d::marker);
	dir.sync_directory();
}

// The marker goes, durably; none: nothing.
inline void remove_marker(jn::IO& dir) {
	if (!refound_detail::open_if(dir, refound_detail::marker)) { return; }
	dir.remove(refound_detail::marker);
	dir.sync_directory();
}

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
}  // namespace refound_detail

// On the old group's loop, the group open and a lone voter. Closes it at the bundle, writes the
// marker; answers the new group's base (P_b, T_b). refound_refused, or a close's own error,
// before the marker: nothing written.
template <class App>
task::task<cs::LogBoundary> refound(group<App>& old, refound_target target) {
	auto& l = old.owner();
	if (task::current() != l.scheduler()) { co_await task::schedule_on{l.scheduler()}; }
	if (auto why = refound_detail::refusal(old, target)) { throw refound_refused("strata::group: re-found of group " + std::to_string(old.id()) + " refused: " + *why); }
	auto& directory = old.files().io();  // the host's: the close's teardown lets go of it
	co_await old.close();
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
	write_marker(directory, refound_marker{old.id(), entry->incarnation, target.id, theirs.cluster, theirs.configuration, theirs.local, target.identity, encode(b)});
	co_return cs::LogBoundary{b.position, b.term};
}

}  // namespace strata::group
