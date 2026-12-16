// F8 (docs/mechanisms/compatibility.md): a root command this build cannot read fences every
// replica at its entry, never applies as a no-op. At 3 voters, a command of format 2 is proposed
// after a node is added: each replica fences naming it unsupported, its applied index stops before
// the entry, its records stay as they were, no `invalid` answer reaches the proposer, nothing is
// marked damaged, and a restart fences again at the same entry, which stays unapplied for a build
// that reads it. The proposer's overlay refuses to predict past it.
// `compat_root_fence_test [seed]`.
#include "../placement/root_world.hh"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

using namespace root_test;

std::map<std::string, std::pair<std::uint64_t, std::string>> records(sp::index_type& ix) {
	std::map<std::string, std::pair<std::uint64_t, std::string>> out;
	ix.scan("", [&](std::string_view k, std::string_view v, std::uint64_t version) { out[std::string(k)] = {version, std::string(v)}; });
	return out;
}

// A command of format 2, its body format 1's: what a later release proposes.
std::string newer_command() {
	sp::command c{{{sp::write::put, sp::load_key(1), std::nullopt, sp::encode(sp::load_record{0, 0})}}};
	auto bytes = sp::encode(c);
	bytes[0] = 2;
	return bytes;
}

bool unsupported_reason(const std::string& reason) { return reason.find("unsupported root command") != std::string::npos; }

void fence(std::uint64_t seed) {
	context = "seed " + std::to_string(seed);
	world w(3, seed);
	if (!check(w.settle(), "the root settles")) { return; }
	sp::node_record n;
	n.name = "node-1";
	n.addresses = {"node-1:9880"};
	n.pin = std::string(32, 'k');
	auto add = w.submit(*w.leader(), [n](const sp::view& v) { return sp::add_node(v, n); });
	w.run_until(add);
	if (!check(accepted(add), "a node is added: " + what(add->error)) || !check(w.settle(), "the add settles")) { return; }

	auto& l = *w.leader();
	const auto before = records(l.p->g->strata());
	const auto applied = l.p->g->applied();
	// The overlay never predicts past a command it cannot read.
	bool overlay_refused = false;
	try {
		const sp::view v(l.p->g->strata(), {newer_command()});
	} catch (const strata::unsupported&) {
		overlay_refused = true;
	}
	check(overlay_refused, "the proposer's overlay refuses a pending command it cannot read");

	auto s = w.submit(l, [](const sp::view&) { return sg::prepared{newer_command(), false, std::nullopt}; });
	w.run_until(s, 20000);
	for (int i = 0; i < 20000; ++i) { w.step(); }
	check(!s->done || s->error || !(s->value && s->value->reply && s->value->reply->applied && s->value->reply->applied->result == strata::verdict::invalid),
		"no `invalid` answer reaches the proposer");
	check(!accepted(s), "the command is not accepted");

	for (auto& [id, x] : w.nodes) {
		const std::string who = "node " + std::to_string(id);
		if (!check(x->up() && x->open(), who + " is up")) { continue; }
		check(x->p->g->fenced() && unsupported_reason(x->p->g->fence_reason()), who + " fences naming the unsupported command: " + (x->p->g->fenced() ? x->p->g->fence_reason() : std::string("not fenced")));
		check(x->p->g->applied() == applied, who + " applied nothing past the entry: " + std::to_string(x->p->g->applied()) + " vs " + std::to_string(applied));
		check(records(x->p->g->strata()) == before, who + "'s records are unchanged");
	}

	// A restart with the same build: the entry is still there, unapplied, and fences again.
	for (auto& [id, x] : w.nodes) {
		if (x->up()) { w.shut(*x, false); }
	}
	for (auto& [id, x] : w.nodes) { w.boot(*x); }
	for (int i = 0; i < 40000; ++i) { w.step(); }
	for (auto& [id, x] : w.nodes) {
		const std::string who = "node " + std::to_string(id) + " after a restart";
		if (!check(x->up(), who + " is up")) { continue; }
		fl::io dir(x->dir_disk);
		check(!sg::marked_damaged(dir), who + " is not marked damaged");
		if (!x->open()) {
			check(unsupported_reason(what(x->p->opening->error)), who + "'s open refuses naming the unsupported command: " + what(x->p->opening->error));
			continue;
		}
		check(x->p->g->fenced() && unsupported_reason(x->p->g->fence_reason()), who + " fences again: " + (x->p->g->fenced() ? x->p->g->fence_reason() : std::string("not fenced")));
		check(x->p->g->applied() == applied, who + " applied nothing past the entry");
		check(records(x->p->g->strata()) == before, who + "'s records are unchanged");
	}
}

}  // namespace

int main(int argc, char** argv) {
	const std::uint64_t seed = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 1;
	fence(seed);
	if (failures) { std::printf("FAIL: %d checks\n", failures); }
	std::printf("root fence: %s\n", failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
