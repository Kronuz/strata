// Leave rows' costs (quest strata-leave-rows A6; docs/mechanisms/leave-rows.md, "Cost"): the bytes
// a row takes in a command and on disk after a commit, and the CPU time of each command's prepare
// and apply at the root's 1 MiB bound, on an index over faultfs (memory: no device time).
// `leave_rows_bench smoke` runs every phase small and asserts its counts; `leave_rows_bench`
// runs them at full size, each timed phase repeated, medians printed one per line.
#include "strata/placement/root.hh"

#include "faultlab/faultfs.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

namespace sp = strata::placement;
namespace sg = strata::group;
namespace cs = kronuz::consensus;
namespace fl = kronuz::faultlab;
using clock_type = std::chrono::steady_clock;

void require(bool ok, const char* what) {
	if (!ok) {
		std::fprintf(stderr, "FAIL: %s\n", what);
		std::exit(1);
	}
}
double since(clock_type::time_point t) { return std::chrono::duration<double, std::micro>(clock_type::now() - t).count(); }
double median(std::vector<double> v) {
	std::sort(v.begin(), v.end());
	return v[v.size() / 2];
}

const std::string path = "bench/leave/idx0";  // 16 bytes

struct root {
	fl::filesystem fs;
	fl::io io{fs};
	sp::index_type ix = make(io);
	sp::root app;
	std::uint64_t at = 0;
	static sp::index_type make(fl::io& io) {
		strata::basic_index_options<strata::document_layout> o;
		o.keyed = true;
		return sp::index_type::create(io, o, {'l', 'v', 'b'});
	}
	strata::verdict::outcome apply(const std::string& command) {
		++at;
		sp::index_type::transaction t;
		(void)app.transaction({}, sg::entry{at, 1, cs::EntryKind::Command, command}, t);
		return ix.apply(t, strata::files::position{at, 1}).result;
	}
	void run(const sg::prepared& p, const char* what) {
		require(!p.refused, what);
		require(apply(p.command) == strata::verdict::accepted, what);
	}
	void nodes(int n) {
		for (int i = 1; i <= n; ++i) {
			sp::node_record r;
			r.name = "n" + std::to_string(i);
			run(sp::add_node(sp::view(ix), r), "a node is added");
		}
	}
	// `rows` rows of `node`, groups 1.., written by raw commands of 4096 rows.
	void rows(sp::node_id node, std::size_t rows) {
		for (std::size_t g = 1; g <= rows;) {
			sp::command c;
			for (std::size_t k = 0; k < 4096 && g <= rows; ++k, ++g) {
				c.writes.push_back({sp::write::put, sp::leave_key(node, g), 0, sp::encode(sp::leave_record{sp::leave_kind::dropped, g, path})});
			}
			require(apply(sp::encode(c)) == strata::verdict::accepted, "rows are written");
		}
	}
};

void bytes_per_row() {
	const auto row = sp::encode(sp::leave_record{sp::leave_kind::dropped, 3, path});
	const sp::write put{sp::write::put, sp::leave_key(7, 9), 0, row}, erase{sp::write::erase, sp::leave_key(7, 9), 1, ""};
	std::printf("row key bytes: %zu\n", sp::leave_key(7, 9).size());
	std::printf("row value bytes (16-byte path): %zu\n", row.size());
	std::printf("row put in a command (16-byte path): %zu\n", sp::encoded_size(put));
	std::printf("row erase in a command (version < 128): %zu\n", sp::encoded_size(erase));
	std::printf("ack command bytes: %zu\n", sp::encode(sp::command{{erase}}).size());
	std::printf("note_removal command bytes (16-byte path): %zu\n", sp::encode(sp::command{{put}}).size());
	std::printf("longest path at a 1 MiB bound: %zu\n", sp::max_leave_path(1 << 20));
}

// Bytes on the (memory) device per row once committed: the used bytes of an index holding `n`
// rows less those of one holding none, both committed after a refresh.
void disk_per_row(std::size_t n) {
	const auto used = [](std::size_t rows) {
		root r;
		if (rows) { r.rows(1, rows); }
		r.ix.refresh();
		r.ix.commit();
		return r.fs.used();
	};
	const auto empty = used(0), full = used(n);
	require(full > empty, "rows take bytes");
	std::printf("disk bytes per row, %zu rows committed (16-byte path): %.2f\n", n, double(full - empty) / double(n));
}

