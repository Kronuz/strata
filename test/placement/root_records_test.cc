// The root's record bytes (quest placement A1; contract strata:placement-records, pre-release
// bytes under D30): each record and a command against fixed fixtures, both ways; every strict
// prefix and a trailing byte refused; each decoder rule refused by a record that breaks it alone;
// keys and paths, with key order path order, nested paths distinct and a subtree one key range
// right after its path. The namespace record's attributes (quest strata-index-attributes A1, A2):
// round trip, records written before them, and every truncation and byte flip of one. Aliases
// (quest root-pin-aliases A1, A2): their commands both ways and as the fuzz corpus holds them, an
// alias cut short, past max_alias or of a family this build lacks refused, and node and alias
// commands applied, snapshotted and replayed to the same records.
#include "faultlab/faultfs.h"
#include "strata/placement/records.hh"
#include "strata/placement/root.hh"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include <sys/mman.h>

namespace {

namespace sp = strata::placement;
namespace sg = strata::group;
namespace fl = kronuz::faultlab;

int failures = 0;
bool check(bool ok, const std::string& what) {
	if (!ok && ++failures <= 40) { std::cerr << "FAIL: " << what << '\n'; }
	return ok;
}
std::string bytes(std::initializer_list<int> b) {
	std::string out;
	for (int x : b) { out.push_back(char(x)); }
	return out;
}
std::string hex(std::string_view s) {
	static const char* d = "0123456789abcdef";
	std::string out;
	for (unsigned char c : s) {
		out.push_back(d[c >> 4]);
		out.push_back(d[c & 15]);
	}
	return out;
}
// A key of `size` bytes, the alias tag then zeros, over a private anonymous mapping whose first
// page alone is written: the max_alias boundary checked without allocating 4 GiB.
class sparse_alias {
public:
	explicit sparse_alias(std::size_t size) : size_(size) {
		int flags = MAP_PRIVATE | MAP_ANON;
#ifdef MAP_NORESERVE
		flags |= MAP_NORESERVE;
#endif
		void* p = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, flags, -1, 0);
		if (p == MAP_FAILED) { return; }
		data_ = static_cast<char*>(p);
		data_[0] = sp::tag::alias;
	}
	~sparse_alias() {
		if (data_) { ::munmap(data_, size_); }
	}
	sparse_alias(const sparse_alias&) = delete;
	sparse_alias& operator=(const sparse_alias&) = delete;
	explicit operator bool() const { return data_ != nullptr; }
	std::string_view view() const { return {data_, size_}; }

private:
	char* data_ = nullptr;
	std::size_t size_;
};
template <class F>
bool refuses(F decode, std::string_view in) {
	try {
		decode(in);
	} catch (const sp::corrupt_record&) {
		return true;
	} catch (const std::exception& e) {
		std::cerr << "  (threw " << e.what() << ", not corrupt_record)\n";
		return false;
	}
	return false;
}

// A format, write kind or key family this build lacks: unsupported_record, never corrupt (F8).
template <class F>
bool unsupported(F decode, std::string_view in) {
	try {
		decode(in);
	} catch (const sp::unsupported_record&) {
		return true;
	} catch (const std::exception& e) {
		std::cerr << "  (threw " << e.what() << ", not unsupported_record)\n";
		return false;
	}
	return false;
}

// A fixture: the value, its bytes, and the decoder that reads them.
template <class R, class D>
void fixture(const char* name, const R& value, const std::string& expected, D decode) {
	const auto got = sp::encode(value);
	check(got == expected, std::string(name) + " encodes to its fixture: " + hex(got) + " vs " + hex(expected));
	try {
		check(decode(expected) == value, std::string(name) + " decodes from its fixture");
	} catch (const std::exception& e) {
		check(false, std::string(name) + " decodes: " + e.what());
	}
	for (std::size_t n = 0; n < expected.size(); ++n) { check(refuses(decode, expected.substr(0, n)), std::string(name) + " refuses its first " + std::to_string(n) + " bytes"); }
	check(refuses(decode, expected + '\0'), std::string(name) + " refuses a trailing byte");
}

const std::string key5_l = bytes({'L', 0, 0, 0, 0, 0, 0, 0, 5});
const std::string key5_n = bytes({'N', 0, 0, 0, 0, 0, 0, 0, 5});

