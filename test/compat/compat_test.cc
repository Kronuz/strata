// Compatibility within one major (docs/mechanisms/compatibility.md; Xapiand's
// docs/design/compatibility.md T1-T3). T1: every strata format and record reads from its committed
// fixture with its values checked, and this build writes the same bytes. T2: a version past the
// window, or a kind this build lacks, is refused as `unsupported`, never as damage, with the
// directory byte-identical. W1-W3: no append under a newer stream, no rewrite of a newer record.
// `compat_test [case] [write]`: `write` regenerates the fixtures from this build.
#include "../kv_test.hh"

#include "strata/group/install.hh"
#include "strata/group/refound_marker.hh"
#include "strata/placement/root.hh"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace {

namespace sg = strata::group;
namespace sp = strata::placement;
namespace fr = kronuz::journal::framing;

bool writing = false;
const std::filesystem::path fixtures = STRATA_COMPAT_FIXTURES;

bool check(bool ok, const std::string& what) {
	if (!ok) {
		std::cerr << "FAIL: " << what << '\n';
		if (++failures > 50) { std::exit(1); }
	}
	return ok;
}

// The committed fixture `name`.
std::string stored(const std::string& name) {
	std::ifstream in(fixtures / name, std::ios::binary);
	std::stringstream s;
	s << in.rdbuf();
	check(bool(in), "fixture " + name + " is present");
	return s.str();
}
// The committed fixture `name`; in write mode `current` replaces it first.
std::string fixture(const std::string& name, const std::string& current) {
	if (writing) {
		std::filesystem::create_directories((fixtures / name).parent_path());
		std::ofstream(fixtures / name, std::ios::binary) << current;
	}
	return stored(name);
}

// What `f` threw: "unsupported" for strata::unsupported, "corrupt" for anything else, "" for none.
template <class F>
std::string outcome(F&& f, std::string* what = nullptr) {
	try {
		f();
	} catch (const strata::unsupported& e) {
		if (what) { *what = e.what(); }
		return "unsupported";
	} catch (const std::exception& e) {
		if (what) { *what = e.what(); }
		return "corrupt";
	}
	return "";
}
template <class F>
void refused(const std::string& name, F&& f) {
	std::string what;
	const auto got = outcome(f, &what);
	check(got == "unsupported", name + " is refused as unsupported, not " + (got.empty() ? "read" : got + " (" + what + ")"));
	check(got != "unsupported" || what.find("nothing was changed") != std::string::npos, name + "'s refusal names the window: " + what);
}

// Every file of `fs` and its bytes: the tree hash of T2, kept whole.
std::map<std::string, std::string> tree(const fl::filesystem& fs) {
	std::map<std::string, std::string> out;
	for (const auto& n : fs.list()) { out[n] = std::string(fs.view(n)); }
	return out;
}
void put_file(fl::io& io, const std::string& name, std::string_view bytes) {
	try {
		io.remove(name);
	} catch (const std::system_error&) {}
	auto f = io.create_exclusive(name);
	index_detail::write_all(*f, bytes);
	f->sync();
	io.sync_directory();
}
std::uint64_t head_generation(const fl::filesystem& fs) {
	std::uint64_t g = 0;
	for (const auto& n : fs.list()) {
		if (n.starts_with("manifest-")) { g = std::max<std::uint64_t>(g, std::stoull(n.substr(9))); }
	}
	return g;
}

// --- the values each fixture holds ------------------------------------------------------------

