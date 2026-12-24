// Leave rows (quest strata-leave-rows A2, A3; docs/design/leave-rows.md, docs/mechanisms/leave-rows.md):
// the root's rows read as values after a delete with given drop memberships (one per member,
// learners and witnesses included), acks (matching, duplicate, absent, another incarnation), a
// retire and a delete larger than one command's bound, `removed` rows, the path limit at create,
// the range read paged exactly with rows added and acked between pages, and the same lifecycle
// through the root group's writer with a restart (clean, then power cut) after every step.
#include "root_world.hh"

#include <cstdio>
#include <string>

namespace {

using namespace root_test;
using strata::verdict;
using row_map = std::map<std::pair<sp::node_id, sp::group_id>, sp::leave_record>;

sp::node_record named(std::string name, sp::node_state state = sp::node_state::active) {
	sp::node_record n;
	n.name = std::move(name);
	n.addresses = {n.name + ":9880"};
	n.pin = std::string(32, 'k');
	n.state = state;
	return n;
}
cs::Membership members(std::initializer_list<cs::Member> m) {
	cs::Membership out;
	out.members = m;
	return out;
}
constexpr auto V = cs::MemberRole::Voter, L = cs::MemberRole::Learner, W = cs::MemberRole::Witness;
sp::leave_record dropped(std::uint64_t inc, std::string path) { return {sp::leave_kind::dropped, inc, std::move(path)}; }
sp::leave_record removed(std::uint64_t inc, std::string path) { return {sp::leave_kind::removed, inc, std::move(path)}; }

template <class Scan>
row_map rows_by(Scan&& scan) {
	row_map out;
	scan([&](std::string_view k, std::string_view v) { out[*sp::leave_of(k)] = sp::decode_leave(v); });
	return out;
}
row_map rows_of(const sp::view& v) {
	return rows_by([&](auto f) { v.scan(std::string(1, 'V'), std::string(1, 'W'), [&](std::string_view k, std::uint64_t, std::string_view x) { f(k, x); }); });
}
std::string show(const row_map& m) {
	std::string out;
	for (const auto& [id, r] : m) {
		out += " (" + std::to_string(id.first) + "," + std::to_string(id.second) + ":" + (r.kind == sp::leave_kind::dropped ? "d" : "r") + std::to_string(r.incarnation) + " " + r.path + ")";
	}
	return out.empty() ? " none" : out;
}
bool rows_are(const row_map& got, const row_map& want, const std::string& what) { return check(got == want, what + ": rows" + show(got) + ", want" + show(want)); }

// The root's application on one index, every command applied at the next position as the
// group would: a prepare's refusal places nothing.
struct direct {
	struct outcome {
		bool placed = false;
		verdict::outcome result = verdict::accepted;
		std::uint64_t current = 0;
		std::size_t bytes = 0;  // the command's
		bool accepted() const { return placed && result == verdict::accepted; }
		bool done() const { return !placed && result == verdict::accepted; }
		bool refused(verdict::outcome why) const { return !placed && result == why; }
	};
	fl::filesystem fs;
	fl::io io{fs};
	sp::index_type ix = make(io);
	sp::root app;
	std::uint64_t at = 0;
	static sp::index_type make(fl::io& io) {
		strata::basic_index_options<strata::document_layout> o;
		o.keyed = true;
		return sp::index_type::create(io, o, {'l', 'v', 'r'});
	}
	outcome run(const sg::prepared& p) {
		if (p.refused) { return {false, p.refused->result, p.refused->current_version, 0}; }
		++at;
		const sg::entry e{at, 1, cs::EntryKind::Command, p.command};
		sp::index_type::transaction t;
		(void)app.transaction({}, e, t);
		const auto v = ix.apply(t, strata::files::position{at, 1});
		return {true, v.result, v.current_version, p.command.size()};
	}
	template <class F>
	outcome op(F f) {
		return run(f(sp::view(ix)));
	}
	row_map rows() const { return rows_of(sp::view(ix)); }
	// Raw rows written or erased as one command, for the range read's interleavings.
	void put_row(sp::node_id n, sp::group_id g, const sp::leave_record& r) {
		const auto cur = sp::view(ix).get(sp::leave_key(n, g));
		sp::command c{{{sp::write::put, sp::leave_key(n, g), cur ? cur->version : 0, sp::encode(r)}}};
		check(run({sp::encode(c), false, std::nullopt}).accepted(), "a raw row is written");
	}
	sp::node_id add(std::string name) {
		sp::node_id id = 0;
		check(op([&](const sp::view& v) { return sp::add_node(v, named(name), &id); }).accepted(), "node " + name + " is added");
		return id;
	}
	void set_state(sp::node_id id, sp::node_state s) {
		check(op([&](const sp::view& v) { return sp::update_node(v, id, named("n" + std::to_string(id), s)); }).accepted(), "node " + std::to_string(id) + "'s state changes");
	}
	std::vector<sp::group_id> create(const std::string& path, std::size_t shards, std::uint32_t rf, sp::command_bound b = {1 << 20}) {
		sp::namespace_record ns;
		check(op([&](const sp::view& v) { return sp::create_namespace(v, path, shards, rf, b, 0, &ns); }).accepted(), path + " is created");
		std::vector<sp::group_id> out;
		for (const auto& s : ns.shards) { out.push_back(s.group); }
		return out;
	}
	// A delete run to its end, each command within `b`; the commands it took, or 0 on a refusal.
	std::size_t remove(const std::string& path, const sp::drop_memberships& at_drop, sp::command_bound b, const std::function<void(std::size_t)>& between = {}) {
		std::string after, next;
		for (std::size_t n = 1; n < 1000; ++n) {
			const auto o = op([&](const sp::view& v) { return sp::delete_namespace(v, path, at_drop, b, after, &next); });
			if (!check(o.accepted(), path + "'s delete command " + std::to_string(n) + " is accepted")) { return 0; }
			check(o.bytes <= b.bytes, path + "'s delete command " + std::to_string(n) + " is within the bound: " + std::to_string(o.bytes) + " bytes");
			if (next.empty()) { return n; }
			after = next;
			if (between) { between(n); }
		}
		return 0;
	}
};

// A delete with given memberships writes one row per member: learners and witnesses included,
// one per node at its highest incarnation, none for a node absent or retired.
void delete_rows() {
	context = "delete rows";
	direct r;
	for (int i = 1; i <= 6; ++i) { r.add("n" + std::to_string(i)); }
	r.set_state(5, sp::node_state::retired);
	const auto g = r.create("idx", 2, 3);
	const auto other = r.create("idx2", 1, 1);
	sp::drop_memberships at;
	at[g[0]] = members({{1, 1, V}, {2, 2, V}, {3, 3, L}, {5, 4, W}});
	at[g[1]] = members({{9, 1, L}, {4, 2, L}, {6, 5, V}, {7, 1, V}, {8, 99, V}});  // node 1's higher incarnation first
	sp::drop_memberships missing{{g[0], at[g[0]]}}, extra = at, zero = at;
	extra[other[0]];
	zero[g[1]].members.push_back({10, 0, V});
	const auto bound = sp::command_bound{1 << 20};
	check(r.op([&](const sp::view& v) { return sp::delete_namespace(v, "idx", missing, bound); }).refused(verdict::invalid), "a shard group without a membership is invalid");
	check(r.op([&](const sp::view& v) { return sp::delete_namespace(v, "idx", extra, bound); }).refused(verdict::invalid), "a group of another index is invalid");
	check(r.op([&](const sp::view& v) { return sp::delete_namespace(v, "idx", zero, bound); }).refused(verdict::invalid), "a member on node 0 is invalid");
	check(r.op([&](const sp::view& v) { return sp::delete_namespace(v, "idx//", at, bound); }).refused(verdict::invalid), "an invalid path is invalid");
	check(r.op([&](const sp::view& v) { return sp::delete_namespace(v, "nothing", at, bound); }).refused(verdict::version_conflict), "an absent path is a conflict");
	check(r.at == 9, "no refusal placed a command");
	check(r.remove("idx", at, bound) == 1, "the delete is one command within the bound");
	rows_are(r.rows(),
		{{{1, g[0]}, dropped(1, "idx")}, {{2, g[0]}, dropped(2, "idx")}, {{3, g[0]}, dropped(3, "idx")}, {{4, g[0]}, dropped(5, "idx")}, {{1, g[1]}, dropped(9, "idx")},
			{{2, g[1]}, dropped(4, "idx")}},
		"one row per member (learner 3 and witness 4 included), node 1 at its higher incarnation, none for retired 5 or unknown 99");
	const sp::view v(r.ix);
	check(!v.namespace_at("idx"), "the record is gone");
	std::uint64_t held = 0;
	for (sp::node_id id = 1; id <= 6; ++id) { held += v.load(id)->record.groups; }
	check(held == 1, "the loads hold only idx2's member");
	check(r.op([&](const sp::view& w) { return sp::delete_namespace(w, "idx", at, bound); }).refused(verdict::version_conflict), "a retry after the delete is a conflict on an absent record");
}

// Acks: a matching one erases, a duplicate and one for a row never written are done with
// nothing placed, one naming another incarnation is a conflict; a node with rows is never removed.
void acks() {
	context = "acks";
	direct r;
	for (int i = 1; i <= 3; ++i) { r.add("n" + std::to_string(i)); }
	const auto g = r.create("a", 1, 3);
	r.remove("a", {{g[0], members({{1, 1, V}, {2, 2, V}, {3, 3, L}})}}, {1 << 20});
	const row_map all = {{{1, g[0]}, dropped(1, "a")}, {{2, g[0]}, dropped(2, "a")}, {{3, g[0]}, dropped(3, "a")}};
	rows_are(r.rows(), all, "three rows");
	check(r.op([&](const sp::view& v) { return sp::ack_leave(v, 3, g[0], 3); }).accepted(), "the learner's ack is accepted");
	auto left = all;
	left.erase({3, g[0]});
	rows_are(r.rows(), left, "the acked row is gone, the others stay");
	const auto before = r.at;
	check(r.op([&](const sp::view& v) { return sp::ack_leave(v, 3, g[0], 3); }).done(), "a duplicate ack is done");
	check(r.op([&](const sp::view& v) { return sp::ack_leave(v, 3, 77, 1); }).done(), "an ack of a row never written is done");
	const auto other = r.op([&](const sp::view& v) { return sp::ack_leave(v, 1, g[0], 99); });
	check(other.refused(verdict::version_conflict) && other.current == 1, "an ack naming another incarnation is a conflict with the row's version");
	check(r.op([&](const sp::view& v) { return sp::ack_leave(v, 0, g[0], 1); }).refused(verdict::invalid), "node 0 is invalid");
	check(r.at == before, "none of them placed a command");
	rows_are(r.rows(), left, "and none changed a row");
	check(r.op([&](const sp::view& v) { return sp::remove_node(v, 1); }).refused(verdict::version_conflict), "a node with a row is not removed");
	check(r.op([&](const sp::view& v) { return sp::ack_leave(v, 1, g[0], 1); }).accepted(), "node 1 acks");
	check(r.op([&](const sp::view& v) { return sp::remove_node(v, 1); }).accepted(), "then it is removed");
	check(r.op([&](const sp::view& v) { return sp::remove_node(v, 3); }).accepted(), "node 3, acked, is removed");
}

// A retire larger than one command's bound: several commands, each within it, every one but the
// last saying more remain; the node's rows go and no other node's.
void retire() {
	context = "retire";
	direct r;
	for (int i = 1; i <= 3; ++i) { r.add("n" + std::to_string(i)); }
	const auto g = r.create("many", 40, 1);
	sp::drop_memberships at;
	for (auto x : g) { at[x] = members({{x, 3, V}, {x + 100, 2, L}}); }
	check(r.remove("many", at, {1 << 20}) == 1, "one delete command writes 80 rows");
	const auto others = [&] {
		row_map out;
		for (const auto& [id, row] : r.rows()) {
			if (id.first != 3) { out[id] = row; }
		}
		return out;
	};
	const auto kept = others();
	check(kept.size() == 40 && r.rows().size() == 80, "40 rows each for nodes 2 and 3");
	const sp::command_bound small{200};
	bool more = true;
	check(r.op([&](const sp::view& v) { return sp::retire_leaves(v, 3, small, &more); }).refused(verdict::invalid) && !more, "an active node's rows are not retired");
	r.set_state(3, sp::node_state::retired);
	// An erase here is 21 bytes (kind, key length, 17-byte key, flag, version 1); a command of 200
	// bytes takes its 2 header bytes and 9 erases.
	std::size_t commands = 0, erased = 0;
	for (more = true; more && commands < 100;) {
		const auto rows_before = r.rows().size();
		const auto o = r.op([&](const sp::view& v) { return sp::retire_leaves(v, 3, small, &more); });
		++commands;
		if (!check(o.accepted(), "retire command " + std::to_string(commands) + " is accepted")) { break; }
		check(o.bytes <= small.bytes, "retire command " + std::to_string(commands) + " is within the bound: " + std::to_string(o.bytes) + " bytes");
		erased += rows_before - r.rows().size();
		check(more == (r.rows().size() > 40), "`more` says whether rows remain");
	}
	check(commands == 5 && erased == 40, "40 rows in 5 commands of at most 9: " + std::to_string(commands) + " commands, " + std::to_string(erased) + " rows");
	rows_are(r.rows(), kept, "node 3's rows are gone, node 2's stay");
	check(r.op([&](const sp::view& v) { return sp::retire_leaves(v, 3, small, &more); }).done() && !more, "a retire with no row left is done");
	check(r.op([&](const sp::view& v) { return sp::retire_leaves(v, 77, small); }).done(), "a node without a record and rows is done");
	check(r.op([&](const sp::view& v) { return sp::retire_leaves(v, 2, {20}); }).refused(verdict::invalid), "an active node is refused whatever the bound");
	check(r.op([&](const sp::view& v) { return sp::remove_node(v, 3); }).accepted(), "the retired node, rows gone, is removed");
}

// The leader's view: a retire prepared while its previous command is pending erases the next
// rows, not the same ones (the bounded scan reads past the rows the overlay erases).
void pending() {
	context = "pending view";
	direct r;
	for (int i = 1; i <= 3; ++i) { r.add("n" + std::to_string(i)); }
	const auto g = r.create("p", 20, 1);
	sp::drop_memberships at;
	for (auto x : g) { at[x] = members({{x, 3, V}}); }
	r.remove("p", at, {1 << 20});
	r.set_state(3, sp::node_state::retired);
	bool more = false;
	const auto first = sp::retire_leaves(sp::view(r.ix), 3, {200}, &more);
	const std::vector<std::string> placed{first.command};
	const sp::view v(r.ix, placed);
	std::vector<sp::group_id> next;
	v.scan(sp::leaves_begin(3), sp::leaves_end(3), 2, [&](std::string_view k, std::uint64_t, std::string_view) { next.push_back(sp::leave_of(k)->second); });
	check(next == std::vector<sp::group_id>{g[9], g[10]}, "the view's first two live rows are the 10th and 11th: the pending command erased 9");
	const auto second = sp::retire_leaves(v, 3, {200}, &more);
	check(r.run(first).accepted() && r.run(second).accepted(), "both commands apply");
	check(r.rows().size() == 2 && more, "18 rows erased by the two, none twice; more remain");
}

// A delete larger than one command's bound: rows first, each command within the bound, the
// record's erase last; a row acked between commands is not written again, and a caller that lost
// its cursor writes it once more.
void split() {
	context = "delete split";
	for (const bool lost_cursor : {false, true}) {
		direct r;
		for (int i = 1; i <= 4; ++i) { r.add("n" + std::to_string(i)); }
		const auto g = r.create("split/a", 3, 3);
		sp::drop_memberships at;
		row_map want;
		for (auto x : g) {
			at[x] = members({{1, 1, V}, {2, 2, V}, {3, 3, V}, {4, 4, L}});
			for (sp::node_id n = 1; n <= 4; ++n) { want[{n, x}] = dropped(n, "split/a"); }
		}
		const sp::command_bound b{150};
		// A row's put here is 33 bytes, the record's erase and four loads about 80: 12 rows take
		// leading commands of 4 rows, then the erase alone.
		std::size_t n = 0;
		std::string after, next;
		bool acked = false, record_present_between = true;
		for (n = 1; n < 20; ++n) {
			const auto o = r.op([&](const sp::view& v) { return sp::delete_namespace(v, "split/a", at, b, after, &next); });
			if (!check(o.accepted() && o.bytes <= b.bytes, "command " + std::to_string(n) + " is accepted within the bound: " + std::to_string(o.bytes) + " bytes")) { break; }
			if (next.empty()) { break; }
			record_present_between = record_present_between && sp::view(r.ix).namespace_at("split/a").has_value();
			after = next;
			if (n == 1) {
				// The first leading command wrote node 1's rows; node 1 acks one of them at once.
				check(r.rows().count({1, g[0]}) == 1, "the first leading command wrote node 1's first row");
				check(r.op([&](const sp::view& v) { return sp::ack_leave(v, 1, g[0], 1); }).accepted(), "node 1 acks between the commands");
				acked = true;
				if (lost_cursor) { after.clear(); }
			}
		}
		check(record_present_between, "the record stays until the last command");
		check(!sp::view(r.ix).namespace_at("split/a"), "the last command erased the record");
		check(n <= 4, "12 rows of 33 bytes in at most 4 commands of 150: " + std::to_string(n));
		if (!lost_cursor) {
			want.erase({1, g[0]});
			rows_are(r.rows(), want, "every row but the acked one: it is not written again");
		} else {
			rows_are(r.rows(), want, "a caller that lost its cursor writes the acked row once more");
		}
		check(acked, "the ack ran");
		check(r.op([&](const sp::view& v) { return sp::delete_namespace(v, "split/a", at, b, after, &next); }).refused(verdict::version_conflict), "a retry after the last command is a conflict");
	}
	// A leading command accepted but not heard: prepared again from the same cursor, it skips the
	// rows already there and goes on.
	direct r;
	for (int i = 1; i <= 4; ++i) { r.add("n" + std::to_string(i)); }
	const auto g = r.create("again", 3, 3);
	sp::drop_memberships at;
	for (auto x : g) { at[x] = members({{1, 1, V}, {2, 2, V}, {3, 3, V}, {4, 4, L}}); }
	std::string next;
	check(r.op([&](const sp::view& v) { return sp::delete_namespace(v, "again", at, {150}, {}, &next); }).accepted() && !next.empty(), "a leading command");
	const auto first = r.rows().size();
	std::string next2;
	check(r.op([&](const sp::view& v) { return sp::delete_namespace(v, "again", at, {150}, {}, &next2); }).accepted() && next2 > next, "the same prepare again writes the next rows");
	check(r.rows().size() == 2 * first, "no row twice: " + std::to_string(r.rows().size()));
	check(r.op([&](const sp::view& v) { return sp::delete_namespace(v, "again", at, {30}, {}, &next); }).refused(verdict::invalid), "a bound below one row is invalid");
}

// `removed` rows: written while the record names the group; a lower incarnation and a dropped
// row win as they are; a delete turns one into a dropped row.
void removals() {
	context = "removals";
	direct r;
	for (int i = 1; i <= 3; ++i) { r.add("n" + std::to_string(i)); }
	r.set_state(3, sp::node_state::retired);
	const auto g = r.create("nr", 1, 2);
	const auto g2 = r.create("nr2", 1, 2);
	check(r.op([&](const sp::view& v) { return sp::note_removal(v, "nr", g[0], 2, 5); }).accepted(), "a removal is noted");
	rows_are(r.rows(), {{{2, g[0]}, removed(5, "nr")}}, "a removed row");
	const auto at = r.at;
	check(r.op([&](const sp::view& v) { return sp::note_removal(v, "nr", g[0], 2, 3); }).done(), "a lower incarnation is done");
	check(r.op([&](const sp::view& v) { return sp::note_removal(v, "nr", g[0], 2, 5); }).done(), "the same one again is done");
	check(r.op([&](const sp::view& v) { return sp::note_removal(v, "nr", g2[0], 2, 5); }).refused(verdict::version_conflict), "a group the record does not name is a conflict");
	check(r.op([&](const sp::view& v) { return sp::note_removal(v, "nr", g[0], 77, 5); }).refused(verdict::version_conflict), "an unknown node is a conflict");
	check(r.op([&](const sp::view& v) { return sp::note_removal(v, "nr", g[0], 3, 5); }).refused(verdict::version_conflict), "a retired node is a conflict");
	check(r.op([&](const sp::view& v) { return sp::note_removal(v, "gone", g[0], 2, 5); }).refused(verdict::version_conflict), "an absent record is a conflict");
	check(r.op([&](const sp::view& v) { return sp::note_removal(v, "nr", g[0], 2, 0); }).refused(verdict::invalid), "incarnation 0 is invalid");
	check(r.at == at, "nothing placed");
	check(r.op([&](const sp::view& v) { return sp::note_removal(v, "nr", g[0], 2, 7); }).accepted(), "a higher incarnation replaces it");
	rows_are(r.rows(), {{{2, g[0]}, removed(7, "nr")}}, "the row names 7");
	check(r.op([&](const sp::view& v) { return sp::ack_leave(v, 2, g[0], 5); }).refused(verdict::version_conflict), "an ack of the old incarnation is a conflict");
	check(r.remove("nr", {{g[0], members({{8, 2, V}, {9, 1, V}})}}, {1 << 20}) == 1, "nr is deleted");
	rows_are(r.rows(), {{{2, g[0]}, dropped(8, "nr")}, {{1, g[0]}, dropped(9, "nr")}}, "the delete turned the removed row into a dropped one");
	// A dropped row written by a leading command, the record still there: a removal is done.
	std::string next;
	const sp::drop_memberships at2{{g2[0], members({{1, 1, V}, {2, 2, V}, {4, 3, L}})}};
	check(r.op([&](const sp::view& v) { return sp::delete_namespace(v, "nr2", at2, {80}, {}, &next); }).accepted() && !next.empty(), "a leading command of nr2's delete");
	check(r.rows().count({1, g2[0]}) == 1, "it wrote node 1's row");
	check(r.op([&](const sp::view& v) { return sp::note_removal(v, "nr2", g2[0], 1, 50); }).done(), "a removal behind a dropped row is done");
	check(r.rows().at({1, g2[0]}) == dropped(1, "nr2"), "the dropped row stays");
}

// A path longer than a leave row of the bound holds is refused at create: what is created can be deleted.
void path_limit() {
	context = "path limit";
	direct r;
	for (int i = 1; i <= 3; ++i) { r.add("n" + std::to_string(i)); }
	const sp::command_bound b{400};
	const auto longest = std::string(sp::max_leave_path(b.bytes), 'p');
	check(longest.size() == 400 - sp::leave_overhead, "the longest path is the bound less a row's fixed bytes");
	check(r.op([&](const sp::view& v) { return sp::create_namespace(v, longest + "p", 1, 3, b); }).refused(verdict::invalid), "one byte longer is refused");
	const auto g = r.create(longest, 1, 3, b);
	check(r.remove(longest, {{g[0], members({{1, 1, V}, {2, 2, V}, {3, 3, L}})}}, b) > 0, "the longest path is deleted, every command within the bound");
	check(r.rows().size() == 3, "with its three rows");
}

// The range read: every row once across pages of 1, 2 and the bound, and of one byte, in group
// order, with rows added and acked ahead of and behind the cursor between pages; nothing of
// another node.
void pages() {
	for (const auto& [max_rows, max_bytes] : std::vector<std::pair<std::size_t, std::size_t>>{{1, 1 << 20}, {2, 1 << 20}, {1000, 1 << 20}, {1000, 1}, {3, 120}}) {
		context = "pages of " + std::to_string(max_rows) + " rows, " + std::to_string(max_bytes) + " bytes";
		direct r;
		std::set<sp::group_id> present;
		for (sp::group_id g = 10; g <= 200; g += 10) {
			for (sp::node_id n : {1, 2, 3}) { r.put_row(n, g, dropped(g, "n" + std::to_string(n))); }
			present.insert(g);
		}
		std::set<sp::group_id> expected = present, gone_ahead;
		std::vector<sp::group_id> seen;
		sp::group_id after = 0;
		std::size_t page_count = 0;
		bool complete = false, ordered = true, mine = true, bounded = true;
		while (!complete && page_count < 500) {
			const auto p = sp::leaves(r.ix, 2, after, max_rows, max_bytes);
			++page_count;
			bounded = bounded && p.rows.size() <= max_rows && !p.rows.empty() == (p.next != after);
			for (const auto& row : p.rows) {
				ordered = ordered && row.group > after && (seen.empty() || row.group > seen.back());
				mine = mine && row.record.path == "n2";
				seen.push_back(row.group);
			}
			complete = p.complete;
			after = p.next;
			// Between pages: a row added ahead (returned), one behind (not in this pass), one
			// acked ahead (not returned), one acked behind.
			if (complete) { break; }
			if (page_count % 2 == 1) {
				const auto ahead = after + 5;
				if (!present.count(ahead) && ahead < 250) {
					r.put_row(2, ahead, dropped(ahead, "n2"));
					present.insert(ahead);
					expected.insert(ahead);
				}
				if (after > 5 && !present.count(after - 5)) {
					r.put_row(2, after - 5, dropped(after - 5, "n2"));
					present.insert(after - 5);
				}
			} else {
				const auto next = present.upper_bound(after);
				if (next != present.end() && std::next(next) != present.end()) {
					const auto g = *std::next(next);
					check(r.op([&](const sp::view& v) { return sp::ack_leave(v, 2, g, g); }).accepted(), "an ack ahead of the cursor");
					present.erase(g);
					expected.erase(g);
					gone_ahead.insert(g);
				}
				const auto behind = present.lower_bound(after);
				if (behind != present.begin()) {
					const auto g = *std::prev(behind);
					check(r.op([&](const sp::view& v) { return sp::ack_leave(v, 2, g, g); }).accepted(), "an ack behind the cursor");
					present.erase(g);
				}
			}
		}
		check(complete, "the pass completes");
		check(ordered, "pages run in group order, past their cursor");
		check(mine, "no row of another node");
		check(bounded, "no page past its row bound, and a page moves its cursor exactly when it has rows");
		const std::set<sp::group_id> got(seen.begin(), seen.end());
		check(got.size() == seen.size(), "no row twice");
		check(got == expected, "every row present through the pass, and each added ahead, exactly once: " + std::to_string(got.size()) + " of " + std::to_string(expected.size()));
		if (page_count > 2) { check(!gone_ahead.empty(), "rows were acked ahead"); }
		if (max_bytes == 1) { check(page_count == seen.size(), "one row a page at one byte"); }
		if (max_rows == 1000 && max_bytes == (1 << 20)) { check(page_count <= 2, "the bound reads the node's rows in one page"); }
	}
	context = "pages, edges";
	direct r;
	r.put_row(1, 5, dropped(1, "x"));
	r.put_row(3, 5, dropped(1, "x"));
	const auto none = sp::leaves(r.ix, 2, 0, 4, 1 << 20);
	check(none.rows.empty() && none.complete && none.next == 0, "a node without rows: an empty, complete page");
	const auto top = sp::leaves(r.ix, 1, ~sp::group_id(0), 4, 1 << 20);
	check(top.rows.empty() && top.complete, "past the largest group: empty");
	r.put_row(~sp::node_id(0), ~sp::group_id(0), dropped(1, "x"));
	const auto last = sp::leaves(r.ix, ~sp::node_id(0), 0, 4, 1 << 20);
	check(last.rows.size() == 1 && last.rows[0].group == ~sp::group_id(0), "the largest node's largest group");
	bool threw = false;
	try {
		sp::leaves(r.ix, 1, 0, 0, 1);
	} catch (const std::invalid_argument&) {
		threw = true;
	}
	check(threw, "a page of no rows is an argument error");
}

// Through the root group's writer, at one voter: the lifecycle step by step, the root restarted
// after every step (clean, then a power cut, alternating), and its rows read back as values.
void restarts() {
	context = "restarts";
	world w(1, 3);
	if (!check(w.settle(), "the root settles")) { return; }
	const auto leader = [&]() -> node& { return *w.leader(); };
	bool cut = false;
	const auto restart = [&](const std::string& step) {
		auto& x = *w.nodes.at(1);
		w.shut(x, cut);
		cut = !cut;
		check(w.settle(), "the root settles after a restart past " + step);
	};
	const auto submit = [&](operation op) {
		auto s = w.submit(leader(), std::move(op));
		w.run_until(s);
		return s;
	};
	const auto rows = [&] {
		auto s = w.read(leader(), [](const sp::view& v) { return rows_of(v); });
		return s->value ? *s->value : row_map{};
	};
	const auto done = [](const std::shared_ptr<started<sg::submitted>>& s) {
		return s->done && !s->error && s->value->refused && s->value->refused->result == verdict::accepted && s->value->placements == 0;
	};
	for (int i = 1; i <= 4; ++i) { check(accepted(submit([i](const sp::view& v) { return sp::add_node(v, named("n" + std::to_string(i))); })), "a node is added"); }
	auto ns = std::make_shared<sp::namespace_record>();
	check(accepted(submit([ns](const sp::view& v) { return sp::create_namespace(v, "r", 2, 3, bound, 0, ns.get()); })), "r is created");
	restart("create");
	const auto g1 = ns->shards.at(0).group, g2 = ns->shards.at(1).group;
	const sp::drop_memberships at{{g1, members({{1, 1, V}, {2, 2, V}, {3, 3, L}, {4, 4, W}})}, {g2, members({{1, 1, V}, {2, 2, V}, {5, 4, L}})}};
	row_map want;
	for (sp::node_id n = 1; n <= 4; ++n) { want[{n, g1}] = dropped(n, "r"); }
	want[{1, g2}] = dropped(1, "r");
	want[{2, g2}] = dropped(2, "r");
	want[{4, g2}] = dropped(5, "r");
	// The delete split by a small bound, the root restarted between its commands; the caller
	// keeps its cursor.
	const sp::command_bound small{150};
	auto after = std::make_shared<std::string>(), next = std::make_shared<std::string>();
	std::size_t commands = 0;
	for (; commands < 10;) {
		auto s = submit([&at, small, after, next](const sp::view& v) { return sp::delete_namespace(v, "r", at, small, *after, next.get()); });
		++commands;
		if (!check(accepted(s), "delete command " + std::to_string(commands) + " is accepted: " + what(s->error))) { break; }
		restart("delete command " + std::to_string(commands));
		if (next->empty()) { break; }
		*after = *next;
	}
	check(commands >= 2, "the delete took several commands");
	rows_are(rows(), want, "after the delete and a restart: one row per member");
	check(accepted(submit([g1](const sp::view& v) { return sp::ack_leave(v, 3, g1, 3); })), "the learner acks");
	want.erase({3, g1});
	restart("an ack");
	rows_are(rows(), want, "after the ack and a restart");
	check(done(submit([g1](const sp::view& v) { return sp::ack_leave(v, 3, g1, 3); })), "a duplicate ack is done");
	check(done(submit([](const sp::view& v) { return sp::ack_leave(v, 2, 99, 1); })), "an ack of an absent row is done");
	restart("a duplicate ack");
	rows_are(rows(), want, "after a duplicate ack and a restart");
	check(accepted(submit([](const sp::view& v) { return sp::update_node(v, 4, named("n4", sp::node_state::retired)); })), "node 4 retires");
	auto more = std::make_shared<bool>(true);
	std::size_t retires = 0;
	while (*more && retires < 10) {
		check(accepted(submit([more](const sp::view& v) { return sp::retire_leaves(v, 4, {30}, more.get()); })), "a retire command");
		++retires;
		restart("a retire command");
	}
	want.erase({4, g1});
	want.erase({4, g2});
	check(retires == 2, "two rows past a one-erase bound: two commands");
	rows_are(rows(), want, "after the retire and a restart");
	check(accepted(submit([](const sp::view& v) { return sp::remove_node(v, 4); })), "the retired node is removed");
	for (auto [n, g, inc] : std::vector<std::tuple<sp::node_id, sp::group_id, std::uint64_t>>{{1, g1, 1}, {2, g1, 2}, {1, g2, 1}, {2, g2, 2}}) {
		check(accepted(submit([n, g, inc](const sp::view& v) { return sp::ack_leave(v, n, g, inc); })), "an ack");
	}
	restart("the last acks");
	rows_are(rows(), {}, "every row acked or retired");
	check(rows_of(sp::view(leader().p->g->strata())) == row_map{}, "the leader's index holds none");
}

}  // namespace

int main() {
	delete_rows();
	acks();
	retire();
	pending();
	split();
	removals();
	path_limit();
	pages();
	restarts();
	std::printf("leave rows: %s\n", failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