void fixtures() {
	fixture("directory", sp::directory_record{3, "ab"}, bytes({1, 3, 2, 'a', 'b'}), sp::decode_directory);
	fixture("groups", sp::groups_record{300}, bytes({1, 0xac, 0x02}), sp::decode_groups);
	sp::node_record n{"n1", {"10.0.0.1:9880"}, "\xaa\xbb", sp::node_state::leaving, 7, ""};
	fixture("node", n, bytes({1, 2, 'n', '1', 1, 13, '1', '0', '.', '0', '.', '0', '.', '1', ':', '9', '8', '8', '0', 2, 0xaa, 0xbb, 1, 7, 0}), sp::decode_node);
	fixture("load", sp::load_record{5, 2}, bytes({1, 5, 2}), sp::decode_load);
	sp::namespace_record ns{3, 2, {{9, 1, {{4, sp::role::voter}, {2, sp::role::voter}, {7, sp::role::witness}}}}};
	fixture("namespace", ns, bytes({1, 3, 2, 1, 9, 1, 3, 4, 0, 2, 0, 7, 2}), sp::decode_namespace);
	auto with = ns;
	with.attributes = std::string("{\"f\":\0\xff}", 8);
	fixture("namespace with attributes", with, bytes({2, 3, 2, 1, 9, 1, 3, 4, 0, 2, 0, 7, 2, 8, '{', '"', 'f', '"', ':', 0, 0xff, '}'}), sp::decode_namespace);
	sp::command c{{{sp::write::put, sp::load_key(5), std::nullopt, sp::encode(sp::load_record{1, 0})}, {sp::write::erase, sp::node_key(5), 3, ""}}};
	std::string cb = bytes({1, 2, 1, 9});
	cb += key5_l + bytes({0, 3, 1, 1, 0, 2, 9}) + key5_n + bytes({1, 3});
	fixture("command", c, cb, sp::decode_command);
	check(sp::node_key(258) == bytes({'N', 0, 0, 0, 0, 0, 0, 1, 2}) && sp::load_key(5) == key5_l, "node and load keys are the tag and the id big-endian");
	check(sp::directory_key() == "D" && sp::groups_key() == "G" && sp::namespace_key("twitter/user") == std::string("Ptwitter\0user", 13), "the directory, counter and namespace keys");
	fixture("leave", sp::leave_record{sp::leave_kind::removed, 300, "a/b"}, bytes({1, 1, 0xac, 0x02, 3, 'a', '/', 'b'}), sp::decode_leave);
	fixture("dropped leave", sp::leave_record{sp::leave_kind::dropped, 1, "x"}, bytes({1, 0, 1, 1, 'x'}), sp::decode_leave);
	const auto lk = bytes({'V', 0, 0, 0, 0, 0, 0, 1, 2, 0, 0, 0, 0, 0, 0, 0, 9});
	check(sp::leave_key(258, 9) == lk, "a leave key is the tag, the node and the group, big-endian");
	check(sp::leave_of(lk) == std::optional<std::pair<sp::node_id, sp::group_id>>({258, 9}), "leave_of reads a key back");
	check(!sp::leave_of(sp::leave_key(258, 9).substr(0, 16)) && !sp::leave_of(sp::leave_key(258, 9) + '\0') && !sp::leave_of(bytes({'V', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 9})) &&
			  !sp::leave_of(bytes({'V', 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0})) && !sp::leave_of(sp::node_key(258) + std::string(8, '\1')),
		"leave_of refuses another length, node 0, group 0 and another tag");
	check(sp::leaves_begin(258) <= sp::leave_key(258, 1) && sp::leave_key(258, ~0ull) < sp::leaves_end(258) && sp::leaves_end(258) == sp::leaves_begin(259), "a node's rows are [leaves_begin, leaves_end)");
	check(sp::leaves_end(~0ull) == "W" && sp::leave_key(~0ull, ~0ull) < sp::leaves_end(~0ull), "the largest node's range ends at the next tag");
	check(sp::leave_key(258, 9) < sp::leaves_after(258, 9) && sp::leaves_after(258, 9) < sp::leave_key(258, 10), "leaves_after is the first key past a row");
	check(sp::valid_record(lk, sp::encode(sp::leave_record{})) == false && sp::valid_record(lk, sp::encode(sp::leave_record{sp::leave_kind::dropped, 1, "a"})), "a leave key takes a leave record");
	fixture("alias", sp::alias_record{300}, bytes({1, 0xac, 0x02}), sp::decode_alias);
	check(sp::alias_key("pk") == "Apk" && sp::alias_of("Apk") == std::optional<std::string_view>("pk"), "an alias key is the tag and the application's bytes");
	check(!sp::alias_of("A") && !sp::alias_of(sp::node_key(1)), "alias_of refuses an empty alias and another tag");
	check(sp::aliases_begin() <= sp::alias_key(std::string(1, '\0')) && sp::alias_key(std::string(1 << 16, '\xff')) < sp::aliases_end(), "every alias is in [aliases_begin, aliases_end)");
	check(sp::valid_record(sp::alias_key("n"), sp::encode(sp::alias_record{7})) && !sp::valid_record(sp::alias_key("n"), sp::encode(sp::load_record{})), "an alias key takes an alias record");
	sp::command ac{{{sp::write::put, sp::alias_key("pk"), 0, sp::encode(sp::alias_record{7})}, {sp::write::erase, sp::alias_key("n"), 2, ""}}};
	fixture("alias command", ac, bytes({1, 2, 1, 3, 'A', 'p', 'k', 1, 0, 2, 1, 7, 2, 2, 'A', 'n', 1, 2}), sp::decode_command);
}

