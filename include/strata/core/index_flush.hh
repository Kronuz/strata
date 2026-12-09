// basic_index's freeze and flush: the buffer written as segments, their files and identities
#pragma once

#include "strata/core/index.hh"

namespace strata {

template <class Layout>
void basic_index<Layout>::refresh() {
	const writer_scope leased{*this};
	live();
	guarded([&] { flush(); });
	publish_merges(false, false);
	if (opts_.auto_merge) { maybe_merge(); }
	publish_point();
}

template <class Layout>
auto basic_index<Layout>::streamed_segment(std::unique_ptr<kronuz::journal::File> file, files::segment_ref ref, flush_charge* held) -> std::unique_ptr<open_segment> {
	auto seg = std::make_unique<open_segment>(ref, load_);
	std::shared_ptr<const kronuz::journal::Mapping> m = map_output(*file);
	if (m && m->bytes().size() == ref.size) {
		seg->ref.footer_crc = format::decode_footer(m->bytes()).toc_crc;
		seg->adopt(std::make_unique<segment_body>(std::move(m)));
	} else {
		std::string bytes = index_detail::read_all(*file);  // a backend that cannot map
		seg->ref.footer_crc = format::decode_footer(bytes).toc_crc;
		if (held) { held->grow(bytes.capacity()); }
		seg->adopt(std::make_unique<segment_body>(std::move(bytes)));
	}
	seg->unsynced = std::move(file);
	return seg;
}

template <class Layout>
std::shared_ptr<const kronuz::journal::Mapping> basic_index<Layout>::map_output(kronuz::journal::File& f) noexcept {
	try {
		return f.map();
	} catch (...) {
		return nullptr;
	}
}

template <class Layout>
std::unique_ptr<kronuz::journal::File> basic_index<Layout>::write_unsynced(const std::string& name, std::string_view bytes) {
	auto f = io_->create_exclusive(name);
	try {
		index_detail::write_all(*f, bytes);
	} catch (const std::system_error& e) {
		if (e.code().value() != ENOSPC) { throw; }
		f.reset();
		io_->remove(name);
		sync_dir();  // the partial file's space returns once its removal is durable
		throw space_error(e.code(), e.what());
	}
	ledger_.track(name, bytes.size());
	return f;
}

template <class Layout>
std::array<std::uint8_t, 16> basic_index<Layout>::new_identity() {
	std::uint64_t z = identity_base_ + identities_++;
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
	z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
	z ^= z >> 31;
	std::array<std::uint8_t, 16> id{};
	std::memcpy(id.data(), &producer_term_, 8);
	std::memcpy(id.data() + 8, &z, 8);
	return id;
}

template <class Layout>
void basic_index<Layout>::seed_identities() {
	if (opts_.identity_seed) {
		identity_base_ = *opts_.identity_seed + ((next_generation_ - 1) << 32);
	} else {
		std::random_device rd;
		identity_base_ = std::uint64_t(rd()) << 32 ^ rd();
	}
	identities_ = 0;
}

template <class Layout>
void basic_index<Layout>::freeze() {
	if (holds_rejected()) { wb_.reset(); }  // views that hold it keep it alive
	if (!wb_ || wb_->order.size() == 0) { return; }
	assert(pending_docs_.empty());
	buffer& b = *wb_;
	auto j = std::make_shared<build_job>();
	j->freeze_number = ++freezes_;
	apply_pending(j->freeze_number);
	for (std::size_t i = 0; i < b.order.size(); ++i) {
		if (newest(b, b.order[i].ref)) { j->newest.push_back(b.order[i].ref); }
	}
	// The ids and identities in freeze order, as the serial flush took them; none for no record.
	std::size_t runs = 0;
	if (!j->newest.empty()) {
		runs = inverting() ? 1 : std::max<std::size_t>(1, std::min(opts_.flush_threads, j->newest.size() / std::max<std::size_t>(1, opts_.flush_min_docs)));
	}
	for (std::size_t k = 0; k < runs; ++k) {
		j->ids.push_back(cur_.next_segment++);  // never reused while a file of its name may exist
		j->identities.push_back(new_identity());
	}
	b.job = std::move(j);
	frozen_.push_back(std::move(wb_));
}

template <class Layout>
void basic_index<Layout>::apply_pending(std::uint64_t freeze_number) {
	if (!wb_) { return; }
	if (!wb_->pending.empty()) { await_log(); }
	buffer& b = *wb_;
	for (const auto& [id, ord] : b.pending) {
		if (id & frozen_copy) {
			// A frozen buffer's copy: it waits on that buffer's list for its install (rule 1).
			const auto f = std::find_if(frozen_.begin(), frozen_.end(), [&, id = id](const auto& x) { return !x->job->ids.empty() && x->job->ids.front() == (id & ~frozen_copy); });
			if (f == frozen_.end()) { fence("strata: freeze: a pending delete names no frozen buffer"); }
			(*f)->job->deferred.emplace_back(freeze_number, wbuf::ref_t(ord));
			continue;
		}
		const auto it = std::lower_bound(segs_.begin(), segs_.end(), id, [](const auto& s, std::uint64_t x) { return s->ref.id < x; });
		if (it == segs_.end() || (*it)->ref.id != id) { fence("strata: freeze: a pending delete names no segment"); }
		auto& s = **it;
		if (!s.deleted.test(ord)) {
			deleted_since_.emplace_back(id, ord);  // the change list's one site (manifest-log D3)
			s.deleted.set(ord);  // a clone when a view shares them (shared-reader D3)
			++s.dead;
		}
		s.deletes_dirty = true;
	}
	b.pending.clear();
	b.pending_keys.clear();
}

template <class Layout>
void basic_index<Layout>::flush() {
	await_log();
	if (!m_.generation && buffer_size()) { commit_empty(); }  // the first manifest before any data file
	freeze();
	while (!frozen_.empty()) {
		const buffer& b = *frozen_.front();
		if (b.job->state.load(std::memory_order_acquire) != build_job::built) { build(b); }
		install_built();
	}
	if (permit_) { permit_.settle(); }
	reserved_ = 0;  // the buffer's bytes are on disk now
	settle_storage();
}

template <class Layout>
void basic_index<Layout>::build(const buffer& b) {
	build_job& j = *b.job;
	j.state.store(build_job::running, std::memory_order_relaxed);
	try {
		if (inverting()) {
			flush_active(b, j);
		} else {
			flush_documents(b, j);
		}
	} catch (...) {
		j.out.clear();
		j.files.clear();
		j.charges.clear();
		j.state.store(build_job::failed, std::memory_order_release);
		throw;
	}
	j.state.store(build_job::built, std::memory_order_release);
}

template <class Layout>
void basic_index<Layout>::install_built() {
	require_buffers_unpinned();
	const std::shared_ptr<buffer> fb = frozen_.front();
	build_job& j = *fb->job;
	assert(j.state.load(std::memory_order_acquire) == build_job::built);
	for (const auto& [name, size] : j.files) { ledger_.track(name, size); }
	for (std::size_t k = 0; k < j.out.size(); ++k) {
		// In id order, which the manifest requires: a merge scheduled after the freeze holds a larger id.
		const std::uint64_t id = j.out[k]->ref.id;
		const auto at = std::lower_bound(segs_.begin(), segs_.end(), id, [](const auto& s, std::uint64_t x) { return s->ref.id < x; });
		segs_.emplace(at, std::move(j.out[k]));
		if (k < j.charges.size()) { j.charges[k].settle(); }
	}
	if (!j.out.empty()) { index_ranges(); }
	const auto seg_of = [&](std::uint64_t id) -> open_segment& {
		return **std::lower_bound(segs_.begin(), segs_.end(), id, [](const auto& s, std::uint64_t x) { return s->ref.id < x; });
	};
	// The deletes deferred to it, in the freeze order of the buffers that made them (rule 1).
	for (const auto& [tag, r] : j.deferred) {
		const auto at = landing(*fb, r);
		if (!at) { continue; }  // the plan left the document out
		auto& s = seg_of(at->first);
		if (!s.deleted.test(at->second)) {
			deleted_since_.emplace_back(at->first, at->second);
			s.deleted.set(at->second);
			++s.dead;
		}
		s.deletes_dirty = true;
	}
	// The active buffer's pending deletes naming it now name its segments.
	if (wb_ && !wb_->pending.empty() && !j.ids.empty()) {
		bool renamed = false;
		for (auto& [id, ord] : wb_->pending) {
			if (id != (j.ids.front() | frozen_copy)) { continue; }
			const auto at = landing(*fb, wbuf::ref_t(ord));
			if (!at) { fence("strata: install: a pending delete names a document the build left out"); }
			id = at->first;
			ord = at->second;
			seg_of(id).deletes_dirty = true;
			renamed = true;
		}
		if (renamed) {
			wb_->pending_keys.clear();
			for (const auto& [id, ord] : wb_->pending) {
				if (!(id & frozen_copy)) { wb_->pending_keys.insert(pending_key(id, ord)); }
			}
		}
	}
	fb->job.reset();
	frozen_.erase(frozen_.begin());
	changed();
}

template <class Layout>
auto basic_index<Layout>::landing(const buffer& b, wbuf::ref_t r) const -> std::optional<std::pair<std::uint64_t, ordinal_t>> {
	build_job& j = *b.job;
	if (j.ids.empty()) { return std::nullopt; }
	if (j.landings.empty()) {
		// Built once per install that needs it: each segment document's record.
		const std::size_t n = inverting() ? (j.order.empty() ? j.newest.size() : j.order.size()) : j.docs.size();
		j.landings.reserve(n);
		if (inverting()) {
			std::unordered_map<ordinal_t, ordinal_t> at;
			for (std::size_t k = 0; k < j.order.size(); ++k) { at.emplace(j.order[k], ordinal_t(k)); }
			for (const wbuf::ref_t q : j.newest) {
				const record& x = b.lane.at(q);
				if (j.order.empty()) {
					j.landings.emplace(&x, std::pair{j.ids.front(), x.ordinal()});  // as is: its own ordinal
				} else if (const auto it = at.find(x.ordinal()); it != at.end()) {
					j.landings.emplace(&x, std::pair{j.ids.front(), it->second});
				}
			}
		} else {
			const std::size_t runs = j.ids.size();
			for (std::size_t k = 0; k < runs; ++k) {
				const std::size_t begin = n * k / runs, end = n * (k + 1) / runs;
				for (std::size_t i = begin; i < end; ++i) { j.landings.emplace(j.docs[i], std::pair{j.ids[k], ordinal_t(i - begin)}); }
			}
		}
	}
	const auto it = j.landings.find(&b.lane.at(r));
	if (it == j.landings.end()) { return std::nullopt; }
	return it->second;
}

template <class Layout>
void basic_index<Layout>::flush_active(const buffer& b, build_job& j) {
	if (j.ids.empty()) { return; }  // no newest record: the freeze took no id
	auto& a = *b.inv;
	flush_charge run(opts_.budget);  // the flush's sort, scratch, and output, until published
	std::vector<ordinal_t> order;
	order.reserve(j.newest.size());
	for (const wbuf::ref_t r : j.newest) { order.push_back(b.lane.at(r).ordinal()); }
	const bool as_is = order.size() == a.buf.doc_count() && a.ordered;
	if (as_is) {
		order.clear();
	} else {
		std::sort(order.begin(), order.end(), [&](ordinal_t x, ordinal_t y) { return a.buf.docid(x) < a.buf.docid(y); });
		run.grow(order.capacity() * sizeof(ordinal_t));
	}
	const std::uint64_t id = j.ids.front();
	const std::array<std::uint8_t, 16>& header = j.identities.front();
	// The segment goes to its file as it is written. ENOSPC removes the partial file and
	// keeps the buffer, as write_unsynced does.
	const std::string name = index_detail::segment_name(id);
	auto file = io_->create_exclusive(name);
	index_detail::file_sink sink(*file);
	try {
		index_detail::io_spill positions(*io_, index_detail::spill_name(id), &run);
		a.buf.flush(header, order, builder_settings{&run, nullptr, configured_structures(), segment_policy<Layout>::stored_block, segment_policy<Layout>::stored_codec}, sink, positions);
		sink.finish();
	} catch (const std::system_error& e) {
		if (e.code().value() != ENOSPC) { throw; }
		file.reset();
		io_->remove(name);
		sync_dir();
		throw space_error(e.code(), e.what());
	}
	files::segment_ref ref;
	ref.id = id;
	ref.identity = header;
	ref.size = sink.size();
	ref.doc_count = as_is ? a.buf.doc_count() : order.size();
	j.files.emplace_back(name, sink.size());
	j.out.push_back(streamed_segment(std::move(file), ref));
	j.charges.push_back(std::move(run));
	j.order = std::move(order);
}

template <class Layout>
void basic_index<Layout>::flush_documents(const buffer& b, build_job& j) {
	if (j.ids.empty()) { return; }  // no newest record: the freeze took no id
	// The owner's lease from before `docs` points into the buffer to the end of the flush.
	const auto owner = b.lane.pin();
	flush_charge sorting(opts_.budget);
	std::vector<const record*> docs;
	docs.reserve(j.newest.size());
	for (const wbuf::ref_t r : j.newest) { docs.push_back(&b.lane.at(r)); }
	sorting.grow(docs.capacity() * sizeof(docs[0]));
	if (configured_structures() & format::bit::index_sort) {
		std::sort(docs.begin(), docs.end(), [](const record* a, const record* c) {
			const std::string_view x = a->key(), y = c->key();
			if (x.empty() != y.empty()) { return y.empty(); }
			return x.empty() ? a->docid < c->docid : x < y;
		});
	} else {
		std::sort(docs.begin(), docs.end(), [](const record* a, const record* c) { return a->docid < c->docid; });
	}
	// Contiguous runs, one segment each, inverted and encoded in parallel (D18); the freeze took
	// their ids and identities.
	const std::size_t runs = j.ids.size();
	const std::vector<std::uint64_t>& ids = j.ids;
	const std::vector<std::array<std::uint8_t, 16>>& identities = j.identities;
	// Each run streams to a file of its own, created here and written by the run's thread.
	std::vector<std::string> names(runs);
	std::vector<std::unique_ptr<kronuz::journal::File>> files(runs);
	std::vector<std::uint64_t> sizes(runs);
	std::vector<std::exception_ptr> errors(runs);
	std::vector<flush_charge> charges(runs);  // each run's, held until its segment is published
	auto stream = [&](std::size_t k) {
		try {
			const std::size_t begin = docs.size() * k / runs, end = docs.size() * (k + 1) / runs;
			flush_charge charge(opts_.budget);  // on the run's own thread
			{
				// The writer's views into the buffer (stored records, keys) live as long as it does,
				// and the lease, declared before it, outlives it: the buffer cannot change under them.
				auto lease = b.lane.pin();
				basic_segment_writer<Layout> w;
				if (opts_.budget) { w.memory = &charge; }
				w.structures = configured_structures();
				w.borrow_stored(lease);
				w.reserve(end - begin, 0);  // the stored bytes stay in the buffer
				for (std::size_t i = begin; i < end; ++i) {
					const record* x = docs[i];
					if constexpr (inline_layout()) {
						if (!x->is_whole()) {
							w.add_stored_view({x->docid, x->version, x->key()}, x->stored());
							continue;
						}
					}
					w.add({x->docid, x->version, x->key()}, x->whole_document(), true);
				}
				index_detail::file_sink sink(*files[k]);
				index_detail::io_spill positions(*io_, index_detail::spill_name(ids[k]), &charge);
				w.flush(identities[k], sink, positions);
				sink.finish();
				sizes[k] = sink.size();
			}
			charge.shrink(charge.held());  // the writer's buffers are gone
			charges[k] = std::move(charge);
		} catch (...) { errors[k] = std::current_exception(); }
	};
	// Every run's file is written before any segment is published: a write that fails
	// (ENOSPC) publishes none and removes the files written, so the retry has their
	// space and the buffer it keeps holds no published document.
	std::exception_ptr failure;
	try {
		for (std::size_t k = 0; k < runs; ++k) {
			names[k] = index_detail::segment_name(ids[k]);
			files[k] = io_->create_exclusive(names[k]);
		}
		std::vector<std::thread> threads;
		for (std::size_t k = 1; k < runs; ++k) { threads.emplace_back(stream, k); }
		stream(0);
		for (auto& t : threads) { t.join(); }
		for (auto& e : errors) { if (e) { std::rethrow_exception(e); } }
	} catch (...) {
		failure = std::current_exception();
	}
	if (failure) {
		bool removed = false;
		for (std::size_t k = 0; k < runs; ++k) {
			if (!files[k]) { continue; }
			files[k].reset();
			try { remove_file(names[k]); removed = true; } catch (...) {}  // best effort: the failure is the news
		}
		if (removed) { try { sync_dir(); } catch (...) {} }
		try {
			std::rethrow_exception(failure);
		} catch (const std::system_error& e) {
			if (e.code().value() != ENOSPC) { throw; }
			throw space_error(e.code(), e.what());
		}
	}
	for (std::size_t k = 0; k < runs; ++k) {
		files::segment_ref ref;
		ref.id = ids[k];
		ref.identity = identities[k];
		ref.size = sizes[k];
		ref.doc_count = docs.size() * (k + 1) / runs - docs.size() * k / runs;
		j.files.emplace_back(names[k], sizes[k]);
		j.out.push_back(streamed_segment(std::move(files[k]), ref, &charges[k]));
	}
	j.charges = std::move(charges);
	j.docs = std::move(docs);
}

}  // namespace strata
