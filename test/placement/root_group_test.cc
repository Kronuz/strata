// The root authority on strata::group (quest placement A1): node and namespace records created,
// read and deleted through the leader's prepared commands, with `twitter` and `twitter/user`
// distinct; and at 3 and 5 voters, every minority lost at a seeded event while writes run, the
// survivors electing and taking more writes, with no acknowledged record lost. A namespace's
// attributes replaced on the version its caller read (quest strata-index-attributes A3).
// `root_group_test [schedules [first]]`; `0` schedules runs the lone-voter cases alone.
#include "root_world.hh"

#include <cstdio>
#include <string>

namespace {

using namespace root_test;

sp::node_record named(std::string name) {
	sp::node_record n;
	n.name = std::move(name);
	n.addresses = {n.name + ":9880"};
	n.pin = std::string(32, 'k');
	return n;
}

// Every record on a node's index, decoded, by key: the digest the voters compare.
std::map<std::string, std::pair<std::uint64_t, std::string>> records(sp::index_type& ix) {
	std::map<std::string, std::pair<std::uint64_t, std::string>> out;
	ix.scan("", [&](std::string_view k, std::string_view v, std::uint64_t version) { out[std::string(k)] = {version, std::string(v)}; });
	return out;
}

// A replay from empty of a log's commands through the application alone, on a fresh index.
std::map<std::string, std::pair<std::uint64_t, std::string>> replay(const std::map<std::uint64_t, traced::seen_entry>& log, std::uint64_t through) {
	fl::filesystem fs;
	fl::io io(fs);
	strata::basic_index_options<strata::document_layout> o;
	o.keyed = true;
	auto ix = sp::index_type::create(io, o, {'r', 'e', 'f'});
	sp::root app;
	sp::index_type::transaction t;
	sp::root::state s;
	for (std::uint64_t i = 1; i <= through; ++i) {
		const auto& e = log.at(i);
		const sg::entry view{i, e.term, e.kind, e.command};
		if (t.clear(); app.transaction(s, view, t)) { ix.apply(t, strata::files::position{i, 1}); }
	}
	return records(ix);
}

std::shared_ptr<started<sg::submitted>> add(world& w, node& at, std::string name, sp::node_id* id = nullptr) {
	return w.submit(at, [name, id](const sp::view& v) { return sp::add_node(v, named(name), id); });
}
std::shared_ptr<started<sg::submitted>> create(world& w, node& at, std::string path, std::size_t shards, std::uint32_t rf, std::shared_ptr<sp::namespace_record> placed = nullptr) {
	return w.submit(at, [path, shards, rf, placed](const sp::view& v) { return sp::create_namespace(v, path, shards, rf, bound, 0, placed.get()); });
}
bool refused(const std::shared_ptr<started<sg::submitted>>& s, strata::verdict::outcome why) {
	return s->done && !s->error && s->value->refused && s->value->refused->result == why;
}

// One voter: the records' lifecycle with values.
void lone() {
	context = "lone voter";
	world w(1, 1);
	if (!check(w.settle(), "the root settles")) { return; }
	auto& l = *w.leader();
	sp::node_id ids[3] = {};
	for (int i = 0; i < 3; ++i) {
		auto s = add(w, l, "node-" + std::to_string(i), &ids[i]);
		w.run_until(s);
		check(accepted(s), "node " + std::to_string(i) + " is added: " + what(s->error));
		check(ids[i] == sp::node_id(i + 1), "node ids count from 1");
	}
	auto tw = std::make_shared<sp::namespace_record>(), user = std::make_shared<sp::namespace_record>();
	auto a = create(w, l, "twitter", 2, 3, tw);
	w.run_until(a);
	auto b = create(w, l, "twitter/user", 1, 2, user);
	w.run_until(b);
	check(accepted(a) && accepted(b), "twitter and twitter/user are created");
	auto again = create(w, l, "twitter", 1, 1);
	w.run_until(again);
	check(refused(again, strata::verdict::version_conflict), "a second twitter is refused at prepare, nothing placed");
	check(again->value && again->value->placements == 0, "the refusal placed nothing");
	auto bad = create(w, l, "twitter//x", 1, 1);
	w.run_until(bad);
	check(refused(bad, strata::verdict::invalid), "an empty name is invalid");

	auto r = w.read(l, [](const sp::view& v) { return std::pair{v.namespace_at("twitter"), v.namespace_at("twitter/user")}; });
	check(r->done && !r->error, "the read answers");
	if (r->value) {
		const auto& [t, u] = *r->value;
		check(t && t->record == *tw && t->version == 1, "twitter reads as placed");
		check(u && u->record == *user && u->version == 1, "twitter/user reads as placed, a record of its own");
		check(tw->shards.size() == 2 && tw->shards[0].members.size() == 3 && user->shards[0].members.size() == 3, "3 data members at rf 3; 2 and a witness at rf 2");
		check(tw->shards[0].group == 1 && tw->shards[1].group == 2 && user->shards[0].group == 3, "group ids from the counter, never reused");
	}
	// Loads follow placement: 2 x 3 + 3 memberships, 3 leaderships.
	auto loads = w.read(l, [&](const sp::view& v) {
		std::uint64_t g = 0, k = 0;
		for (auto id : ids) {
			g += v.load(id)->record.groups;
			k += v.load(id)->record.leaders;
		}
		return std::pair{g, k};
	});
	check(loads->value && *loads->value == std::pair<std::uint64_t, std::uint64_t>{9, 3}, "loads count every membership and leadership");

	// A node with groups is not removed; a node update moves the directory version.
	auto rm = w.submit(l, [&](const sp::view& v) { return sp::remove_node(v, ids[0]); });
	w.run_until(rm);
	check(refused(rm, strata::verdict::version_conflict), "a node holding groups is not removed");
	auto up = w.submit(l, [&](const sp::view& v) {
		auto n = named("node-0");
		n.state = sp::node_state::leaving;
		return sp::update_node(v, ids[0], n);
	});
	w.run_until(up);
	check(accepted(up), "a node update is accepted");
	auto dir = w.read(l, [&](const sp::view& v) { return std::pair{v.directory()->version, v.node(ids[0])->record}; });
	if (check(dir->value.has_value(), "the directory reads")) {
		check(dir->value->first == 4 && dir->value->second.directory_version == 4 && dir->value->second.state == sp::node_state::leaving,
			"the update wrote directory version 4 (three adds, one update) into the node record");
	}
	// A leaving node takes no new shard.
	auto later = std::make_shared<sp::namespace_record>();
	auto c = create(w, l, "later", 3, 3, later);
	w.run_until(c);
	bool avoided = accepted(c);
	for (const auto& s : later->shards) {
		for (const auto& m : s.members) { avoided = avoided && m.node != ids[0]; }
	}
	check(avoided, "placement skips a node that is not active");

	// Deletes: twitter goes, twitter/user stays; then the node holds nothing and is removed.
	for (const char* p : {"twitter", "later"}) {
		auto d = w.submit(l, [p](const sp::view& v) { return sp::delete_namespace(v, p, no_members(v, p), bound); });
		w.run_until(d);
		check(accepted(d), std::string("delete ") + p);
	}
	auto gone = w.read(l, [](const sp::view& v) { return std::pair{v.namespace_at("twitter").has_value(), v.namespace_at("twitter/user").has_value()}; });
	check(gone->value && *gone->value == std::pair{false, true}, "deleting twitter leaves twitter/user");
	auto d = w.submit(l, [](const sp::view& v) { return sp::delete_namespace(v, "twitter/user", no_members(v, "twitter/user"), bound); });
	w.run_until(d);
	auto rm2 = w.submit(l, [&](const sp::view& v) { return sp::remove_node(v, ids[0]); });
	w.run_until(rm2);
	check(accepted(d) && accepted(rm2), "with its namespaces gone the node is removed");
	auto after = w.read(l, [&](const sp::view& v) {
		std::uint64_t g = 0;
		for (auto id : {ids[1], ids[2]}) { g += v.load(id)->record.groups + v.load(id)->record.leaders; }
		return std::pair{v.node(ids[0]).has_value() || v.load(ids[0]).has_value(), g};
	});
	check(after->value && *after->value == std::pair<bool, std::uint64_t>{false, 0}, "the removed node's records are gone and every load is back to zero");

	// Five creations at once: each prepared from the view with the others pending, one placement each.
	std::vector<std::shared_ptr<started<sg::submitted>>> burst;
	for (int i = 0; i < 5; ++i) { burst.push_back(create(w, l, "burst/" + std::to_string(i), 2, 2)); }
	bool one_each = true;
	for (auto& s : burst) {
		w.run_until(s);
		one_each = one_each && accepted(s) && s->value->placements == 1;
	}
	check(one_each, "concurrent creations each take one placement: the pending ones are in the view");
	auto ids_after = w.read(l, [](const sp::view& v) {
		std::set<sp::group_id> seen;
		std::size_t n = 0;
		for (int i = 0; i < 5; ++i) {
			const auto ns = v.namespace_at("burst/" + std::to_string(i));  // held: a temporary's member dangles in a range-for
			if (!ns) { return false; }
			for (const auto& s : ns->record.shards) {
				seen.insert(s.group);
				++n;
			}
		}
		return seen.size() == n;
	});
	check(ids_after->value && *ids_after->value, "concurrent creations take distinct group ids");

	// A command prepared from a view another command has since changed loses its race: strata
	// refuses it on the version it expected, and the record stays as the winner wrote it.
	std::string stale;
	auto prep = w.read(l, [&](const sp::view& v) { return sp::create_namespace(v, "race", 1, 1, bound).command; });
	if (check(prep->value.has_value(), "a stale command is prepared")) { stale = *prep->value; }
	auto winner = std::make_shared<sp::namespace_record>();
	auto won = create(w, l, "race", 2, 2, winner);
	w.run_until(won);
	auto lost = start(l.p->loop_ref(), l.p->g->propose(stale));
	w.run_until(lost);
	check(accepted(won) && lost->done && !lost->error && lost->value->applied && lost->value->applied->result == strata::verdict::version_conflict, "the stale command is refused on its expected version");
	auto race = w.read(l, [](const sp::view& v) { return v.namespace_at("race"); });
	check(race->value && *race->value && (*race->value)->record == *winner, "the record is the winner's");

	// A command of format 1 that fails its decoder is refused `invalid` and writes nothing (another
	// format fences: test/compat/root_fence_test.cc).
	for (std::string bytes : {std::string("\x01\x01\x02\x01" "D\x00", 6), std::string("\x01garbage")}) {
		auto p = start(l.p->loop_ref(), l.p->g->propose(bytes));
		w.run_until(p);
		check(p->done && !p->error && p->value->applied && p->value->applied->result == strata::verdict::invalid, "a malformed command is answered invalid");
	}
	check(w.settle(), "the root settles");
	check(records(l.p->g->strata()) == replay(l.log, l.p->g->applied()), "the root's records equal a replay of its log");
}

// Two callers that read version v replace a namespace's attributes: exactly one applies, the
// other is refused naming v + 1 and its retry at v + 1 applies; the record's shards, rf, settings
// version and the loads stay as they were.
void attributes() {
	context = "attributes";
	world w(1, 1);
	if (!check(w.settle(), "the root settles")) { return; }
	auto& l = *w.leader();
	for (int i = 0; i < 3; ++i) {
		auto s = add(w, l, "node-" + std::to_string(i));
		w.run_until(s);
		check(accepted(s), "node " + std::to_string(i) + " is added");
	}
	auto placed = std::make_shared<sp::namespace_record>();
	auto c = w.submit(l, [placed](const sp::view& v) { return sp::create_namespace(v, "twitter", 2, 2, bound, 9, placed.get()); });
	w.run_until(c);
	if (!check(accepted(c), "twitter is created")) { return; }
	// A create without attributes stores format 1, the bytes a record had before attributes; one
	// with attributes stores them in the same commit, as format 2.
	const std::string schema = std::string("{\"id\":\"keyword\"}\0\xff", 18);
	auto with = std::make_shared<sp::namespace_record>();
	auto cw = w.submit(l, [with, schema](const sp::view& v) { return sp::create_namespace(v, "indexed", 2, 2, bound, 4, with.get(), schema); });
	w.run_until(cw);
	check(accepted(cw) && with->attributes == schema, "a create with attributes is accepted and places them");
	auto raw = w.read(l, [](const sp::view& v) { return std::pair{v.get(sp::namespace_key("twitter")), v.get(sp::namespace_key("indexed"))}; });
	if (check(raw->value && raw->value->first && raw->value->second, "both records read raw")) {
		const auto& [plain, schema_on] = *raw->value;
		auto old = *placed;
		check(plain->bytes == sp::encode(old) && std::uint8_t(plain->bytes[0]) == sp::record_format, "a create without attributes stores format 1, byte for byte");
		check(std::uint8_t(schema_on->bytes[0]) == sp::namespace_attributes_format && schema_on->version == 1, "a create with attributes stores format 2 at version 1, one commit");
		const auto d = sp::decode_namespace(schema_on->bytes);
		check(d == *with && d.attributes == schema && d.rf == 2 && d.settings_version == 4 && d.shards.size() == 2, "the created record reads back with its attributes");
		auto stripped = d;
		stripped.attributes.clear();
		check(schema_on->bytes == sp::encode(d) && sp::encode(stripped).substr(1) == schema_on->bytes.substr(1, sp::encode(stripped).size() - 1), "format 2 is format 1's fields, then the attributes");
	}
	const auto replace = [&](sp::namespace_stamp at, std::string attributes, std::shared_ptr<sp::namespace_stamp> heard = nullptr, std::string path = "twitter") {
		return w.submit(l, [at, attributes, heard, path](const sp::view& v) { return sp::replace_attributes(v, path, at, attributes, heard.get()); });
	};
	const auto stamp_of = [&](std::string path) {
		auto r = w.read(l, [path](const sp::view& v) { return v.namespace_at(path); });
		return r->value && *r->value ? std::optional<sp::versioned<sp::namespace_record>>(**r->value) : std::nullopt;
	};

	using loads_type = std::vector<std::pair<std::uint64_t, std::uint64_t>>;
	const auto state = [&] {
		return w.read(l, [](const sp::view& v) {
			loads_type loads;
			for (sp::node_id id = 1; id <= 3; ++id) { loads.push_back({v.load(id)->record.groups, v.load(id)->record.leaders}); }
			return std::pair{v.namespace_at("twitter"), loads};
		});
	};
	const auto before = state();
	if (!check(before->value && before->value->first, "twitter reads")) { return; }
	const auto s0 = before->value->first->stamp();
	const auto v0 = s0.version;
	check(s0.group == placed->shards.front().group, "a namespace's stamp is its first shard's group and its version");
	check(before->value->first->record == *placed && placed->attributes.empty(), "a created namespace has no attributes");
	// Both callers read v0; both submit before either applies.
	auto heard_a = std::make_shared<sp::namespace_stamp>(), heard_b = std::make_shared<sp::namespace_stamp>();
	auto a = replace(s0, "schema-a", heard_a);
	auto b = replace(s0, "schema-b", heard_b);
	w.run_until(a);
	w.run_until(b);
	const bool a_won = accepted(a), b_won = accepted(b);
	check(a_won != b_won, "exactly one of two replaces at one version applies");
	const auto& loser = a_won ? b : a;
	const auto loser_heard = a_won ? *heard_b : *heard_a;
	const std::string won = a_won ? "schema-a" : "schema-b", lost = a_won ? "schema-b" : "schema-a";
	check(refused(loser, strata::verdict::version_conflict) && loser->value->refused->current_version == v0 + 1, "the other is refused, naming the current version v + 1");
	check(loser_heard == sp::namespace_stamp{s0.group, v0 + 1}, "the refusal names the current stamp: the same group at v + 1");
	auto mid = state();
	check(mid->value && mid->value->first && mid->value->first->version == v0 + 1 && mid->value->first->record.attributes == won, "the record holds the winner's attributes at v + 1");

	// The loser retries at the version it was told.
	auto retry = replace(loser_heard, lost);
	w.run_until(retry);
	check(accepted(retry), "the loser's retry at the current version applies");
	auto after = state();
	if (check(after->value && after->value->first, "twitter reads after the replaces")) {
		const auto& got = *after->value->first;
		check(got.version == v0 + 2 && got.record.attributes == lost, "the record holds the retry's attributes at v + 2");
		auto expected = *placed;
		expected.attributes = lost;
		check(got.record == expected && got.record.rf == 2 && got.record.settings_version == 9, "shards, rf and settings version are unchanged by attributes replaces");
		check(after->value->second == before->value->second, "the loads are unchanged by attributes replaces");
	}

	// Two commands prepared from one view: strata refuses the second on its expected version.
	auto prep = w.read(l, [](const sp::view& v) { return std::pair{sp::replace_attributes(v, "twitter", v.namespace_at("twitter")->stamp(), "x"), sp::replace_attributes(v, "twitter", v.namespace_at("twitter")->stamp(), "y")}; });
	if (check(prep->value.has_value(), "two commands are prepared from one view")) {
		auto first = start(l.p->loop_ref(), l.p->g->propose(prep->value->first.command));
		w.run_until(first);
		auto second = start(l.p->loop_ref(), l.p->g->propose(prep->value->second.command));
		w.run_until(second);
		check(first->done && !first->error && first->value->applied && first->value->applied->result == strata::verdict::accepted, "the first applies");
		check(second->done && !second->error && second->value->applied && second->value->applied->result == strata::verdict::version_conflict && second->value->applied->current_version == v0 + 3,
			"the second is refused at apply, naming the current version");
	}

	// A repair's replace keeps the attributes; a replace of an absent path names version 0.
	auto keep = w.submit(l, [](const sp::view& v) {
		auto r = v.namespace_at("twitter")->record;
		r.attributes = "repair's";
		return sp::replace_namespace(v, "twitter", r);
	});
	w.run_until(keep);
	auto kept = w.read(l, [](const sp::view& v) { return v.namespace_at("twitter"); });
	check(accepted(keep) && kept->value && *kept->value && (*kept->value)->record.attributes == "x" && (*kept->value)->version == v0 + 4, "replace_namespace keeps the attributes");
	auto heard_absent = std::make_shared<sp::namespace_stamp>(sp::namespace_stamp{7, 7});
	auto absent = replace({}, "z", heard_absent, "absent");
	w.run_until(absent);
	check(refused(absent, strata::verdict::version_conflict) && absent->value->refused->current_version == 0 && *heard_absent == sp::namespace_stamp{}, "an absent path is refused naming version 0, stamp {0, 0}");

	// A repair prepared before an attributes replace applies conflicts at apply, is prepared
	// again from the view holding the new attributes, and keeps them (R4's interleaving).
	auto stale = w.read(l, [](const sp::view& v) {
		auto r = v.namespace_at("twitter")->record;
		r.rf = 3;
		return sp::replace_namespace(v, "twitter", r);
	});
	const auto before_repair = stamp_of("twitter");
	if (check(stale->value && !stale->value->refused && before_repair, "a repair is prepared before the replace")) {
		auto between = replace(before_repair->stamp(), "between");
		w.run_until(between);
		check(accepted(between), "the replace applies after the repair was prepared");
		auto calls = std::make_shared<int>(0);
		auto repair = w.submit(l, [calls, first = *stale->value](const sp::view& v) -> sg::prepared {
			if ((*calls)++ == 0) { return first; }
			auto r = v.namespace_at("twitter")->record;
			r.rf = 3;
			return sp::replace_namespace(v, "twitter", r);
		});
		w.run_until(repair);
		check(accepted(repair) && *calls == 2 && repair->value->placements == 2, "the stale repair conflicts at apply and is prepared again");
		const auto got = stamp_of("twitter");
		check(got && got->record.rf == 3 && got->record.attributes == "between" && got->version == before_repair->version + 2, "the record holds the repair and the attributes replaced between");
	}

	// A path deleted and created again restarts its version at 1, but not its group: a replace
	// at the deleted index's stamp is refused and the new index's attributes stay.
	auto c_old = w.submit(l, [](const sp::view& v) { return sp::create_namespace(v, "aba", 1, 1, bound, 0, nullptr, "schema-old"); });
	w.run_until(c_old);
	const auto old_rec = stamp_of("aba");
	auto del = w.submit(l, [](const sp::view& v) { return sp::delete_namespace(v, "aba", no_members(v, "aba"), bound); });
	w.run_until(del);
	auto c_new = w.submit(l, [](const sp::view& v) { return sp::create_namespace(v, "aba", 1, 1, bound, 0, nullptr, "schema-new"); });
	w.run_until(c_new);
	const auto new_rec = stamp_of("aba");
	if (check(accepted(c_old) && accepted(del) && accepted(c_new) && old_rec && new_rec, "aba is created, deleted and created again")) {
		const auto so = old_rec->stamp(), sn = new_rec->stamp();
		check(so.version == sn.version && so.group != sn.group, "the version restarts, the group does not");
		auto heard = std::make_shared<sp::namespace_stamp>();
		auto stale_replace = replace(so, "schema-old+field", heard, "aba");
		w.run_until(stale_replace);
		check(refused(stale_replace, strata::verdict::version_conflict) && *heard == sn, "a replace at the deleted index's stamp is refused, naming the new stamp");
		const auto kept_new = stamp_of("aba");
		check(kept_new && kept_new->record.attributes == "schema-new" && kept_new->stamp() == sn, "the new index's attributes stay");
		auto fresh = replace(*heard, "schema-new+field", nullptr, "aba");
		w.run_until(fresh);
		check(accepted(fresh), "a replace at the new stamp applies");
	}

	// Attributes past the command ceiling are refused `invalid` at prepare: nothing is placed.
	auto huge = w.read(l, [](const sp::view& v) {
		const std::string big(::strata::command::max_bytes, 'a');
		sp::namespace_record placed_huge;
		const auto r = sp::replace_attributes(v, "twitter", v.namespace_at("twitter")->stamp(), big);
		const auto cr = sp::create_namespace(v, "huge", 1, 1, bound, 0, &placed_huge, big);
		return r.refused && r.refused->result == strata::verdict::invalid && cr.refused && cr.refused->result == strata::verdict::invalid && placed_huge.shards.empty();
	});
	check(huge->value && *huge->value, "attributes past the command ceiling are refused invalid at prepare, by replace and by create");
	check(w.settle(), "the root settles");
	check(records(l.p->g->strata()) == replay(l.log, l.p->g->applied()), "the root's records equal a replay of its log");
}

// Voters: a minority (every one, across seeds) lost at a seeded event while writes run.
struct outcome {
	std::uint64_t acked = 0, applied = 0;
};
outcome minority(unsigned voters, std::uint64_t seed) {
	world w(voters, seed);
	std::mt19937_64 gen(seed ^ 0x9e3779b97f4a7c15ull);
	// The minority: the seed's subset of the largest minority size, so the seeds cover every one.
	std::vector<std::set<cs::NodeId>> subsets;
	const unsigned size = (voters - 1) / 2;
	for (unsigned mask = 0; mask < (1u << voters); ++mask) {
		if (unsigned(__builtin_popcount(mask)) != size) { continue; }
		std::set<cs::NodeId> s;
		for (unsigned b = 0; b < voters; ++b) {
			if (mask & (1u << b)) { s.insert(cs::NodeId(b + 1)); }
		}
		subsets.push_back(s);
	}
	const auto& lost = subsets[seed % subsets.size()];
	const std::uint64_t events = 2500, lose_at = 300 + gen() % 1200;
	const bool restart = seed % 2 == 0;  // a survivor's power cut and restart after the loss
	const std::uint64_t restart_at = lose_at + 200 + gen() % 400;
	const cs::NodeId restarted = [&] {
		for (cs::NodeId id = 1; id <= voters; ++id) {
			if (!lost.count(id)) { return id; }
		}
		return cs::NodeId(0);
	}();
	std::string list;
	for (auto id : lost) { list += " " + std::to_string(id); }
	context = std::to_string(voters) + " voters, seed " + std::to_string(seed) + ", lost" + list + " at event " + std::to_string(lose_at) +
		(restart ? ", node " + std::to_string(restarted) + " restarted at " + std::to_string(restart_at) : "");
	outcome out;
	if (!check(w.settle(), "the root settles")) { return out; }

	struct request {
		std::string path;  // empty for a node
		bool erase = false;
		std::shared_ptr<sp::namespace_record> placed;
		std::shared_ptr<started<sg::submitted>> s;
	};
	// What the acknowledged answers say of each path; a path whose last request has no
	// acknowledged answer is in neither, since its outcome is unknown.
	std::map<std::string, sp::namespace_record> created;
	std::set<std::string> deleted;
	const auto settle_path = [&](const request& r) {
		if (r.s->done && !r.s->error && r.s->value->refused) { return; }  // refused at prepare: nothing placed
		created.erase(r.path);
		deleted.erase(r.path);
		if (!accepted(r.s)) { return; }
		if (r.erase) {
			deleted.insert(r.path);
		} else {
			created[r.path] = *r.placed;
		}
	};
	std::uint64_t nodes_acked = 0;
	std::vector<request> in_flight;
	const std::vector<std::string> names = {"a", "a/b", "a/b/c", "ab", "a-b", "b", "b/a", ".x", ".x/y", "twitter", "twitter/user", "z/z"};
	std::uint64_t added = 0;
	for (std::uint64_t e = 0; e < events; ++e) {
		if (e == lose_at) {
			for (auto id : lost) {
				auto& x = *w.nodes.at(id);
				if (x.up()) { w.shut(x, true); }
				x.lost = true;
			}
		}
		if (restart && e == restart_at && w.nodes.at(restarted)->up()) { w.shut(*w.nodes.at(restarted), true); }
		if (restart && e == restart_at + 100 && !w.nodes.at(restarted)->up()) { w.boot(*w.nodes.at(restarted)); }
		std::erase_if(in_flight, [&](const request& r) {
			if (!r.s->done) { return false; }
			if (accepted(r.s)) {
				++out.acked;
				nodes_acked += r.path.empty();
			}
			if (!r.path.empty()) { settle_path(r); }
			return true;
		});
		if (in_flight.size() < 3 && gen() % 4 == 0) {
			if (auto* l = w.leader()) {
				request r;
				if (added < 4 || gen() % 6 == 0) {
					++added;
					r.s = add(w, *l, "n" + std::to_string(added));
				} else {
					r.path = names[gen() % names.size()];
					bool busy = false;
					for (const auto& f : in_flight) { busy = busy || f.path == r.path; }
					if (busy) {
						w.step();
						continue;
					}
					if (created.count(r.path) && gen() % 2 == 0) {
						r.erase = true;
						r.s = w.submit(*l, [p = r.path](const sp::view& v) { return sp::delete_namespace(v, p, no_members(v, p), bound); });
					} else {
						r.placed = std::make_shared<sp::namespace_record>();
						r.s = create(w, *l, r.path, 1 + gen() % 3, std::uint32_t(1 + gen() % 3), r.placed);
					}
				}
				in_flight.push_back(std::move(r));
			}
		}
		w.step();
	}
	if (!check(w.settle(), "the survivors settle")) { return out; }
	for (const auto& r : in_flight) {
		if (!r.path.empty()) { settle_path(r); }
		if (accepted(r.s)) {
			++out.acked;
			nodes_acked += r.path.empty();
		}
	}
	// The oracle: every survivor holds every acknowledged record, the same records, and a replay.
	const node* first = nullptr;
	for (auto& [id, x] : w.nodes) {
		if (!x->up()) { continue; }
		if (!first) { first = x.get(); }
		const auto who = "node " + std::to_string(id);
		check(!x->app.diverged, who + " applied an index twice with different entries");
		check(!x->p->g->fenced(), who + " is not fenced: " + x->p->g->fence_reason());
		auto& ix = x->p->g->strata();
		const sp::view v(ix);
		for (const auto& [path, ns] : created) {
			const auto got = v.namespace_at(path);
			check(got && got->record == ns, who + " holds acknowledged " + path);
		}
		for (const auto& path : deleted) { check(!v.namespace_at(path), who + " holds no acknowledged delete " + path); }
		std::uint64_t nodes_held = 0;
		ix.scan(sp::nodes_begin(), sp::nodes_end(), [&](std::string_view, std::string_view, std::uint64_t) { ++nodes_held; });
		check(nodes_held >= nodes_acked, who + " holds every acknowledged node");
		const auto through = x->p->g->applied();
		out.applied = through;
		check(records(ix) == replay(x->log, through), who + "'s records equal a replay of its log");
		if (first != x.get()) { check(records(ix) == records(first->p->g->strata()), who + "'s records equal node " + std::to_string(first->id) + "'s"); }
	}
	return out;
}

}  // namespace

int main(int argc, char** argv) {
	const std::uint64_t schedules = argc > 1 ? std::stoull(argv[1]) : 20, first = argc > 2 ? std::stoull(argv[2]) : 1;
	lone();
	attributes();
	std::uint64_t acked = 0, applied = 0, runs = 0;
	for (unsigned voters : {3u, 5u}) {
		for (std::uint64_t seed = first; seed < first + schedules; ++seed) {
			const auto o = minority(voters, seed);
			acked += o.acked;
			applied += o.applied;
			++runs;
		}
	}
	std::printf("root group: lone voter, %llu minority-loss schedules (3 and 5 voters, seeds %llu-%llu), %llu acknowledged, %llu entries applied: %s\n", (unsigned long long)runs,
		(unsigned long long)first, (unsigned long long)(first + schedules - 1), (unsigned long long)acked, (unsigned long long)applied, failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