sg::bundle bundle_value() {
	sg::bundle b;
	b.position = 7;
	b.term = 3;
	b.files = {{"up-1", {4096, 0x1234'5678u}}, {"up-2", {100, std::nullopt}}};
	b.state = "state";
	return b;
}
sg::install_pin pin_value() {
	sg::install_pin p;
	p.base = bundle_value();
	p.generation = 4;
	p.strata = {{index_detail::manifest_name(4), 512, 0xabcd'ef01u}, {index_detail::segment_name(2), 8192, 0x0102'0304u}};
	p.files = {{"up-1", 4096, 0x1234'5678u}, {"up-2", 100, 0x0bad'cafeu}};
	return p;
}
sg::refound_marker marker_value() {
	sg::refound_marker m;
	m.old_id = 11;
	m.old_incarnation = 2;
	m.target = 12;
	m.cluster = {'c', 'l', 'u', 's', 't', 'e', 'r'};
	m.configuration = {'c', 'o', 'n', 'f'};
	m.local = 3;
	m.identity = {'i', 'd'};
	m.bundle = sg::encode(bundle_value());
	return m;
}
sp::namespace_record namespace_value(bool attributes) {
	sp::namespace_record ns{3, 2, {{9, 1, {{4, sp::role::voter}, {2, sp::role::voter}, {7, sp::role::witness}}}}};
	if (attributes) { ns.attributes = "{\"a\":1}"; }
	return ns;
}
sp::command command_value() {
	return {{{sp::write::put, sp::load_key(5), std::nullopt, sp::encode(sp::load_record{1, 0})}, {sp::write::erase, sp::node_key(5), 3, ""}}};
}

// An index of the document layout: three commits, so its log has edits after its snapshot.
const auto index_uuid = uuid_of("compat-fixture");
kv_index::options index_options() {
	kv_index::options o;
	o.keyed = true;
	return o;
}
std::map<std::string, std::string> index_documents() { return {{"a", "alpha"}, {"b", "bravo"}, {"c", "charlie"}}; }
// The committed index directory, loaded into `fs`; in write mode this build writes it first.
void load_index(fl::filesystem& fs) {
	if (writing) {
		std::filesystem::remove_all(fixtures / "index");
		fl::filesystem made;
		fl::io io(made);
		auto ix = kv_index::create(io, index_options(), index_uuid);
		for (const auto& [k, v] : index_documents()) {
			ix.apply(tx({replace(k, v)}), {});
			ix.commit();
		}
		ix.apply(tx({set_meta("m", "1")}), {});
		ix.commit();
		for (const auto& [n, bytes] : tree(made)) { fixture("index/" + n, bytes); }
		std::string names;
		for (const auto& [n, bytes] : tree(made)) { names += n + '\n'; }
		fixture("index/FILES", names);
	}
	fl::io io(fs);
	std::istringstream names(stored("index/FILES"));
	for (std::string n; std::getline(names, n);) { put_file(io, n, stored("index/" + n)); }
}
bool reads_documents(kv_index& ix) {
	const auto& meta = ix.metadata();
	bool ok = meta.count("m") && meta.at("m") == "1";
	for (const auto& [k, v] : index_documents()) { ok = ok && ix.get(k) == std::optional<std::string>(v); }
	return ok;
}

// The head log replaced by one snapshot of its state, its bytes rewritten by `edit`: what another
// build's log at another files version holds after its rollover.
void rewrite_snapshot(fl::filesystem& fs, const std::function<std::string(std::string)>& edit) {
	const auto g = head_generation(fs);
	const auto lr = files::read_log(fs.view(index_detail::manifest_name(g)), g);
	fr::Emitter emitter(files::log_stream(lr.state.uuid, lr.state.generation), 0);
	emitter.record(edit(files::encode_snapshot(lr.state)));
	fl::io io(fs);
	io.remove(index_detail::manifest_name(g));
	put_file(io, index_detail::manifest_name(lr.state.generation), emitter.bytes());
}
// The snapshot's files version, a LEB128 after its kind and generation, replaced by `v` (same width).
std::string with_files_version(std::string snap, std::uint64_t v) {
	const char* p = snap.data() + 1;
	std::uint64_t g = 0;
	varint::leb128::decode(&p, snap.data() + snap.size(), g);
	const auto at = std::size_t(p - snap.data());
	std::uint64_t old = 0;
	varint::leb128::decode(&p, snap.data() + snap.size(), old);
	char buf[varint::leb128::max_bytes];
	const auto n = std::size_t(varint::leb128::encode(buf, v) - buf);
	snap.replace(at, std::size_t(p - snap.data()) - at, buf, n);
	return snap;
}

// --- T1 ---------------------------------------------------------------------------------------

void t1() {
	const auto b = fixture("bundle.bin", sg::encode(bundle_value()));
	check(outcome([&] { check(sg::decode(b) == bundle_value(), "the bundle fixture decodes to its values"); }).empty(), "the bundle fixture reads");
	check(sg::encode(bundle_value()) == b, "this build writes the bundle fixture's bytes");
	const auto p = fixture("pin.bin", sg::encode(pin_value()));
	check(outcome([&] { check(sg::decode_pin(p) == pin_value(), "the pin fixture decodes to its values"); }).empty(), "the pin fixture reads");
	check(sg::encode(pin_value()) == p, "this build writes the pin fixture's bytes");
	const auto m = fixture("marker.bin", sg::encode(marker_value()));
	check(outcome([&] { check(sg::decode_marker(m) == marker_value(), "the marker fixture decodes to its values"); }).empty(), "the marker fixture reads");
	check(sg::encode(marker_value()) == m, "this build writes the marker fixture's bytes");

	auto record = [&]<class R, class D>(const std::string& name, const R& value, D decode) {
		const auto bytes = fixture("records/" + name + ".bin", sp::encode(value));
		check(outcome([&] { check(decode(bytes) == value, name + " fixture decodes to its values"); }).empty(), name + " fixture reads");
		check(sp::encode(value) == bytes, "this build writes the " + name + " fixture's bytes");
	};
	record("directory", sp::directory_record{3, "attrs"}, sp::decode_directory);
	record("groups", sp::groups_record{300}, sp::decode_groups);
	record("node", sp::node_record{"n1", {"10.0.0.1:9880"}, "\xaa\xbb", sp::node_state::leaving, 7, "x"}, sp::decode_node);
	record("load", sp::load_record{5, 2}, sp::decode_load);
	record("namespace", namespace_value(false), sp::decode_namespace);
	record("namespace-attributes", namespace_value(true), sp::decode_namespace);
	record("settings", sp::settings_record{60}, sp::decode_settings);
	record("leave", sp::leave_record{sp::leave_kind::removed, 300, "a/b"}, sp::decode_leave);
	record("command", command_value(), sp::decode_command);
	const sp::root app;
	const auto state = fixture("records/root-state.bin", app.encode({}));
	check(outcome([&] { (void)app.decode(state); }).empty() && app.encode({}) == state, "the root state fixture reads and this build writes its bytes");

	fl::filesystem fs;
	load_index(fs);
	fl::io io(fs);
	std::string opened;
	check(outcome([&] {
		auto ix = kv_index::open(io, index_options());
		check(reads_documents(ix), "the index fixture's documents and metadata read");
		check(ix.manifest().segments.size() > 0 && ix.manifest().uuid == index_uuid, "the index fixture has segments and its uuid");
	}, &opened).empty(),
		"the index fixture (manifest log and segments) opens: " + opened);
	const std::string head(fs.view(index_detail::manifest_name(head_generation(fs))));
	check(head.substr(0, 8) == "STRLOG01", "the log's blocks are STRLOG01");
}

// --- T2 ---------------------------------------------------------------------------------------

void t2_records() {
	auto bump = [](std::string b, std::size_t at, unsigned char to) {
		b[at] = char(to);
		return b;
	};
	const auto b = sg::encode(bundle_value());
	refused("a bundle of version 3", [&] { sg::decode(bump(b, 7, 3)); });
	refused("a bundle of version 0x0102", [&] { sg::decode(bump(b, 6, 1)); });
	check(outcome([&] { sg::decode(bump(b, 0, 'X')); }) == "corrupt", "a bundle with another family is corrupt");
	const auto p = sg::encode(pin_value());
	refused("a pin of version 2", [&] { sg::decode_pin(bump(p, 7, 2)); });
	refused("a pin whose bundle is of version 3", [&] { sg::decode_pin(bump(p, 8 + 8 + 4 + 7, 3)); });
	check(outcome([&] { sg::decode_pin(bump(p, 0, 'X')); }) == "corrupt", "a pin with another family is corrupt");
	const auto m = sg::encode(marker_value());
	refused("a re-found marker of version 2", [&] { sg::decode_marker(bump(m, 4, 2)); });
	check(outcome([&] { sg::decode_marker(bump(m, 0, 'X')); }) == "corrupt", "a marker with another family is corrupt");

	// The file-backed ones in their directory: refused, the directory byte-identical.
	{
		fl::filesystem fs;
		fl::io io(fs);
		put_file(io, "ip", bump(p, 7, 2));
		const auto before = tree(fs);
		refused("a staged pin of version 2", [&] { (void)sg::staged(io); });
		check(tree(fs) == before, "a staged pin of version 2 leaves its directory byte-identical");
		put_file(io, "ip", p);
		check(sg::staged(io) == std::optional(pin_value()), "a staged pin of this version reads");
	}
	{
		fl::filesystem fs;
		fl::io io(fs);
		put_file(io, "rf", bump(m, 4, 2));
		const auto before = tree(fs);
		refused("a re-found marker file of version 2", [&] { (void)sg::read_marker(io); });
		check(tree(fs) == before, "a re-found marker of version 2 leaves its directory byte-identical");
	}

	auto format2 = [](std::string r) {
		r[0] = char(r[0] + 1);
		return r;
	};
	refused("a directory record of format 2", [&] { sp::decode_directory(format2(sp::encode(sp::directory_record{3, ""}))); });
	refused("a groups record of format 2", [&] { sp::decode_groups(format2(sp::encode(sp::groups_record{3}))); });
	refused("a node record of format 2", [&] { sp::decode_node(format2(sp::encode(sp::node_record{"n", {"a:1"}, "", sp::node_state::active, 0, ""}))); });
	refused("a load record of format 2", [&] { sp::decode_load(format2(sp::encode(sp::load_record{1, 0}))); });
	refused("a namespace record of format 3", [&] { sp::decode_namespace(format2(sp::encode(namespace_value(true)))); });
	refused("a settings record of format 2", [&] { sp::decode_settings(format2(sp::encode(sp::settings_record{60}))); });
	refused("a leave record of format 2", [&] { sp::decode_leave(format2(sp::encode(sp::leave_record{sp::leave_kind::removed, 1, "a"}))); });
	refused("a root state of format 2", [&] { (void)sp::root{}.decode(std::string(1, '\2')); });
	const auto c = sp::encode(command_value());
	refused("a root command of format 2", [&] { sp::decode_command(format2(c)); });
	refused("a root command of write kind 3", [&] { sp::decode_command(bump(c, 2, 3)); });
	auto family = command_value();
	family.writes[0].key = "X";
	refused("a root command of key family X", [&] { sp::decode_command(sp::encode(family)); });
	auto stored = command_value();
	stored.writes[0].value = format2(stored.writes[0].value);
	refused("a root command putting a load record of format 2", [&] { sp::decode_command(sp::encode(stored)); });
	check(outcome([&] { sp::decode_command(bump(c, 4, 'N')); }) == "corrupt", "a known family's malformed key is corrupt");
}

void t2_segment() {
	std::string prefix(format::header_magic, 8);
	format::put<std::uint32_t>(prefix, std::uint32_t(format::window.max_read + 1));
	format::put<std::uint32_t>(prefix, ::kronuz::crc32c::crc32c(prefix.data(), 12));
	refused("a segment of the next version", [&] { format::read_version(prefix); });
	prefix[8] ^= 1;
	check(outcome([&] { format::read_version(prefix); }) == "corrupt", "a segment prefix failing its CRC is corrupt");
	refused("a segment structure bit this build lacks", [&] { format::classify_structures(format::bit::inverted | (format::structure_bits(1) << 62), ~(format::structure_bits(1) << 62)); });

	// The index: its log names the next segment version; the open refuses and changes nothing.
	fl::filesystem fs;
	load_index(fs);
	rewrite_snapshot(fs, [](std::string snap) {
		auto s = files::decode_snapshot(snap);
		s.max_version = format::window.max_read + 1;
		return files::encode_snapshot(s);
	});
	const auto before = tree(fs);
	fl::io io(fs);
	refused("an index whose segments are of the next version", [&] { (void)kv_index::open(io, index_options()); });
	check(tree(fs) == before, "an index of the next segment version leaves its directory byte-identical");
}

void t2_log() {
	{
		fl::filesystem fs;
		load_index(fs);
		rewrite_snapshot(fs, [](std::string snap) { return with_files_version(std::move(snap), files::window.max_read + 1); });
		const auto before = tree(fs);
		fl::io io(fs);
		refused("a manifest log of the next files version", [&] { (void)kv_index::open(io, index_options()); });
		check(tree(fs) == before, "a manifest log of the next files version leaves its directory byte-identical");
	}
	// A fallback open past a newer build's rollover (D1): the newest log, one snapshot at the next
	// files version, is refused, never taken as damage and rolled back over at this build's version.
	{
		fl::filesystem fs;
		load_index(fs);
		const auto g = head_generation(fs);
		auto s = files::read_log(fs.view(index_detail::manifest_name(g)), g).state;
		const auto to = s.generation;
		s.generation = to + 1;
		fr::Emitter emitter(files::log_stream(s.uuid, s.generation), 0);
		emitter.record(with_files_version(files::encode_snapshot(s), files::window.max_read + 1));
		{
			fl::io io(fs);
			put_file(io, index_detail::manifest_name(to + 1), emitter.bytes());
		}
		const auto before = tree(fs);
		fl::io io(fs);
		auto o = index_options();
		o.retained_predecessors = 2;
		refused("an open to an older generation past a log of the next files version", [&] { (void)kv_index::open(io, o, to); });
		check(head_generation(fs) == to + 1, "an open to an older generation writes no log above a newer one");
		check(tree(fs) == before, "an open to an older generation past a newer log leaves its directory byte-identical");
	}
	// An STRLOG02 block in the middle of the log (U4), its header's CRC good: unsupported, never a
	// torn tail the open would drop and roll over, nor damage it would repair.
	fl::filesystem fs;
	load_index(fs);
	{
		fl::io io(fs);
		auto ix = kv_index::open(io, index_options());
		for (int i = 0; fs.view(index_detail::manifest_name(head_generation(fs))).size() <= 3 * 512 && i < 400; ++i) {
			ix.apply(tx({replace("k" + std::to_string(i), "v")}), {});
			ix.commit();
		}
	}
	const auto name = index_detail::manifest_name(head_generation(fs));
	std::string bytes(fs.view(name));
	if (!check(bytes.size() > 2 * 512, "the head log spans three blocks: " + std::to_string(bytes.size()) + " bytes")) { return; }
	auto newer = bytes;
	newer[512 + 7] = '2';
	const auto header = fr::header_bytes(fr::no_manifest);
	std::string crc;
	kronuz::journal::put32(crc, ::kronuz::crc32c::crc32c(std::string_view(newer).substr(512, header - 4)));
	newer.replace(512 + header - 4, 4, crc);
	{
		fl::io io(fs);
		put_file(io, name, newer);
	}
	const auto before = tree(fs);
	fl::io io(fs);
	refused("an STRLOG02 block mid-log", [&] { (void)kv_index::open(io, index_options()); });
	check(tree(fs) == before, "an STRLOG02 block mid-log leaves its directory byte-identical");
	refused("an STRLOG02 block mid-log, read alone", [&] { (void)files::read_log(newer, head_generation(fs)); });
	auto damaged = newer;
	damaged[512 + 20] ^= 1;  // the header's CRC fails: the scan's damage, as before
	check(outcome([&] { (void)files::read_log(damaged, head_generation(fs)); }) == "corrupt", "an STRLOG02 block failing its CRC is damage");
}

// --- W1-W3 ------------------------------------------------------------------------------------

void writers() {
	// W1's rule, on the windows of D2's two steps and of one release.
	constexpr strata::version_window one{"f", 1, 1, 1}, k{"f", 1, 2, 1}, k1{"f", 1, 2, 2};
	check(one.append_at(1) == 1u && !one.append_at(2) && !one.append_at(0), "one release: appends at its version, rolls an older stream over");
	check(k.append_at(2) == 2u && k.append_at(1) == 1u, "release K continues a newer stream at its own version, never rolls it back");
	check(!k1.append_at(1) && k1.append_at(2) == 2u, "release K+1 rolls an older stream over at its write version");
	check(files::window.append_at(files::window.write) && !files::window.append_at(files::window.min_read), "the manifest log appends only at its write version");

	// W1 on the log: a log of an older files version is never appended to; its next commit rolls over.
	{
		fl::filesystem fs;
		load_index(fs);
		rewrite_snapshot(fs, [](std::string snap) {
			// The pre-term layout: the snapshot without its applied_term scalar (0 in a standalone index).
			const auto s = files::decode_snapshot(snap);
			std::size_t at = 1 + files::log_detail::leb_bytes(s.generation) + files::log_detail::leb_bytes(files::window.write) + 16;
			for (unsigned i = 0; i < files::log_scalar::applied_term; ++i) { at += files::log_detail::leb_bytes(s.*files::log_scalars[i]); }
			if (snap[at] != 0) { throw std::logic_error("applied_term is not 0"); }
			snap.erase(at, 1);
			return with_files_version(std::move(snap), files::pre_term_version);
		});
		const auto g = head_generation(fs);
		const std::string older(fs.view(index_detail::manifest_name(g)));
		fl::io io(fs);
		std::string error;
		check(outcome(
				  [&] {
					  auto ix = kv_index::open(io, index_options());
					  check(reads_documents(ix), "a log of the older files version reads");
					  ix.apply(tx({replace("d", "delta")}), {});
					  ix.commit();
				  },
				  &error)
				  .empty(),
			"an index whose log is of the older files version opens and commits: " + error);
		const auto head = head_generation(fs);
		check(head > g, "the commit rolled the older log over");
		const auto names = fs.list();
		check(std::find(names.begin(), names.end(), index_detail::manifest_name(g)) == names.end() || fs.view(index_detail::manifest_name(g)) == older, "the older log took no append");
		const auto lr = files::read_log(fs.view(index_detail::manifest_name(head)), head);
		check(lr.version == files::window.write, "the new log is at the write version");
	}
	// W1 on a newer log: refused before anything is appended or rolled over to an older version.
	{
		fl::filesystem fs;
		load_index(fs);
		rewrite_snapshot(fs, [](std::string snap) { return with_files_version(std::move(snap), files::window.max_read + 1); });
		const auto before = tree(fs);
		fl::io io(fs);
		refused("a commit on a log of the next files version", [&] {
			auto ix = kv_index::open(io, index_options());
			ix.apply(tx({replace("d", "delta")}), {});
			ix.commit();
		});
		check(tree(fs) == before, "a log of the next files version takes no append and no rollover");
	}
	// W2 on a newer record: refused, never rewritten at this build's format.
	{
		fl::filesystem fs;
		fl::io io(fs);
		auto ix = sp::index_type::create(io, index_options(), uuid_of("w2"));
		auto newer = sp::encode(namespace_value(true));
		newer[0] = 3;
		ix.apply(tx({replace(sp::namespace_key("twitter"), newer)}), {});
		ix.commit();
		const auto before = tree(fs);
		const sp::view v(ix);
		refused("a rewrite of a namespace record of format 3", [&] { (void)sp::replace_attributes(v, "twitter", {9, 1}, "{}"); });
		check(ix.get(sp::namespace_key("twitter")) == std::optional(newer) && tree(fs) == before, "the newer record stays as it was written");
	}
	// W3: new bytes at the write version.
	check(sg::encode(bundle_value()).substr(0, 8) == std::string("STGBND\0\2", 8) && sg::bundle_detail::window.write == 2, "a bundle is written at its write version");
	check(sg::encode(pin_value()).substr(0, 8) == std::string("STGINS\0\1", 8) && sg::install_detail::window.write == 1, "a pin is written at its write version");
	check(sg::encode(marker_value()).substr(4, 4) == std::string("\1\0\0\0", 4), "a marker is written at its write version");
	check(std::uint8_t(sp::encode(sp::load_record{1, 0})[0]) == sp::record_window.write && std::uint8_t(sp::encode(command_value())[0]) == sp::command_window.write,
		"records and commands are written at their write versions");
	const auto lr = files::read_log(stored("index/manifest-1"), 1);
	check(lr.version == files::window.write && files::read_log(files::frame_snapshot(lr.state), lr.state.generation).version == files::window.write,
		"a snapshot is written at the files family's write version");
}

}  // namespace

int main(int argc, char** argv) {
	std::string only;
	for (int i = 1; i < argc; ++i) {
		if (std::string(argv[i]) == "write") {
			writing = true;
		} else {
			only = argv[i];
		}
	}
	const std::pair<const char*, void (*)()> cases[] = {{"t1", t1}, {"t2-records", t2_records}, {"t2-segment", t2_segment}, {"t2-log", t2_log}, {"writers", writers}};
	for (const auto& [name, run] : cases) {
		if (!only.empty() && only != name) { continue; }
		const int before = failures;
		try {
			run();
		} catch (const std::exception& e) {
			check(false, std::string(name) + " threw " + e.what());
		}
		std::printf("%s: %s\n", name, failures == before ? "ok" : "FAIL");
	}
	if (failures) { std::printf("FAIL: %d checks\n", failures); }
	return failures ? 1 : 0;
}
