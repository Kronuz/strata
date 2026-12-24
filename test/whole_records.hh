// A whole record keeps its document's bytes (docs/mechanisms/document-views.md, quest
// doc-views-strata A1): a document's bytes are borrowed until apply returns, and here they are
// overwritten and freed as it returns. A non-inverting index (flush_threads = 2, its documents
// held whole) then reads, digests and flushes what an inverting one (flush_threads = 1, the
// documents inverted as they are accepted) does from the same transactions.
#pragma once

#include "kv_test.hh"
#include "strata/core/command.hh"

#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace whole_records {

struct marked_plugin;
using marked_layout = layout<keys_plugin, marked_plugin>;

// An inverter that keeps its own copy of each document as it is accepted: the inverting index's
// buffer, flushed through the segment writer as the whole records are.
class held_documents {
public:
	static constexpr std::uint64_t run_cap = ~std::uint64_t(0);
	flush_charge* memory = nullptr;
	std::uint64_t max_run_bytes = run_cap;
	std::size_t doc_count() const noexcept { return docs_.size(); }
	std::uint64_t docid(ordinal_t o) const noexcept { return docs_[o].docid; }
	std::uint64_t version(ordinal_t o) const noexcept { return docs_[o].version; }
	std::string_view key(ordinal_t o) const noexcept { return docs_[o].key; }
	std::string_view stored(ordinal_t o) const noexcept { return docs_[o].stored; }
	template <class Doc>
	ordinal_t add(std::uint64_t docid, std::uint64_t version, std::string_view key, const Doc& d) {
		docs_.push_back({docid, version, std::string(key), std::string(d.stored), {d.marks.begin(), d.marks.end()}});
		return ordinal_t(docs_.size() - 1);
	}
	template <class Transaction>
	bool fits(const Transaction&) const noexcept {
		return true;
	}
	template <class Sink, class Spill>
	void flush(const std::array<std::uint8_t, 16>& id, std::span<const ordinal_t> order, const builder_settings& s, Sink& sink, Spill& spill);
	template <class Dead, class DocumentRecord, class Emit>
	void digest(format::structure_bits configured, Dead&& dead, DocumentRecord&& document_record, Emit&& emit) const;

private:
	struct held {
		std::uint64_t docid, version;
		std::string key, stored;
		std::vector<std::uint32_t> marks;
	};
	basic_document<marked_layout> view(ordinal_t o) const;
	std::vector<held> docs_;
};

// A stored part with an array beside it: its documents are held whole (it opts out of the inline
// form), and its marks decode into the storage the decode lends.
struct marked_plugin : stored_plugin {
	struct part : stored_plugin::part {
		std::span<const std::uint32_t> marks;
	};
	using inverter = held_documents;
	static std::uint64_t bytes(const part& p) { return p.stored.size() + p.marks.size_bytes(); }
	static void encode_part(std::string& out, const part& p) {
		stored_plugin::encode_part(out, p);
		files::detail::put(out, p.marks.size());
		for (const std::uint32_t m : p.marks) { files::detail::put(out, m); }
	}
	static void decode_part(files::detail::reader& in, part& p, view_storage& s) {
		stored_plugin::decode_part(in, p, s);
		const std::span<std::uint32_t> marks = s.take<std::uint32_t>(in.count(1));
		for (std::uint32_t& m : marks) { m = std::uint32_t(in.get()); }
		p.marks = marks;
	}
	// What each flush handed the builder, by key: the stored bytes, then the marks.
	struct builder : stored_builder {
		static inline std::mutex mu;
		static inline std::map<std::string, std::string> seen;
		void add(ordinal_t o, const doc_fields& f, const part& p) {
			{
				const std::lock_guard lock(mu);  // a two-thread flush's runs add at once
				seen[std::string(f.key)] = describe(p.stored, p.marks);
			}
			stored_builder::add(o, f, p);
		}
	};
	static std::string describe(std::string_view stored, std::span<const std::uint32_t> marks) {
		std::string out(stored);
		for (const std::uint32_t m : marks) { out += "|" + std::to_string(m); }
		return out;
	}
};

inline basic_document<marked_layout> held_documents::view(ordinal_t o) const {
	basic_document<marked_layout> d;
	d.key = docs_[o].key;
	d.stored = docs_[o].stored;
	d.marks = docs_[o].marks;
	return d;
}
template <class Sink, class Spill>
void held_documents::flush(const std::array<std::uint8_t, 16>& id, std::span<const ordinal_t> order, const builder_settings& s, Sink& sink, Spill& spill) {
	basic_segment_writer<marked_layout> w;
	w.memory = s.memory;
	w.structures = s.structures;
	const auto one = [&](ordinal_t o) { w.add({docid(o), version(o), key(o)}, view(o), false); };
	if (order.empty()) {
		for (ordinal_t o = 0; o < doc_count(); ++o) { one(o); }
	} else {
		for (const ordinal_t o : order) { one(o); }
	}
	w.flush(id, sink, spill);
}
template <class Dead, class DocumentRecord, class Emit>
void held_documents::digest(format::structure_bits configured, Dead&& dead, DocumentRecord&& document_record, Emit&& emit) const {
	for (ordinal_t o = 0; o < doc_count(); ++o) {
		if (dead(o)) { continue; }
		document_record(docid(o), version(o), key(o));
		if (configured & marked_plugin::structure) { marked_plugin::records(docid(o), view(o), emit); }
	}
}

