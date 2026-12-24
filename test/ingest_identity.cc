// parallel-ingest A2 across versions: seeded entry streams (adds, replaces and deletes by key and by
// docid, repeated keys inside an entry and across entries, metadata, schema) over a keyed and a
// keyless index with a small buffer, so freezes fall mid-stream by bytes, map bytes and the docs
// cap, at one, two and three flush runs. Merges are off and no budget presses, so the files are a
// function of the stream (docs/design/parallel-ingest.md, "Why the index is the serial one"). It
// prints one line per stream: the verdicts with their docids and versions, and a hash of every
// file's name and bytes at each commit. test/digest_vs_ref.py BUILD REF STREAMS ingest_identity
// compares the lines with another commit's.
#include "faultlab/faultfs.h"
#include "strata/core/index.hh"

#include <cstdio>
#include <random>
#include <string>

namespace fl = kronuz::faultlab;

using namespace strata;
using kv_index = basic_index<document_layout>;
using operation = kv_index::operation;
using transaction = kv_index::transaction;

static int failures = 0;

static std::uint64_t fnv(std::uint64_t h, std::string_view s) {
	for (const char c : s) { h = (h ^ std::uint8_t(c)) * 1099511628211ull; }
	return h;
}

// Every file's name and bytes, in name order.
static std::uint64_t files_hash(const fl::filesystem& fs) {
	std::uint64_t h = 14695981039346656037ull;
	for (const std::string& name : fs.list()) {
		h = fnv(h, name);
		h = fnv(h, "\n");
		try {
			h = fnv(h, fs.view(name));
		} catch (const std::exception&) {}  // a directory
	}
	return h;
}

static std::string line(std::uint64_t seed, bool keyed, std::size_t runs) {
	std::mt19937_64 r(seed * 7 + runs);
	fl::filesystem fs;
	fl::io io(fs);
	kv_index::options o;
	o.keyed = keyed;
	o.identity_seed = seed + 1;
	o.buffer_share = 1024 + r() % 4096;
	o.buffered_docs_cap = 6 + r() % 20;
	o.flush_threads = runs;
	o.flush_min_docs = 2;
	std::array<char, 16> uuid{};
	for (std::size_t i = 0; i < 16; ++i) { uuid[i] = char('a' + (seed + i) % 26); }
	auto key = [&] { return keyed ? "Q" + std::to_string(r() % 24) : std::string(); };
	auto body = [&] { return "doc " + std::to_string(r() % 1000) + std::string(r() % 90, 'x'); };
	std::string out = std::to_string(seed) + (keyed ? " keyed " : " keyless ") + std::to_string(runs);
	std::uint64_t final_digest = 0;
	{
		auto ix = kv_index::create(io, o, uuid);
		for (int i = 0; i < 400; ++i) {
			const auto pick = r() % 100;
			if (pick < 6) {
				ix.commit();
				out += " c" + std::to_string(files_hash(fs) % 1000000007);
				continue;
			}
			if (pick < 8) {
				ix.refresh();
				continue;
			}
			transaction t;
			const std::string_view repeated = t.storage.copy(key());  // one key the entry may name twice
			for (std::size_t k = 1 + r() % 4; k-- > 0;) {
				operation op;
				switch (r() % 9) {
				case 0: op.type = operation::add; op.doc.key = t.storage.copy(key()); op.doc.stored = t.storage.copy(body()); break;
				case 1:
				case 2:
					if (keyed) {
						op.type = operation::replace_key;
						op.key = r() % 3 ? t.storage.copy(key()) : repeated;
						op.doc.key = op.key;
					} else {
						op.type = operation::replace_docid;
						op.docid = 1 + r() % 60;
					}
					op.doc.stored = t.storage.copy(body());
					break;
				case 3:
					if (keyed) {
						op.type = operation::delete_key;
						op.key = r() % 3 ? t.storage.copy(key()) : repeated;
					} else {
						op.type = operation::delete_docid;
						op.docid = 1 + r() % 60;
					}
					break;
				case 4: op.type = operation::delete_docid; op.docid = 1 + r() % 60; break;
				case 5:
					op.type = operation::replace_docid;
					op.docid = 1 + r() % 60;
					op.doc.key = t.storage.copy(key());
					op.doc.stored = t.storage.copy(body());
					break;
				case 6: op.type = operation::set_meta; op.meta_key = t.storage.copy("m" + std::to_string(r() % 5)); op.meta_value = t.storage.copy(std::to_string(r() % 1000)); break;
				case 7: op.type = operation::delete_meta; op.meta_key = t.storage.copy("m" + std::to_string(r() % 5)); break;
				default: op.type = operation::add; op.doc.stored = t.storage.copy(body()); break;
				}
				t.ops.push_back(std::move(op));
			}
			if (r() % 25 == 0) { t.set_schema = r() % 4; }
			const auto v = ix.apply(t, {});
			out += ' ';
			out += char('0' + int(v.result));
			for (std::size_t k = 0; k < v.docids.size(); ++k) { out += "." + std::to_string(v.docids[k]) + "v" + std::to_string(v.versions[k]); }
		}
		ix.commit();
		final_digest = ix.digest();
		out += " final=" + std::to_string(files_hash(fs) % 1000000007) + "/" + std::to_string(final_digest);
		ix.close();
	}
	const std::uint64_t reopened = kv_index::open(io, o).digest();
	if (reopened != final_digest) {
		std::fprintf(stderr, "FAIL: seed %llu: the reopened digest differs\n", (unsigned long long)seed);
		++failures;
	}
	return out;
}

int main(int argc, char** argv) {
	const std::uint64_t streams = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 40;
	for (std::uint64_t seed = 0; seed < streams; ++seed) {
		for (const bool keyed : {true, false}) {
			for (const std::size_t runs : {1, 2, 3}) { std::printf("%s\n", line(seed, keyed, runs).c_str()); }
		}
	}
	if (failures) { std::fprintf(stderr, "ingest_identity: %d reopens differ\n", failures); }
	return failures ? 1 : 0;
}
