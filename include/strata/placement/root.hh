// The root authority's application on strata::group (cluster-release D5, D7; contract
// strata:placement-records; docs/mechanisms/placement-root.md). Its state is the strata index of
// records.hh's records; a command is a list of conditional record writes applied as one strata
// transaction. The leader prepares every command from the records it reads (D106's prepare,
// submit.hh): node ids, group ids and placement are chosen there, and apply only checks and writes.
#pragma once

#include "strata/core/command.hh"
#include "strata/core/index.hh"
#include "strata/group/group.hh"
#include "strata/group/submit.hh"
#include "strata/placement/placement.hh"
#include "strata/placement/records.hh"

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace strata::placement {

using index_type = basic_index<document_layout>;

// --- the application ---------------------------------------------------------------------

struct root {
	using layout = document_layout;
	struct state {
		bool operator==(const state&) const = default;
	};

	template <class Files>
	void effects(const state&, const group::entry&, Files&) {}

	// A command that fails decode_command is a transaction strata refuses as invalid (an
	// operation without a key): it writes nothing and its proposer hears `invalid`. One this
	// build cannot read (unsupported_record) is thrown on: the group fences at its entry, which
	// stays unapplied for a build that reads it (compatibility.md F8), never a no-op. The
	// operations' views borrow the decoded command, kept until the next entry's.
	bool transaction(const state&, const group::entry& e, index_type::transaction& t) const {
		if (e.kind != kronuz::consensus::EntryKind::Command) { return false; }
		try {
			decoded_ = decode_command(e.command);
		} catch (const corrupt_record&) {
			index_type::operation o;
			o.type = index_type::operation::delete_key;
			t.ops.push_back(std::move(o));
			return true;
		}
		for (const auto& w : decoded_.writes) {
			index_type::operation o;
			o.type = w.kind == write::put ? index_type::operation::replace_key : index_type::operation::delete_key;
			o.key = w.key;
			o.expected_version = w.expected;
			if (w.kind == write::put) {
				o.doc.key = w.key;
				o.doc.stored = w.value;
			}
			t.ops.push_back(std::move(o));
		}
		return true;
	}

	void advance(state&, const group::entry&) const {}
	std::string encode(const state&) const { return std::string(1, char(record_window.write)); }
	state decode(std::string_view bytes) const {
		if (bytes.size() != 1) { throw group::corrupt_bundle("strata::placement: root state"); }
		if (!record_window.reads(std::uint8_t(bytes[0]))) { record_window.refuse<unsupported_record>("root state format " + std::to_string(std::uint8_t(bytes[0]))); }
		return {};
	}

private:
	mutable command decoded_;  // the group's chore's: the entry its transaction views
};
static_assert(group::application<root>);

// --- reads -------------------------------------------------------------------------------

// What an attributes replace is conditioned on: the namespace's incarnation, its first shard's
// group id (never reused, M1, so a path deleted and created again differs), and its strata
// version, which restarts at 1 on a create. Caches of a record key by it, never by version alone.
struct namespace_stamp {
	group_id group = 0;
	std::uint64_t version = 0;
	bool operator==(const namespace_stamp&) const = default;
};

// A record and its strata version.
template <class R>
struct versioned {
	std::uint64_t version = 0;
	R record;

	namespace_stamp stamp() const
		requires std::same_as<R, namespace_record>
	{
		return {record.shards.front().group, version};  // a decoded record has a shard
	}
};

// The index plus this leader's commands placed and not applied (submit.hh's `pending`), each
// assumed to apply: the view a command is prepared from. A pending command that loses its race
// makes the next one conflict, and that one is prepared again.
class view {
public:
	struct value {
		std::uint64_t version = 0;
		std::string bytes;
	};

	explicit view(const index_type& ix, const std::vector<std::string>& pending = {}) : ix_(&ix) {
		for (const auto& p : pending) {
			command c;
			try {
				c = decode_command(p);
			} catch (const corrupt_record&) {
				continue;  // refused at apply: it writes nothing
			}  // unsupported_record goes on: nothing is predicted past a command this build cannot read
			for (auto& w : c.writes) {
				const auto before = get(w.key);
				if (w.kind == write::put) {
					overlay_[w.key] = value{before ? before->version + 1 : 1, std::move(w.value)};
				} else {
					overlay_[w.key] = std::nullopt;
				}
			}
		}
	}

	std::optional<value> get(std::string_view key) const {
		if (auto it = overlay_.find(key); it != overlay_.end()) { return it->second; }
		auto found = ix_->find_key(key);
		if (!found) { return std::nullopt; }
		return value{found->second, *ix_->get(key)};
	}

	// The live records in [from, to) in key order, the first `n` of them: f(key, version, bytes).
	// The index is read for `n` plus the overlay's keys in the range: each of those hides at most
	// one of its records, so the first `n` live ones are among them.
	template <class F>
	void scan(std::string_view from, std::string_view to, std::size_t n, F&& f) const {
		auto o = overlay_.lower_bound(from);
		const auto o_end = overlay_.lower_bound(to);
		const auto hidden = std::size_t(std::distance(o, o_end));
		std::vector<std::pair<std::string, value>> base;
		ix_->scan(from, to, n > SIZE_MAX - hidden ? SIZE_MAX : n + hidden,
			[&](std::string_view k, std::string_view v, std::uint64_t version) { base.push_back({std::string(k), value{version, std::string(v)}}); });
		std::size_t b = 0;
		while (n && (b < base.size() || o != o_end)) {
			if (o == o_end || (b < base.size() && base[b].first < o->first)) {
				f(std::string_view(base[b].first), base[b].second.version, std::string_view(base[b].second.bytes));
				++b;
				--n;
				continue;
			}
			if (b < base.size() && base[b].first == o->first) { ++b; }
			if (o->second) {
				f(std::string_view(o->first), o->second->version, std::string_view(o->second->bytes));
				--n;
			}
			++o;
		}
	}
	template <class F>
	void scan(std::string_view from, std::string_view to, F&& f) const {
		scan(from, to, SIZE_MAX, std::forward<F>(f));
	}

	std::optional<versioned<directory_record>> directory() const { return read(directory_key(), decode_directory); }
	std::optional<versioned<groups_record>> groups() const { return read(groups_key(), decode_groups); }
	std::optional<versioned<node_record>> node(node_id id) const { return read(node_key(id), decode_node); }
	std::optional<versioned<load_record>> load(node_id id) const { return read(load_key(id), decode_load); }
	std::optional<versioned<namespace_record>> namespace_at(std::string_view path) const { return read(namespace_key(path), decode_namespace); }
	std::optional<versioned<leave_record>> leave(node_id node, group_id group) const { return read(leave_key(node, group), decode_leave); }
	std::optional<versioned<alias_record>> alias(std::string_view a) const { return read(alias_key(a), decode_alias); }
	bool has_leaves(node_id node) const {
		bool any = false;
		scan(leaves_begin(node), leaves_end(node), 1, [&](std::string_view, std::uint64_t, std::string_view) { any = true; });
		return any;
	}

	// The active nodes and their loads; every node has a load record (add_node writes both).
	std::vector<candidate> active() const {
		std::vector<candidate> out;
		scan(nodes_begin(), nodes_end(), [&](std::string_view k, std::uint64_t, std::string_view v) {
			if (decode_node(v).state != node_state::active) { return; }
			const auto id = *node_of(k);
			const auto l = load(id);
			if (!l) { throw corrupt_record("strata::placement: a node without a load record"); }
			out.push_back({id, l->record.groups, l->record.leaders});
		});
		return out;
	}

private:
	template <class D>
	std::optional<versioned<std::invoke_result_t<D, std::string_view>>> read(const std::string& key, D decode) const {
		auto v = get(key);
		if (!v) { return std::nullopt; }
		return versioned<std::invoke_result_t<D, std::string_view>>{v->version, decode(v->bytes)};
	}

	const index_type* ix_;
	std::map<std::string, std::optional<value>, std::less<>> overlay_;
};

// --- operations: commands prepared at the leader ------------------------------------------

// The root group's command bound (its consensus `command_bytes`): the leave commands prepare
// nothing above it, and a namespace path must leave room for a leave row in it.
struct command_bound {
	std::size_t bytes = 0;
};

// Each shard group's membership in force at its drop (docs/design/leave-rows.md D7).
using drop_memberships = std::map<group_id, kronuz::consensus::Membership>;

namespace detail {

inline group::prepared refuse(verdict::outcome why, std::uint64_t current = 0) {
	verdict v;
	v.result = why;
	v.current_version = current;
	return {{}, false, v};
}
// A command for consensus: refused `invalid` at prepare past its ceiling (core command.hh,
// consensus's command limit and strata's stored-record cap), so nothing past it is placed.
inline group::prepared proposal(const command& c, bool leader_chose) {
	auto bytes = encode(c);
	if (bytes.size() > ::strata::command::max_bytes) { return refuse(verdict::invalid); }
	return {std::move(bytes), leader_chose, std::nullopt};
}
inline group::prepared chosen(const command& c) { return proposal(c, true); }
inline write put(std::string key, std::uint64_t expected, std::string value) { return {write::put, std::move(key), expected, std::move(value)}; }
inline write erase(std::string key, std::uint64_t expected) { return {write::erase, std::move(key), expected, {}}; }
// A prepare that finds the work done: accepted, nothing placed.
inline group::prepared done() { return refuse(verdict::accepted); }

// A command that knows its encoded size as writes join it.
struct sized_command {
	command c;
	std::size_t bytes = 0;  // the writes' encoded bytes
	std::size_t size_with(const write& w) const { return 1 + codec::leb_bytes(c.writes.size() + 1) + bytes + encoded_size(w); }
	void add(write w) {
		bytes += encoded_size(w);
		c.writes.push_back(std::move(w));
	}
};

// The directory rewritten: its version, the directory version, moves.
inline write touch_directory(const view& v, std::optional<std::uint64_t> next_node = std::nullopt) {
	auto d = v.directory();
	directory_record r = d ? d->record : directory_record{};
	if (next_node) { r.next_node = *next_node; }
	return put(directory_key(), d ? d->version : 0, encode(r));
}

// Load writes for the members of `before` and `after` whose counts differ.
inline void load_changes(const view& v, const std::vector<shard>& before, const std::vector<shard>& after, command& c) {
	std::map<node_id, std::pair<std::int64_t, std::int64_t>> delta;  // groups, leaders
	const auto count = [&](const std::vector<shard>& shards, std::int64_t sign) {
		for (const auto& s : shards) {
			for (std::size_t i = 0; i < s.members.size(); ++i) {
				auto& d = delta[s.members[i].node];
				d.first += sign;
				if (i == 0) { d.second += sign; }
			}
		}
	};
	count(before, -1);
	count(after, +1);
	for (const auto& [id, d] : delta) {
		if (d.first == 0 && d.second == 0) { continue; }
		auto l = v.load(id);
		if (!l) { throw corrupt_record("strata::placement: a member without a load record"); }
		auto r = l->record;
		r.groups = std::uint64_t(std::int64_t(r.groups) + d.first);
		r.leaders = std::uint64_t(std::int64_t(r.leaders) + d.second);
		c.writes.push_back(put(load_key(id), l->version, encode(r)));
	}
}

}  // namespace detail

// A new node: the directory's next id, its record and a zero load. `assigned` hears the id.
inline group::prepared add_node(const view& v, node_record n, node_id* assigned = nullptr) {
	const auto d = v.directory();
	const node_id id = d ? d->record.next_node : 1;
	n.directory_version = (d ? d->version : 0) + 1;
	command c;
	c.writes.push_back(detail::touch_directory(v, id + 1));
	c.writes.push_back(detail::put(node_key(id), 0, encode(n)));
	c.writes.push_back(detail::put(load_key(id), 0, encode(load_record{})));
	auto out = detail::chosen(c);
	if (assigned && !out.refused) { *assigned = id; }
	return out;
}

// A node's record replaced (its addresses, pin, state): refused when the node is absent.
inline group::prepared update_node(const view& v, node_id id, node_record n) {
	const auto cur = v.node(id);
	if (!cur) { return detail::refuse(verdict::version_conflict, 0); }
	const auto d = v.directory();
	n.directory_version = (d ? d->version : 0) + 1;
	command c;
	c.writes.push_back(detail::touch_directory(v));
	c.writes.push_back(detail::put(node_key(id), cur->version, encode(n)));
	return detail::chosen(c);
}

// A node removed: refused while it is absent, a member of any shard or named by a leave row.
inline group::prepared remove_node(const view& v, node_id id) {
	const auto cur = v.node(id);
	const auto l = v.load(id);
	if (!cur || !l) { return detail::refuse(verdict::version_conflict, 0); }
	if (l->record.groups != 0) { return detail::refuse(verdict::version_conflict, cur->version); }
	if (v.has_leaves(id)) { return detail::refuse(verdict::version_conflict, cur->version); }
	command c;
	c.writes.push_back(detail::touch_directory(v));
	c.writes.push_back(detail::erase(node_key(id), cur->version));
	c.writes.push_back(detail::erase(load_key(id), l->version));
	return detail::chosen(c);
}

// A namespace for `path`, its shards placed on the active nodes: refused (`version_conflict`)
// when the path exists, `invalid` for a bad path, one longer than a leave row of `bound` holds
// (so what is created can be deleted), no shards, rf 0 or no active node. `placed` hears the record.
// `attributes` are the application's from the start, in the same commit: no reader sees the record
// without them.
inline group::prepared create_namespace(const view& v, std::string_view path, std::size_t shards, std::uint32_t rf, command_bound bound, std::uint64_t settings_version = 0, namespace_record* placed = nullptr, std::string attributes = {}) {
	if (!valid_path(path) || path.size() > max_leave_path(bound.bytes) || shards == 0 || rf == 0) { return detail::refuse(verdict::invalid); }
	if (const auto cur = v.namespace_at(path)) { return detail::refuse(verdict::version_conflict, cur->version); }
	auto nodes = v.active();
	if (nodes.empty()) { return detail::refuse(verdict::invalid); }
	const auto g = v.groups();
	group_id next = g ? g->record.next_group : 1;
	namespace_record ns;
	ns.rf = rf;
	ns.settings_version = settings_version;
	ns.attributes = std::move(attributes);
	for (auto& members : place(nodes, shards, rf)) { ns.shards.push_back(shard{next++, 1, std::move(members)}); }
	command c;
	c.writes.push_back(detail::put(namespace_key(path), 0, encode(ns)));
	c.writes.push_back(detail::put(groups_key(), g ? g->version : 0, encode(groups_record{next})));
	detail::load_changes(v, {}, ns.shards, c);
	auto out = detail::chosen(c);
	if (placed && !out.refused) { *placed = std::move(ns); }
	return out;
}

// A namespace's record replaced (repair: members, roles, incarnations), the loads following:
// refused when the path is absent or the new record names an unknown node. Its attributes stay
// the current record's: replace_attributes alone changes them.
inline group::prepared replace_namespace(const view& v, std::string_view path, namespace_record next) {
	if (!valid_path(path)) { return detail::refuse(verdict::invalid); }
	const auto cur = v.namespace_at(path);
	if (!cur) { return detail::refuse(verdict::version_conflict, 0); }
	for (const auto& s : next.shards) {
		for (const auto& m : s.members) {
			if (!v.load(m.node)) { return detail::refuse(verdict::invalid); }
		}
	}
	next.attributes = cur->record.attributes;
	std::string bytes = encode(next);
	if (!valid_record(namespace_key(path), bytes)) { return detail::refuse(verdict::invalid); }
	command c;
	c.writes.push_back(detail::put(namespace_key(path), cur->version, std::move(bytes)));
	detail::load_changes(v, cur->record.shards, next.shards, c);
	return detail::chosen(c);
}

// A namespace's attributes replaced, the application's compare-and-set: it applies only when the
// record's stamp is `read`, the one the caller read; otherwise it is refused (`version_conflict`,
// naming the current version), and `current` hears the current stamp ({0, 0} when the path is
// absent). Shards, rf and settings version stay as they are.
inline group::prepared replace_attributes(const view& v, std::string_view path, namespace_stamp read, std::string attributes, namespace_stamp* current = nullptr) {
	if (!valid_path(path)) { return detail::refuse(verdict::invalid); }
	const auto cur = v.namespace_at(path);
	const namespace_stamp now = cur ? cur->stamp() : namespace_stamp{};
	if (!cur || now.version != read.version || now.group != read.group) {
		if (current) { *current = now; }
		return detail::refuse(verdict::version_conflict, now.version);
	}
	auto next = cur->record;
	next.attributes = std::move(attributes);
	command c;
	c.writes.push_back(detail::put(namespace_key(path), cur->version, encode(next)));
	return detail::proposal(c, false);  // the caller's condition: a conflict at apply is its answer
}

// A namespace deleted after its shards' drops (docs/design/leave-rows.md D2, D3): its record
// erased, its members' loads decremented, and a `dropped` leave row for every member of each
// group's membership at its drop (`at_drop`, one per shard group of the record), learners and
// witnesses included, one per node (at its highest incarnation), none for a node absent or
// retired. Refused when the path is absent (`version_conflict`, 0: a retry after the last
// command), `invalid` when `at_drop` names other groups or a member 0, or one row exceeds `bound`.
//
// Within `bound` it is one command. Past it, leading commands write rows only, in key order, each
// within `bound`: `next` hears the last key one wrote (empty for the last command), and the caller
// passes it as `after` once that command is accepted; rows at or before `after` are not written
// again. A row already holding its value is skipped.
inline group::prepared delete_namespace(const view& v, std::string_view path, const drop_memberships& at_drop, command_bound bound, std::string_view after = {}, std::string* next = nullptr) {
	if (next) { next->clear(); }
	if (!valid_path(path)) { return detail::refuse(verdict::invalid); }
	const auto cur = v.namespace_at(path);
	if (!cur) { return detail::refuse(verdict::version_conflict, 0); }
	if (at_drop.size() != cur->record.shards.size()) { return detail::refuse(verdict::invalid); }
	for (const auto& s : cur->record.shards) {
		if (!at_drop.count(s.group)) { return detail::refuse(verdict::invalid); }
	}
	std::map<std::string, std::uint64_t> rows;  // key: incarnation
	for (const auto& [g, m] : at_drop) {
		for (const auto& x : m.members) {
			if (x.node == 0 || x.incarnation == 0) { return detail::refuse(verdict::invalid); }
			const auto n = v.node(x.node);
			if (!n || n->record.state == node_state::retired) { continue; }
			auto& inc = rows[leave_key(x.node, g)];
			inc = std::max(inc, std::uint64_t(x.incarnation));
		}
	}
	std::vector<write> puts;
	for (const auto& [key, inc] : rows) {
		if (!after.empty() && key <= after) { continue; }
		auto value = encode(leave_record{leave_kind::dropped, inc, std::string(path)});
		const auto row = v.get(key);
		if (row && row->bytes == value) { continue; }
		puts.push_back(detail::put(key, row ? row->version : 0, std::move(value)));
	}
	command last;
	last.writes.push_back(detail::erase(namespace_key(path), cur->version));
	detail::load_changes(v, cur->record.shards, {}, last);
	detail::sized_command c;
	for (auto& w : last.writes) { c.add(std::move(w)); }
	std::size_t fit = 0;
	for (; fit < puts.size() && c.size_with(puts[fit]) <= bound.bytes; ++fit) { c.add(puts[fit]); }
	if (fit == puts.size()) { return detail::chosen(c.c); }
	detail::sized_command lead;
	for (auto& w : puts) {
		if (lead.size_with(w) > bound.bytes) { break; }
		lead.add(std::move(w));
	}
	if (lead.c.writes.empty()) { return detail::refuse(verdict::invalid); }
	if (next) { *next = lead.c.writes.back().key; }
	return detail::chosen(lead.c);
}

// A member's acknowledgement that it left `group` (D4): erases the row while it names
// `incarnation`. Done, nothing placed, when no row is there; `version_conflict` with the row's
// version when it names another incarnation (the node reads its rows again).
inline group::prepared ack_leave(const view& v, node_id node, group_id group, std::uint64_t incarnation) {
	if (node == 0 || group == 0 || incarnation == 0) { return detail::refuse(verdict::invalid); }
	const auto row = v.leave(node, group);
	if (!row) { return detail::done(); }
	if (row->record.incarnation != incarnation) { return detail::refuse(verdict::version_conflict, row->version); }
	command c;
	c.writes.push_back(detail::erase(leave_key(node, group), row->version));
	return detail::chosen(c);
}

// A retired node's rows erased (D5), the first ones in group order, as many as `bound` holds;
// `more` hears whether rows remain. Done when none is there; `invalid` while the node's record is
// present and not retired.
inline group::prepared retire_leaves(const view& v, node_id node, command_bound bound, bool* more = nullptr) {
	if (more) { *more = false; }
	if (node == 0) { return detail::refuse(verdict::invalid); }
	if (const auto n = v.node(node); n && n->record.state != node_state::retired) { return detail::refuse(verdict::invalid); }
	detail::sized_command c;
	bool full = false, any = false;
	const std::size_t least = encoded_size(detail::erase(leave_key(node, 1), 1));  // an erase's fewest bytes
	v.scan(leaves_begin(node), leaves_end(node), bound.bytes / least + 1, [&](std::string_view key, std::uint64_t version, std::string_view) {
		any = true;
		auto w = detail::erase(std::string(key), version);
		if (full || c.size_with(w) > bound.bytes) {
			full = true;
			return;
		}
		c.add(std::move(w));
	});
	if (!any) { return detail::done(); }
	if (c.c.writes.empty()) { return detail::refuse(verdict::invalid); }
	if (more) { *more = full; }
	return detail::chosen(c.c);
}

// A `removed` row (D8) once `node`'s member `incarnation` left `group` of the index at `path`:
// done when a `dropped` row or one at an incarnation at least as high is there; refused
// (`version_conflict`) unless the record names the group and the node's record is present and
// not retired.
inline group::prepared note_removal(const view& v, std::string_view path, group_id group, node_id node, std::uint64_t incarnation) {
	if (!valid_path(path) || group == 0 || node == 0 || incarnation == 0) { return detail::refuse(verdict::invalid); }
	const auto ns = v.namespace_at(path);
	if (!ns) { return detail::refuse(verdict::version_conflict, 0); }
	if (std::none_of(ns->record.shards.begin(), ns->record.shards.end(), [&](const shard& s) { return s.group == group; })) { return detail::refuse(verdict::version_conflict, ns->version); }
	const auto n = v.node(node);
	if (!n || n->record.state == node_state::retired) { return detail::refuse(verdict::version_conflict, n ? n->version : 0); }
	const auto row = v.leave(node, group);
	if (row && (row->record.kind == leave_kind::dropped || row->record.incarnation >= incarnation)) { return detail::done(); }
	command c;
	c.writes.push_back(detail::put(leave_key(node, group), row ? row->version : 0, encode(leave_record{leave_kind::removed, incarnation, std::string(path)})));
	return detail::chosen(c);
}

// --- the range read of a node's rows (D6) ---------------------------------------------------

struct leave_row {
	group_id group = 0;
	std::uint64_t version = 0;
	leave_record record;
	bool operator==(const leave_row&) const = default;
};
struct leaves_page {
	std::vector<leave_row> rows;
	group_id next = 0;     // the last group returned: the next page's `after`
	bool complete = true;  // no row past `next`
};

// A page of `node`'s rows with groups past `after` (0: from the first), in group order: at most
// `max_rows`, ending at the row whose key and value bytes reach `max_bytes`, and at least one
// when one is there. Read it inside a read_applied: each page is linearizable at its own index.
inline leaves_page leaves(const index_type& ix, node_id node, group_id after, std::size_t max_rows, std::size_t max_bytes) {
	if (node == 0 || max_rows == 0) { throw std::invalid_argument("strata::placement: a leave page needs a node and a row"); }
	leaves_page page;
	page.next = after;
	if (after == ~group_id(0)) { return page; }
	std::size_t bytes = 0;
	bool full = false;
	ix.scan(after ? leaves_after(node, after) : leaves_begin(node), leaves_end(node), max_rows + 1, [&](std::string_view k, std::string_view v, std::uint64_t version) {
		if (full) {
			page.complete = false;
			return;
		}
		const auto id = leave_of(k);
		if (!id) { throw corrupt_record("strata::placement: a leave key that names no row"); }
		page.rows.push_back({id->second, version, decode_leave(v)});
		page.next = id->second;
		bytes += k.size() + v.size();
		full = page.rows.size() == max_rows || bytes >= max_bytes;
	});
	return page;
}

}  // namespace strata::placement