using marked_index = basic_index<marked_layout>;

// Bytes lent to one apply: overwritten, then freed, once it returns (ASan reports a later read).
class lent {
public:
	std::string_view put(std::string_view s) {
		char* at = static_cast<char*>(take(s.size()));
		if (!s.empty()) { std::memcpy(at, s.data(), s.size()); }
		return {at, s.size()};
	}
	std::span<const std::uint32_t> put(const std::vector<std::uint32_t>& v) {
		auto* at = static_cast<std::uint32_t*>(take(v.size() * sizeof(std::uint32_t)));
		if (!v.empty()) { std::memcpy(at, v.data(), v.size() * sizeof(std::uint32_t)); }
		return {at, v.size()};
	}
	void spoil() {
		for (auto& [p, n] : blocks_) { std::memset(p.get(), 0x5a, n); }
		blocks_.clear();
	}

private:
	void* take(std::size_t n) { return blocks_.emplace_back(std::make_unique<std::byte[]>(n ? n : 1), n ? n : 1).first.get(); }
	std::vector<std::pair<std::unique_ptr<std::byte[]>, std::size_t>> blocks_;
};

struct outcome {
	std::uint64_t buffered = 0, flushed = 0;  // the index's digests before and after its flush
	std::map<std::string, std::string> seen;  // what the flush's builder was handed
	std::map<std::string, std::optional<std::string>> gets;
	bool operator==(const outcome&) const = default;
};

inline std::string key_of(int i) { return "whole-record-key-" + std::to_string(i); }
// A record of every size that matters: empty, inline-sized, near a chunk, past it.
inline std::string stored_of(int i, int round) {
	static constexpr std::size_t sizes[] = {0, 5, 100, 900, 1100, 3000};
	std::string s = "r" + std::to_string(round) + "/" + std::to_string(i) + "/";
	s.resize(s.size() + sizes[std::size_t(i) % std::size(sizes)], char('a' + (i + round) % 26));
	return s;
}
inline std::vector<std::uint32_t> marks_of(int i, int round) {
	std::vector<std::uint32_t> m;
	for (int k = 0; k < i % 7; ++k) { m.push_back(std::uint32_t(1000 * round + 37 * i + k)); }
	return m;
}

// Three rounds of 8 transactions, the later rounds replacing every other key and deleting one.
inline outcome run(std::size_t flush_threads, std::map<std::string, std::string>& expected) {
	fl::filesystem fs;
	fl::io io(fs);
	marked_index::options o;
	o.keyed = true;
	o.flush_threads = flush_threads;
	auto ix = marked_index::create(io, o, uuid_of("whole"));
	expected.clear();
	constexpr int docs = 48;
	for (int round = 0; round < 3; ++round) {
		for (int first = 0; first < docs; first += 6) {
			lent bytes;
			marked_index::transaction t;
			for (int i = first; i < first + 6; ++i) {
				if (round > 0 && i % 2) { continue; }
				const std::string k = key_of(i), s = stored_of(i, round);
				const auto m = marks_of(i, round);
				marked_index::operation op;
				op.type = round ? marked_index::operation::replace_key : marked_index::operation::add;
				op.doc.key = bytes.put(k);
				if (round) { op.key = bytes.put(k); }
				op.doc.stored = bytes.put(s);
				op.doc.marks = bytes.put(m);
				t.ops.push_back(op);
				expected[k] = marked_plugin::describe(s, m);
			}
			if (round == 2 && first == 0) {
				marked_index::operation del;
				del.type = marked_index::operation::delete_key;
				del.key = bytes.put(key_of(1));
				t.ops.push_back(del);
				expected.erase(key_of(1));
			}
			CHECK(ix.apply(t, {}).result == verdict::accepted);
			t.ops.clear();
			bytes.spoil();
		}
	}
	outcome out;
	out.buffered = ix.digest();
	{
		const std::lock_guard lock(marked_plugin::builder::mu);
		marked_plugin::builder::seen.clear();
	}
	ix.refresh();
	out.flushed = ix.digest();
	out.seen = marked_plugin::builder::seen;
	for (int i = 0; i < docs; ++i) { out.gets[key_of(i)] = ix.get(key_of(i)); }
	return out;
}

inline void whole_records_keep_their_bytes() {
	std::map<std::string, std::string> want_whole, want_inverted;
	const outcome whole = run(2, want_whole);
	const outcome inverted = run(1, want_inverted);
	CHECK(whole == inverted);
	CHECK(whole.seen == want_whole && inverted.seen == want_inverted);
	for (int i = 0; i < 48; ++i) {
		const auto it = want_whole.find(key_of(i));
		const auto& got = whole.gets.at(key_of(i));
		CHECK(it == want_whole.end() ? !got : got && *got == it->second.substr(0, it->second.find('|')));
	}
}

}  // namespace whole_records