// A delete at the 1 MiB bound: `shards` shards of `rf` members, every member a row.
void delete_at_bound(std::size_t shards, std::uint32_t rf, int reps) {
	std::vector<double> prep, apply;
	std::size_t rows = 0, bytes = 0;
	for (int i = 0; i < reps; ++i) {
		root r;
		r.nodes(int(rf) * 2);
		sp::namespace_record ns;
		r.run(sp::create_namespace(sp::view(r.ix), path, shards, rf, {1 << 20}, 0, &ns), "the namespace is created");
		sp::drop_memberships at;
		for (const auto& s : ns.shards) {
			auto& m = at[s.group];
			for (const auto& x : s.members) { m.members.push_back({s.group * 100 + x.node, x.node, cs::MemberRole::Voter}); }
		}
		std::string next;
		auto t = clock_type::now();
		const auto p = sp::delete_namespace(sp::view(r.ix), path, at, {1 << 20}, {}, &next);
		prep.push_back(since(t));
		require(!p.refused && next.empty(), "the delete is one command");
		t = clock_type::now();
		require(r.apply(p.command) == strata::verdict::accepted, "the delete applies");
		apply.push_back(since(t));
		rows = shards * rf;
		bytes = p.command.size();
	}
	std::printf("delete, %zu rows in one command of %zu bytes: prepare %.0f us, apply %.0f us (%.3f us per row)\n", rows, bytes, median(prep), median(apply), median(apply) / double(rows));
}

// A retire at the 1 MiB bound over a node with `rows` rows: its first command.
void retire_at_bound(std::size_t rows, int reps) {
	std::vector<double> prep, apply;
	std::size_t erased = 0, bytes = 0;
	for (int i = 0; i < reps; ++i) {
		root r;
		r.rows(5, rows);
		bool more = false;
		auto t = clock_type::now();
		const auto p = sp::retire_leaves(sp::view(r.ix), 5, {1 << 20}, &more);
		prep.push_back(since(t));
		require(!p.refused, "a retire command");
		erased = sp::decode_command(p.command).writes.size();
		bytes = p.command.size();
		t = clock_type::now();
		require(r.apply(p.command) == strata::verdict::accepted, "the retire applies");
		apply.push_back(since(t));
		require(more == (erased < rows), "more says whether rows remain");
	}
	std::printf("retire, %zu erases in one command of %zu bytes: prepare %.0f us, apply %.0f us (%.3f us per row)\n", erased, bytes, median(prep), median(apply), median(apply) / double(erased));
}

// Acks one at a time, and pages of a node's rows.
void acks_and_pages(std::size_t rows, std::size_t page) {
	root r;
	r.rows(5, rows);
	auto t = clock_type::now();
	std::size_t pages = 0, seen = 0;
	for (sp::group_id after = 0;;) {
		const auto p = sp::leaves(r.ix, 5, after, page, 1 << 20);
		++pages;
		seen += p.rows.size();
		after = p.next;
		if (p.complete) { break; }
	}
	const double paged = since(t);
	require(seen == rows, "the pages read every row once");
	const std::size_t acks = std::min<std::size_t>(rows, 10000);
	std::vector<double> prep, apply;
	for (sp::group_id g = 1; g <= acks; ++g) {
		t = clock_type::now();
		const auto p = sp::ack_leave(sp::view(r.ix), 5, g, g);
		prep.push_back(since(t));
		require(!p.refused, "an ack");
		t = clock_type::now();
		require(r.apply(p.command) == strata::verdict::accepted, "the ack applies");
		apply.push_back(since(t));
	}
	std::printf("range read, %zu rows in pages of %zu: %.1f us per page (%.3f us per row)\n", rows, page, paged / double(pages), paged / double(rows));
	std::printf("ack, %zu acks: prepare %.2f us, apply %.2f us (medians)\n", acks, median(prep), median(apply));
}

}  // namespace

int main(int argc, char** argv) {
	const bool smoke = argc > 1 && std::strcmp(argv[1], "smoke") == 0;
	const auto start = clock_type::now();
	bytes_per_row();
	disk_per_row(smoke ? 1000 : 100000);
	delete_at_bound(smoke ? 40 : 3500, 6, smoke ? 1 : 5);
	retire_at_bound(smoke ? 2000 : 60000, smoke ? 1 : 5);
	acks_and_pages(smoke ? 3000 : 60000, 1000);
	std::printf("leave rows bench%s: %.1f s\n", smoke ? " (smoke)" : "", since(start) / 1e6);
	return 0;
}
