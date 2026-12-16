// The re-found's marker `rf` (docs/design/refound.md, D2): its codec, its write as repair's
// marker is (with the index device's flush, D3) and its unlink. The group's open reads it
// (the open's rules); refound.hh writes it.
#pragma once

#include "strata/core/index.hh"
#include "strata/group/bundle.hh"

#include "consensus/driver.h"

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

namespace cs = kronuz::consensus;
namespace jn = kronuz::journal;

// A marker that fails its checks. One of a version this build does not read is `unsupported`.
struct corrupt_refound_marker : std::runtime_error {
	using std::runtime_error::runtime_error;
};

// The new group's hard term starts this far above the base's term (D1): no term an old copy
// issues names a new entry.
inline constexpr std::uint64_t refound_term_shift = std::uint64_t(1) << 32;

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
// The family `STRF`, then its version, a little-endian u32: bytes 0-7, frozen for the major (D1).
inline constexpr version_window window{"re-found marker", 1, 1, version};
static_assert(window.ordered());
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
	d::put(out, d::window.write, 4);  // W3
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

// Decodes a marker; a version outside the window is refused, naming it (unsupported).
inline refound_marker decode_marker(std::string_view bytes) {
	namespace d = refound_detail;
	d::reader r{bytes};
	if (std::memcmp(r.take(sizeof d::magic).data(), d::magic, sizeof d::magic) != 0) { throw corrupt_refound_marker("strata::group: re-found marker magic"); }
	d::window.check(r.get(4));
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

// Writes the marker: `rf.tmp` written and ordered ahead of its rename (in plain mode a sync alone
// lets the rename reach the disk without the bytes, a torn `rf`), renamed, the directory synced;
// then the index's device flushed (D3), which settles the marker and strata's commit before it.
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
		jn::File* const written[] = {f.get()};
		dir.order_files_and_directory(written);
	}
	dir.replace(d::marker_tmp, d::marker);
	dir.sync_directory();
	dir.flush_device();
}

// The marker goes, durably; none: nothing.
inline void remove_marker(jn::IO& dir) {
	if (!refound_detail::open_if(dir, refound_detail::marker)) { return; }
	dir.remove(refound_detail::marker);
	dir.sync_directory();
}

}  // namespace strata::group