// A seed of root_fuzz.cc's corpus, in the directory `root_records_test CORPUS` names: its first
// byte picks the decoder.
std::filesystem::path corpus_dir;
std::string seed(const char* name) {
	std::ifstream in(corpus_dir / name, std::ios::binary);
	check(bool(in), "corpus seed " + (corpus_dir / name).string() + " opens");
	return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// The alias seeds decode to the commands they name, and encode back to their bytes.
void alias_corpus() {
	const std::pair<const char*, sp::command> seeds[] = {
		{"command-put-alias", sp::command{{{sp::write::put, sp::alias_key("pk"), std::nullopt, sp::encode(sp::alias_record{7})}}}},
		{"command-erase-alias", sp::command{{{sp::write::erase, sp::alias_key("n"), std::nullopt, ""}}}},
	};
	for (const auto& [name, c] : seeds) {
		const auto in = seed(name);
		if (!check(in.size() > 1 && static_cast<unsigned char>(in[0]) % 8 == 5, std::string(name) + " is a command seed")) { continue; }
		try {
			check(sp::decode_command(in.substr(1)) == c, std::string(name) + " decodes to its command");
		} catch (const std::exception& e) {
			check(false, std::string(name) + " decodes: " + e.what());
		}
		check(sp::encode(c) == in.substr(1), std::string(name) + " is its command's bytes: " + hex(in.substr(1)) + " vs " + hex(sp::encode(c)));
	}
}

// A1: attributes round trip, whatever their bytes and size, and a record written before them
// (format 1, its bytes ending after the shards) reads with empty attributes.
void attributes() {
	const sp::namespace_record base{2, 5, {{3, 2, {{1, sp::role::voter}, {2, sp::role::voter}}}, {4, 1, {{2, sp::role::voter}, {1, sp::role::learner}}}}};
	std::vector<std::string> values = {"x", std::string(1, '\0'), std::string("\0\x01\x80\xff", 4), std::string(127, 'a'), std::string(128, 'b'), std::string(300'000, '\xfe')};
	std::string all;
	for (int c = 0; c < 256; ++c) { all.push_back(char(c)); }
	values.push_back(all);
	for (const auto& a : values) {
		auto r = base;
		r.attributes = a;
		const auto e = sp::encode(r);
		check(std::uint8_t(e[0]) == sp::namespace_attributes_format, "a record with attributes is format 2");
		try {
			const auto d = sp::decode_namespace(e);
			check(d == r && d.attributes == a, "attributes of " + std::to_string(a.size()) + " bytes round trip");
			check(sp::encode(d) == e, "attributes of " + std::to_string(a.size()) + " bytes re-encode to the same bytes");
		} catch (const std::exception& x) {
			check(false, std::string("attributes decode: ") + x.what());
		}
		check(sp::valid_record(sp::namespace_key("a/b"), e), "the root stores a record with attributes");
	}
	// The bytes a record had before attributes: format 1, the shards last.
	const auto old = bytes({1, 2, 5, 2, 3, 2, 2, 1, 0, 2, 0, 4, 1, 2, 2, 0, 1, 1});
	try {
		const auto d = sp::decode_namespace(old);
		check(d == base && d.attributes.empty(), "a record written before attributes reads with empty attributes");
	} catch (const std::exception& x) {
		check(false, std::string("a record written before attributes decodes: ") + x.what());
	}
	check(sp::encode(base) == old, "a record without attributes keeps those bytes");
	const auto nsd = [](std::string_view s) { return sp::decode_namespace(s); };
	auto empty2 = old;
	empty2[0] = char(sp::namespace_attributes_format);
	check(refuses(nsd, empty2), "format 2 without its attributes");
	check(refuses(nsd, empty2 + '\0'), "format 2 with empty attributes: a second encoding of format 1");
	check(refuses(nsd, old + bytes({1, 'x'})), "format 1 with attributes after its shards");
	auto f3 = old;
	f3[0] = 3;
	check(unsupported(nsd, f3 + bytes({1, 'x'})), "a namespace format past 2");
	check(refuses(nsd, empty2 + bytes({5, 'a', 'b'})), "attributes past the record's end");
}

// A2: every truncation of a record with attributes is refused, and every byte of it replaced by
// each other value is refused or decodes to a record that encodes to those same bytes; never a
// read past the input (the job runs this under ASan).
void attributes_corruption() {
	sp::namespace_record r{3, 7, {{5, 2, {{9, sp::role::voter}, {300, sp::role::voter}, {4, sp::role::witness}}}, {6, 1, {{300, sp::role::voter}}}}};
	r.attributes = std::string("{\"schema\":{\"id\":\"keyword\"}}\0\x80\xff", 30);
	const auto good = sp::encode(r);
	const auto nsd = [](std::string_view s) { return sp::decode_namespace(s); };
	std::size_t truncations = 0, flips = 0, refused = 0, decoded = 0;
	for (std::size_t n = 0; n < good.size(); ++n) {
		// A copy of exactly n bytes, so ASan sees a read past it.
		const std::unique_ptr<char[]> cut(new char[n ? n : 1]);
		std::copy_n(good.data(), n, cut.get());
		check(refuses(nsd, std::string_view(cut.get(), n)), "refuses its first " + std::to_string(n) + " of " + std::to_string(good.size()) + " bytes");
		++truncations;
	}
	for (std::size_t i = 0; i < good.size(); ++i) {
		for (int x = 1; x < 256; ++x) {
			const std::unique_ptr<char[]> buf(new char[good.size()]);
			std::copy_n(good.data(), good.size(), buf.get());
			buf[i] = char(static_cast<unsigned char>(buf[i]) ^ x);
			const std::string_view in(buf.get(), good.size());
			++flips;
			try {
				const auto d = sp::decode_namespace(in);
				++decoded;
				check(sp::encode(d) == in, "byte " + std::to_string(i) + " xor " + std::to_string(x) + " decodes to a record with other bytes");
			} catch (const sp::corrupt_record&) {
				++refused;
			} catch (const sp::unsupported_record&) {
				check(i == 0, "byte " + std::to_string(i) + " xor " + std::to_string(x) + " is unsupported: only the format byte may be");
				++refused;
			} catch (const std::exception& e) {
				check(false, "byte " + std::to_string(i) + " xor " + std::to_string(x) + " threw " + e.what() + ", not corrupt_record");
			}
		}
	}
	check(truncations == good.size() && flips == good.size() * 255 && refused > 0, "every truncation and flip ran");
	std::printf("attributes corruption: %zu-byte record, %zu truncations refused, %zu flips: %zu refused, %zu decoded to their own bytes\n", good.size(), truncations, flips, refused, decoded);
}

// Each rule refused by a record that breaks it alone.
void rules() {
	const auto dir = [](std::string_view s) { return sp::decode_directory(s); };
	const auto grp = [](std::string_view s) { return sp::decode_groups(s); };
	const auto node = [](std::string_view s) { return sp::decode_node(s); };
	const auto load = [](std::string_view s) { return sp::decode_load(s); };
	const auto nsd = [](std::string_view s) { return sp::decode_namespace(s); };
	const auto cmd = [](std::string_view s) { return sp::decode_command(s); };
	check(refuses(dir, sp::encode(sp::directory_record{0, ""})), "next node 0");
	check(refuses(grp, sp::encode(sp::groups_record{0})), "next group 0");
	check(unsupported(dir, bytes({2, 3, 0})), "an unknown format");
	check(refuses(dir, bytes({1, 0x83, 0x00, 0})), "an overlong integer");
	check(refuses(dir, bytes({1, 0x83, 0x80, 0x00, 0})), "an overlong integer of three bytes");
	// The fuzzer's crash input: an overlong node id re-encodes to other bytes.
	check(refuses(nsd, bytes({1, 3, 2, 1, 9, 1, 3, 4, 0, 0xfa, 0, 0, 3, 2})), "an overlong node id");
	check(refuses(grp, bytes({1, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02})), "an integer past 64 bits");
	check(refuses(node, sp::encode(sp::node_record{"", {}, "", sp::node_state::active, 0, ""})), "an empty name");
	check(refuses(node, sp::encode(sp::node_record{"n", {""}, "", sp::node_state::active, 0, ""})), "an empty address");
	check(refuses(node, bytes({1, 1, 'n', 0, 0, 3, 0, 0})), "an unknown node state");
	check(refuses(node, bytes({1, 1, 'n', 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x40, 0, 0, 0, 0})), "an address count of 2^62, past the bytes left, refused before any allocation");
	check(refuses(load, sp::encode(sp::load_record{1, 2})), "more leaderships than groups");
	const auto ns = [](std::uint32_t rf, std::vector<sp::shard> shards) { return sp::encode(sp::namespace_record{rf, 0, std::move(shards)}); };
	const sp::member v1{1, sp::role::voter}, v2{2, sp::role::voter}, l2{2, sp::role::learner};
	check(!refuses(nsd, ns(1, {{1, 1, {v1}}})), "a lone-voter shard is a record");
	check(refuses(nsd, ns(0, {{1, 1, {v1}}})), "rf 0");
	check(refuses(nsd, ns(1, {})), "no shards");
	check(refuses(nsd, ns(1, {{0, 1, {v1}}})), "group id 0");
	check(refuses(nsd, ns(1, {{1, 1, {v1}}, {1, 1, {v2}}})), "a group id twice");
	check(refuses(nsd, ns(1, {{1, 0, {v1}}})), "incarnation 0");
	check(refuses(nsd, ns(1, {{1, 1, {}}})), "a shard without members");
	check(refuses(nsd, ns(1, {{1, 1, {{0, sp::role::voter}}}})), "node 0");
	check(refuses(nsd, ns(2, {{1, 1, {v1, {1, sp::role::learner}}}})), "a node twice in a shard");
	check(refuses(nsd, ns(2, {{1, 1, {l2, v1}}})), "a preferred leader that is not a voter");
	check(refuses(nsd, bytes({1, 1, 0, 1, 1, 1, 1, 1, 3})), "an unknown role");
	check(refuses(nsd, bytes({1, 1, 0, 0xe8, 0x07, 1, 1, 1, 1, 0})), "a shard count past the bytes left");
	check(refuses(nsd, bytes({1, 1, 0, 1, 1, 1, 0xe8, 0x07, 1, 0})), "a member count past the bytes left");
	check(refuses(nsd, bytes({1, 0xff, 0xff, 0xff, 0xff, 0x1f, 0, 1, 1, 1, 1, 1, 0})), "an rf past 32 bits");

	// Commands.
	const auto put = [](std::string key, std::string value) { return sp::write{sp::write::put, std::move(key), std::nullopt, std::move(value)}; };
	const auto erase = [](std::string key) { return sp::write{sp::write::erase, std::move(key), 0, ""}; };
	const auto load0 = sp::encode(sp::load_record{});
	check(!refuses(cmd, sp::encode(sp::command{{put(sp::load_key(1), load0), erase(sp::namespace_key("a"))}})), "a put and an erase are a command");
	check(refuses(cmd, bytes({1, 0})), "a command without writes");
	check(unsupported(cmd, bytes({2, 1, 2, 2, 'P', 'a', 0})), "an unknown command format");
	check(unsupported(cmd, bytes({1, 1, 3, 2, 'P', 'a', 0})), "an unknown write kind");
	check(refuses(cmd, bytes({1, 1, 2, 2, 'P', 'a', 2})), "an unknown expectation flag");
	check(refuses(cmd, sp::encode(sp::command{{erase(sp::namespace_key("a")), erase(sp::namespace_key("a"))}})), "a key twice");
	check(refuses(cmd, sp::encode(sp::command{{erase(sp::directory_key())}})), "an erase of the directory");
	check(refuses(cmd, sp::encode(sp::command{{erase(sp::groups_key())}})), "an erase of the group counter");
	check(refuses(cmd, sp::encode(sp::command{{put(sp::node_key(1), load0)}})), "a put whose value its key does not accept");
	check(unsupported(cmd, sp::encode(sp::command{{put("X", load0)}})), "a put of an unknown key");
	check(refuses(cmd, sp::encode(sp::command{{erase(std::string("N\0\0\0\0\0\0\0\0", 9))}})), "node id 0 is no key");
	check(refuses(cmd, sp::encode(sp::command{{erase("Nabc")}})), "a node key of the wrong length");
	check(refuses(cmd, sp::encode(sp::command{{erase("Pa//b")}})), "a namespace key of an invalid path");
	check(!refuses(cmd, sp::encode(sp::command{{erase(sp::leave_key(1, 2))}})), "a leave row may be erased");
	check(!refuses(cmd, sp::encode(sp::command{{put(sp::leave_key(1, 2), sp::encode(sp::leave_record{sp::leave_kind::dropped, 4, "a"}))}})), "a leave row may be put");
	check(refuses(cmd, sp::encode(sp::command{{put(sp::leave_key(1, 2), load0)}})), "a leave key refuses another record");
	check(!refuses(cmd, sp::encode(sp::command{{put(sp::alias_key("p1"), sp::encode(sp::alias_record{1})), erase(sp::alias_key("n1"))}})), "an alias may be put and erased");
	check(refuses(cmd, sp::encode(sp::command{{put(sp::alias_key("p1"), load0)}})), "an alias key refuses another record");
	check(refuses(cmd, sp::encode(sp::command{{erase("A")}})), "an empty alias is no key");
	check(refuses(cmd, sp::encode(sp::command{{put("A", sp::encode(sp::alias_record{1}))}})), "an empty alias takes no record");
	check(refuses(cmd, bytes({1, 1, 2, 4, 'A', 'p', 'k'})), "an alias key cut short of its length");
	check(refuses(cmd, bytes({1, 1, 1, 3, 'A', 'p', 'k', 0, 2, 1})), "an alias record cut short of its length");
	const auto alias1 = sp::encode(sp::alias_record{1});
	// The max_alias boundary, on keys never materialized: the decoder's own checks, valid_record
	// for a put and alias_of for an erase, over keys of max_term_bytes and one byte more.
	check(1 + sp::max_alias == strata::format::max_term_bytes, "the longest alias key is the term limit");
	const sparse_alias longest(1 + sp::max_alias), past(2 + sp::max_alias);
	if (check(longest && past, "the boundary keys map")) {
		const auto lk = longest.view(), pk = past.view();
		const auto a = sp::alias_of(lk);
		check(sp::known_family(lk) && sp::known_family(pk), "both boundary keys are of the alias family");
		check(a && a->data() == lk.data() + 1 && a->size() == sp::max_alias, "alias_of keeps an alias of max_alias bytes (an erase)");
		check(sp::valid_record(lk, alias1), "an alias of max_alias bytes takes its record (a put)");
		check(!sp::alias_of(pk), "alias_of refuses an alias past max_alias (an erase)");
		check(!sp::valid_record(pk, alias1), "an alias past max_alias takes no record (a put)");
	}
	// Every first byte but the eight families is a later release's: unsupported, put or erase.
	std::size_t unknown = 0;
	for (int b = 0; b < 256; ++b) {
		const std::string key = std::string(1, char(b)) + "k";
		if (sp::known_family(key)) { continue; }
		++unknown;
		check(unsupported(cmd, sp::encode(sp::command{{put(key, alias1)}})) && unsupported(cmd, sp::encode(sp::command{{erase(key)}})), "family byte " + std::to_string(b) + " is unsupported");
	}
	check(unknown == 248 && sp::known_family("A") && !sp::known_family(sp::aliases_end()), "248 family bytes are unknown, A is known, B is not");

	// Alias records.
	const auto al = [](std::string_view s) { return sp::decode_alias(s); };
	check(refuses(al, bytes({1, 0})), "an alias of node 0");
	check(refuses(al, bytes({1, 1, 0})), "an alias with trailing bytes");
	check(refuses(al, bytes({1})), "an alias without its node");
	check(unsupported(al, bytes({2, 1})), "an alias of an unknown format");

	// Leave records.
	const auto lv = [](std::string_view s) { return sp::decode_leave(s); };
	check(refuses(lv, bytes({1, 2, 1, 1, 'a'})), "an unknown leave kind");
	check(refuses(lv, bytes({1, 0, 0, 1, 'a'})), "incarnation 0");
	check(refuses(lv, bytes({1, 0, 1, 0})), "an empty path");
	check(refuses(lv, bytes({1, 0, 1, 2, 'a', '/'})), "an invalid path");
	check(refuses(lv, bytes({1, 0, 1, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x40})), "a path length past the bytes left");
	check(unsupported(lv, bytes({2, 0, 1, 1, 'a'})), "an unknown leave format");

	// encoded_size counts what encode writes; a path of max_leave_path fits one row's command.
	std::mt19937_64 rng(11);
	for (int i = 0; i < 300; ++i) {
		sp::command c;
		for (std::size_t n = 1 + rng() % 5; n; --n) {
			sp::write w{rng() % 2 ? sp::write::put : sp::write::erase, std::string(1 + rng() % 300, 'k'), std::nullopt, ""};
			if (rng() % 2) { w.expected = rng() >> (rng() % 64); }
			if (w.kind == sp::write::put) { w.value = std::string(rng() % 20000, 'v'); }
			c.writes.push_back(std::move(w));
		}
		if (!check(sp::encoded_size(c) == sp::encode(c).size(), "encoded_size equals encode's bytes")) { break; }
	}
	for (std::size_t bound : {std::size_t(200), std::size_t(4096), std::size_t(1) << 20}) {
		const sp::leave_record widest{sp::leave_kind::removed, ~0ull, std::string(sp::max_leave_path(bound), 'p')};
		const sp::command one{{sp::write{sp::write::put, sp::leave_key(~0ull, ~0ull), ~0ull, sp::encode(widest)}}};
		check(sp::encode(one).size() <= bound, "a row of the longest path fits a command of " + std::to_string(bound) + " bytes");
		check(sp::max_leave_path(bound) + sp::leave_overhead == bound, "the longest path leaves the row's fixed bytes");
	}
	check(sp::max_leave_path(sp::leave_overhead) == 0 && sp::max_leave_path(0) == 0, "a bound below the fixed bytes holds no path");
}

// A2: node and alias commands as an application writes them (each alias in the command that
// changes the record it names), applied on a live root; the log replayed from empty, and from a
// snapshot (the index committed and opened again, the root's state through its own encoding)
// taken partway with the rest replayed after it: every replica holds the same records.
using digest = std::map<std::string, std::pair<std::uint64_t, std::string>>;

struct replica {
	fl::filesystem fs;
	fl::io io{fs};
	sp::root app;
	sp::root::state state;
	std::optional<sp::index_type> ix;
	std::uint64_t at = 0;

	static strata::basic_index_options<strata::document_layout> options() {
		strata::basic_index_options<strata::document_layout> o;
		o.keyed = true;
		return o;
	}
	replica() { ix.emplace(sp::index_type::create(io, options(), {'a', 'l', 's'})); }
	bool apply(const std::string& command) {
		++at;
		const sg::entry e{at, 1, kronuz::consensus::EntryKind::Command, command};
		sp::index_type::transaction t;
		const bool writes = app.transaction(state, e, t);
		app.advance(state, e);
		return writes && ix->apply(t, strata::files::position{at, 1}).result == strata::verdict::accepted;
	}
	// The bundle's two halves, the index's commit and the state's bytes, and a start from them.
	void snapshot() {
		ix->commit();
		const auto bytes = app.encode(state);
		ix.reset();
		ix.emplace(sp::index_type::open(io, options()));
		state = app.decode(bytes);
	}
	digest records() {
		digest out;
		ix->scan("", [&](std::string_view k, std::string_view v, std::uint64_t version) { out[std::string(k)] = {version, std::string(v)}; });
		return out;
	}
};

sp::node_record named(std::string name, std::string pin) {
	sp::node_record n;
	n.name = std::move(name);
	n.addresses = {n.name + ":9880"};
	n.pin = std::move(pin);
	return n;
}

// The application's alias writes, conditioned on the versions the view reads.
sp::write put_alias(const sp::view& v, const std::string& a, sp::node_id id) {
	const auto cur = v.get(sp::alias_key(a));
	return {sp::write::put, sp::alias_key(a), cur ? cur->version : 0, sp::encode(sp::alias_record{id})};
}
sp::write erase_alias(const sp::view& v, const std::string& a) {
	const auto cur = v.get(sp::alias_key(a));
	check(cur.has_value(), "alias " + a + " is there to erase");
	return {sp::write::erase, sp::alias_key(a), cur ? cur->version : 0, ""};
}
std::string with(const sg::prepared& p, std::vector<sp::write> aliases) {
	if (!check(!p.refused, "the node command is prepared")) { return {}; }
	auto c = sp::decode_command(p.command);
	for (auto& w : aliases) { c.writes.push_back(std::move(w)); }
	return sp::encode(c);
}

void aliases_replayed() {
	replica live;
	std::vector<std::string> log;
	const auto run = [&](const std::string& c, const std::string& what) {
		log.push_back(c);
		check(live.apply(c), what + " applies");
	};
	sp::node_id ids[3] = {};
	const char* names[3] = {"node-a", "node-b", "node-c"};
	const char* pins[3] = {"pa1", "pb1", "pc1"};
	for (int i = 0; i < 3; ++i) {
		const sp::view v(*live.ix);
		auto p = sp::add_node(v, named(names[i], pins[i]), &ids[i]);
		run(with(p, {put_alias(v, std::string("k") + pins[i], ids[i]), put_alias(v, std::string("n") + names[i], ids[i])}), std::string("adding ") + names[i]);
	}
	const std::size_t snapshot_at = log.size();
	{  // node-b renamed: its name alias moves
		const sp::view v(*live.ix);
		run(with(sp::update_node(v, ids[1], named("node-b2", "pb1")), {erase_alias(v, "nnode-b"), put_alias(v, "nnode-b2", ids[1])}), "renaming node-b");
	}
	{  // node-a's certificate renewed: its pin alias moves
		const sp::view v(*live.ix);
		run(with(sp::update_node(v, ids[0], named("node-a", "pa2")), {erase_alias(v, "kpa1"), put_alias(v, "kpa2", ids[0])}), "renewing node-a's pin");
	}
	{  // node-c removed with its aliases
		const sp::view v(*live.ix);
		run(with(sp::remove_node(v, ids[2]), {erase_alias(v, "kpc1"), erase_alias(v, "nnode-c")}), "removing node-c");
	}
	{  // an alias re-pointed on the version it read: version 2
		const sp::view v(*live.ix);
		run(sp::encode(sp::command{{put_alias(v, "nnode-a", ids[1]), put_alias(v, "nnode-b2", ids[0])}}), "swapping two aliases");
	}

	const auto expect = live.records();
	const auto values = [&](replica& r, const std::string& who) {
		const sp::view v(*r.ix);
		const auto is = [&](const char* a, sp::node_id id, std::uint64_t version) {
			const auto got = v.alias(a);
			return got && got->record.node == id && got->version == version;
		};
		check(is("kpa2", ids[0], 1) && is("kpb1", ids[1], 1) && is("nnode-a", ids[1], 2) && is("nnode-b2", ids[0], 2), who + ": every alias names its node at its version");
		check(!v.alias("kpa1") && !v.alias("nnode-b") && !v.alias("kpc1") && !v.alias("nnode-c"), who + ": moved and removed aliases are gone");
		const auto b = v.node(ids[1]), a = v.node(ids[0]);
		check(b && b->record.name == "node-b2" && a && a->record.pin == "pa2" && !v.node(ids[2]), who + ": the node records the aliases follow");
		std::size_t n = 0;
		for (const auto& [k, x] : r.records()) { n += k >= sp::aliases_begin() && k < sp::aliases_end(); }
		check(n == 4, who + ": four aliases, " + std::to_string(n) + " held");
	};
	values(live, "live");

	replica empty;
	for (const auto& c : log) { check(empty.apply(c), "a replay from empty applies"); }
	check(empty.records() == expect, "a replay from empty holds the live records");
	values(empty, "replay from empty");

	replica partway;
	for (std::size_t i = 0; i < snapshot_at; ++i) { check(partway.apply(log[i]), "the log before the snapshot applies"); }
	partway.snapshot();
	for (std::size_t i = snapshot_at; i < log.size(); ++i) { check(partway.apply(log[i]), "the log past the snapshot applies"); }
	check(partway.records() == expect, "a snapshot partway and the rest replayed hold the live records");
	values(partway, "snapshot partway");

	live.snapshot();
	check(live.records() == expect, "a snapshot of the whole log holds its records");
	values(live, "snapshot at the end");
	std::printf("aliases replayed: %zu commands, %zu records, snapshot after %zu\n", log.size(), expect.size(), snapshot_at);
}

void paths() {
	for (std::string p : {"a", "twitter", "twitter/user", ".x", "a/.b/c", "a-b", "\xc3\xa9t\xc3\xa9"}) { check(sp::valid_path(p), "valid path " + p); }
	for (const std::string& p : std::vector<std::string>{"", "/", "/a", "a/", "a//b", std::string("a\0b", 3)}) { check(!sp::valid_path(p), "invalid path " + hex(p)); }
	check(sp::max_path == strata::format::max_term_bytes - 1, "a path is strata's key limit less the tag");
	// Key order is path order, name by name: a path's subtree sorts right after it.
	const std::vector<std::string> sorted = {"twitte", "twitter", "twitter/user", "twitter/user/a", "twitter-x", "twitter0"};
	for (std::size_t i = 1; i < sorted.size(); ++i) { check(sp::namespace_key(sorted[i - 1]) < sp::namespace_key(sorted[i]), sorted[i - 1] + " sorts before " + sorted[i]); }
	check(sp::namespace_key("twitter/user") == std::string("Ptwitter\0user", 13), "a key stores each / as byte 0");
	check(sp::namespace_key("twitter") != sp::namespace_key("twitter/user"), "nested paths are distinct keys");
	check(sp::subtree_begin("twitter") == std::string("Ptwitter\0", 9) && sp::subtree_end("twitter") == std::string("Ptwitter\1", 9), "a subtree is [key \\0, key \\1)");
	check(sp::path_of(sp::namespace_key("twitter/user")) == std::optional<std::string>("twitter/user"), "path_of reads a key back");
	check(!sp::path_of("Pa/b") && !sp::path_of(std::string("Pa\0\0b", 5)) && !sp::path_of(sp::node_key(1)), "path_of refuses a raw /, an empty name and other keys");
	check(sp::namespaces_begin() <= sp::namespace_key("\x01") && sp::namespace_key("\xff\xff") < sp::namespaces_end(), "every namespace key is in the namespace range");
	// Over random paths: key order equals path order, and a subtree's range holds exactly its
	// descendants, right after the path's own key.
	const auto names = [](const std::string& p) {
		std::vector<std::string> out(1);
		for (char c : p) {
			if (c == '/') {
				out.emplace_back();
			} else {
				out.back().push_back(c);
			}
		}
		return out;
	};
	std::mt19937_64 rng(7);
	const std::string alphabet = std::string("ab-./0z\x01\x7f\xff", 10);
	std::vector<std::string> ps;
	while (ps.size() < 400) {
		std::string p;
		for (std::size_t n = 1 + rng() % 7; n; --n) { p.push_back(alphabet[rng() % alphabet.size()]); }
		if (sp::valid_path(p)) { ps.push_back(p); }
	}
	std::size_t inside = 0;
	for (const auto& p : ps) {
		const auto lo = sp::subtree_begin(p), hi = sp::subtree_end(p), own = sp::namespace_key(p);
		check(sp::path_of(own) == p, "path_of reads " + hex(p) + " back");
		for (const auto& q : ps) {
			const auto k = sp::namespace_key(q);
			const auto np = names(p), nq = names(q);
			const bool path_less = std::lexicographical_compare(np.begin(), np.end(), nq.begin(), nq.end(), [](const std::string& x, const std::string& y) {
				return std::lexicographical_compare(x.begin(), x.end(), y.begin(), y.end(), [](char c, char d) { return static_cast<unsigned char>(c) < static_cast<unsigned char>(d); });
			});
			if (!check(path_less == (own < k), hex(p) + " and " + hex(q) + ": key order is path order")) { return; }
			const bool below = q.size() > p.size() + 1 && q.compare(0, p.size(), p) == 0 && q[p.size()] == '/';
			const bool in_range = lo <= k && k < hi;
			inside += below;
			if (!check(below == in_range, hex(q) + (below ? " is" : " is not") + " under " + hex(p) + ", so its key is" + (below ? "" : " not") + " in the subtree's range")) { return; }
			check(!(own < k && k < lo), "no key sorts between " + hex(p) + " and its subtree");
		}
	}
	check(inside > 0, "the random paths nest");
}

}  // namespace

int main(int argc, char** argv) {
	if (argc != 2) {
		std::fprintf(stderr, "FAIL: usage: %s CORPUS_DIR (test/placement/root_corpus)\n", argv[0]);
		return 2;
	}
	corpus_dir = argv[1];
	fixtures();
	attributes();
	attributes_corruption();
	alias_corpus();
	rules();
	aliases_replayed();
	paths();
	std::printf("root records: %s\n", failures ? "FAIL" : "ok");
	return failures ? 1 : 0;
}
