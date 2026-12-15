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
auto basic_index<Layout>::streamed_segment(std::unique_ptr<kronuz::journal::File> file, files::segment_ref ref, const std::shared_ptr<load_context>& load, flush_charge* held) -> std::unique_ptr<open_segment> {
	auto seg = std::make_unique<open_segment>(ref, load);
	seg->build_owned = true;  // the build's until its install, on whatever thread it fails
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
	freeze_owed_ = false;  // whoever freezes, the owed freeze is this one
	if (holds_rejected()) { wb_.reset(); }  // views that hold it keep it alive
	if (!wb_ || wb_->order.size() == 0) {
		reserved_ = frozen_reserved_;  // nothing to write: the active buffer's reservations end, as at a flush
		return;
	}
	assert(pending_docs_.empty());
	buffer& b = *wb_;
	// All or nothing: every allocation first, so a throw leaves the buffer active and every count
	// as it was; the retry applies the pending deletes again under the same freeze number.
	auto j = std::make_shared<build_job>();
	frozen_.reserve(frozen_.size() + 1);
	apply_pending(freezes_ + 1);
	for (std::size_t i = 0; i < b.order.size(); ++i) {
		if (newest(b, b.order[i].ref)) { j->newest.push_back(b.order[i].ref); }
	}
	// The ids and identities in freeze order, as the serial flush took them; none for no record.
	std::size_t runs = 0;
	if (!j->newest.empty()) {
		runs = inverting() ? 1 : std::max<std::size_t>(1, std::min(opts_.flush_threads, j->newest.size() / std::max<std::size_t>(1, opts_.flush_min_docs)));
	}
	j->ids.reserve(runs);
	j->identities.reserve(runs);
	j->bytes = buffered_bytes_of(b) + map_bytes_of(b);
	if constexpr (requires(inverter& x) { x.drain_for_flush(); }) {
		if (b.inv) { b.inv->buf.drain_for_flush(); }  // the build reads only what the freeze drained
	}
	// From here on nothing throws.
	j->freeze_number = ++freezes_;
	for (std::size_t k = 0; k < runs; ++k) {
		j->ids.push_back(cur_.next_segment++);  // never reused while a file of its name may exist
		j->identities.push_back(new_identity());
	}
	frozen_bytes_ += j->bytes;
	j->reserved = reserved_ - frozen_reserved_;  // the active buffer's, since the last freeze
	frozen_reserved_ += j->reserved;
	b.job = std::move(j);
	frozen_.push_back(std::move(wb_));
}

template <class Layout>
void basic_index<Layout>::apply_pending(std::uint64_t freeze_number) {
	if (!wb_) { return; }
	if (!wb_->pending.empty()) { await_log(); }
	buffer& b = *wb_;
	deleted_since_.reserve(deleted_since_.size() + b.pending.size());  // a throw leaves no entry without its bit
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
			s.deleted.set(ord);  // a clone when a view shares them (shared-reader D3)
			++s.dead;
			deleted_since_.push_back({id, ord, freeze_number});  // the change list's site at a freeze (manifest-log D3)
		}
		s.deletes_dirty = true;
	}
	b.pending.clear();
	b.pending_keys.clear();
}

template <class Layout>
void basic_index<Layout>::flush() {
	require_outside_builds();
	await_log();
	if (!m_.generation && buffer_size()) { commit_empty(); }  // the first manifest before any data file
	freeze();
	while (!frozen_.empty()) {
		await_build(*frozen_.front());
		install_built();
	}
	if (permit_) { permit_.settle(); }
	assert(reserved_ == 0 && frozen_reserved_ == 0);  // every buffer's bytes are on disk now
	settle_storage();
}

template <class Layout>
void basic_index<Layout>::run_build(const buffer& b, build_job& j, const build_env& env) noexcept {
	{
		const build_mark mark{env.owner};
		try {
			if (env.inverting) {
				flush_active(b, j, env);
			} else {
				flush_documents(b, j, env);
			}
			j.state.store(build_job::built, std::memory_order_release);
		} catch (...) {
			j.error = std::current_exception();
			j.out.clear();
			j.files.clear();
			j.charges.clear();
			try {
				discard_outputs(*env.io, j);  // the space returns now; the rerun removes them again
			} catch (...) {
			}
			j.state.store(build_job::failed, std::memory_order_release);
		}
		j.state.notify_all();
	}
	env.owner->ended();  // wherever it ran: a worker, or the writer (parallel-ingest "Waits")
}

template <class Layout>
void basic_index<Layout>::discard_outputs(kronuz::journal::IO& io, const build_job& j) {
	for (const std::uint64_t id : j.ids) {
		io.remove(index_detail::segment_name(id));
		io.remove(index_detail::spill_name(id));
	}
}

template <class Layout>
void basic_index<Layout>::clear_attempt(build_job& j) {
	discard_outputs(*io_, j);
	sync_dir();
	j.error = nullptr;
}

template <class Layout>
void basic_index<Layout>::await_build(const buffer& b) {
	build_job& j = *b.job;
	for (;;) {
		auto s = j.state.load(std::memory_order_acquire);
		if (s == build_job::built) { return; }
		if (s == build_job::failed) {
			// The retry, with the freeze's ids: the partial files' removal is durable first.
			clear_attempt(j);
			j.state.store(build_job::queued, std::memory_order_relaxed);
			s = build_job::queued;
		}
		if (s == build_job::queued && j.claim()) {
			run_build(b, j, build_env_now());
			if (j.state.load(std::memory_order_acquire) == build_job::failed) { build_failed(b); }
			return;
		}
		if (s == build_job::running) { j.state.wait(build_job::running, std::memory_order_acquire); }
	}
}

template <class Layout>
void basic_index<Layout>::build_failed(const buffer& b) {
	const build_job& j = *b.job;
	sync_dir();  // the partial files' space returns once their removal is durable
	try {
		std::rethrow_exception(j.error);
	} catch (const space_error&) {
		throw;
	} catch (const std::system_error& e) {
		if (e.code().value() != ENOSPC) { throw; }
		throw space_error(e.code(), e.what());
	}
}

template <class Layout>
void basic_index<Layout>::start_build() {
	const std::shared_ptr<buffer>& b = frozen_.back();
	if (!build_group_) { return; }  // the flush point runs it
	// `sig` keeps env.owner alive for a build that outlives the index.
	build_group_->post([b, j = b->job, env = build_env_now(), sig = built_](const task::cancel_token&) {
		if (j->claim()) { run_build(*b, *j, env); }
	});
}

template <class Layout>
bool basic_index<Layout>::install_ready() {
	while (!frozen_.empty()) {
		const auto s = frozen_.front()->job->state.load(std::memory_order_acquire);
		if (s == build_job::failed) { return true; }
		if (s != build_job::built) { return false; }
		install_built();
	}
	return false;
}

template <class Layout>
bool basic_index<Layout>::over_stall() const {
	if (frozen_.empty()) { return false; }
	const std::uint64_t limit = buffer_limit(), held = frozen_bytes_ + active_bytes() + active_map_bytes();
	if (opts_.budget && opts_.budget->pressure()) { return held >= limit; }
	return held / 2 >= limit;  // held >= 2L, without 2L's overflow at an unlimited share
}

template <class Layout>
auto basic_index<Layout>::rotate() -> rotation {
	if (!build_group_) {
		refresh();  // no executor: the flush runs here, as it always has
		return rotation::ready;
	}
	return settle_builds(false);
}

template <class Layout>
auto basic_index<Layout>::drain_builds() -> rotation {
	if (!build_group_ || frozen_.empty()) { return rotation::ready; }
	return settle_builds(true);
}

template <class Layout>
auto basic_index<Layout>::settle_builds(bool all, std::uint64_t through) -> rotation {
	require_outside_builds();
	const writer_scope leased{*this};
	live();
	guarded([&] {
		await_log();
		if (!m_.generation && buffer_size()) { commit_empty(); }
	});
	const auto failed = [&] {
		// ENOSPC stalls the group as a no_space verdict does, its removal durable; resume() retries
		// it with the freeze's ids ("A failed build"). Any other error fences.
		build_job& j = *frozen_.front()->job;
		try {
			std::rethrow_exception(j.error);
		} catch (const std::system_error& e) {
			if (e.code().value() != ENOSPC) { fence(std::string("strata: a segment build failed: ") + e.what()); }
		} catch (...) {
			fence("strata: a segment build failed");
		}
		guarded([&] { sync_dir(); });
		j.reported = true;
		return rotation::stall;
	};
	if (!frozen_.empty()) {
		// The retry after resume(): on the writer, as a synchronous caller runs a queued build.
		const buffer& b = *frozen_.front();
		if (b.job->state.load(std::memory_order_acquire) == build_job::failed && b.job->reported) {
			guarded([&] { clear_attempt(*b.job); });
			b.job->reported = false;
			b.job->state.store(build_job::running, std::memory_order_relaxed);
			run_build(b, *b.job, build_env_now());
		}
	}
	if (install_ready()) { return failed(); }
	if (!all && !through && (freeze_owed_ || holds_rejected())) {
		const std::size_t before = frozen_.size();
		freeze();
		if (frozen_.size() != before) { start_build(); }
	}
	// Rule 4 (or every build, for a checkpoint): the writer runs queued builds itself, oldest
	// first, and waits only for ones a worker runs.
	// A seal's (through): its buffers, frozen at or before it.
	const auto owed = [&] {
		if (through) { return !frozen_.empty() && frozen_.front()->job->freeze_number <= through; }
		return all ? !frozen_.empty() : over_stall();
	};
	while (owed()) {
		const auto queued = std::find_if(frozen_.begin(), frozen_.end(), [&](const auto& f) { return (!through || f->job->freeze_number <= through) && f->job->claim(); });
		if (queued != frozen_.end()) {
			run_build(**queued, *(*queued)->job, build_env_now());
		} else if (frozen_.front()->job->state.load(std::memory_order_acquire) == build_job::running) {
			return rotation::wait;
		}
		if (install_ready()) { return failed(); }
	}
	charge();
	return rotation::ready;
}

template <class Layout>
void basic_index<Layout>::end_builds() noexcept {
	drop_builds();
	build_group_.reset();
}

template <class Layout>
void basic_index<Layout>::drop_builds() noexcept {
	for (const auto& b : frozen_) {
		build_job& j = *b->job;
		if (j.claim()) {
			// Never run: it ends failed, so a second drop (close's clear_buffer) does not wait on it.
			try {
				j.error = std::make_exception_ptr(index_closed("strata: a segment build dropped at close"));
			} catch (...) {
				j.error = std::current_exception();
			}
			j.state.store(build_job::failed, std::memory_order_release);
			j.state.notify_all();
			built_->ended();  // a checkpoint waiting for it looks again
		} else {
			while (j.state.load(std::memory_order_acquire) == build_job::running) { j.state.wait(build_job::running, std::memory_order_acquire); }
		}
		// A built buffer's files go: no edit names them.
		if (j.state.load(std::memory_order_acquire) == build_job::built) {
			j.out.clear();
			for (const auto& f : j.files) {
				try { io_->remove(f.first); } catch (...) {}
			}
			j.files.clear();
		}
	}
}

template <class Layout>
void basic_index<Layout>::install_built() {
	// Nothing may change a buffer a flush borrows from; later frozen buffers' builds may hold theirs.
	require_outside_builds();
	const std::shared_ptr<buffer> fb = frozen_.front();
	fb->lane.require_unpinned();
	if (wb_) { wb_->lane.require_unpinned(); }
	build_job& j = *fb->job;
	assert(j.state.load(std::memory_order_acquire) == build_job::built);
	// All or nothing: every allocation happens first, on locals and reserved capacity, and only
	// no-throw steps change the index, so a throw leaves the buffer frozen and built for the retry.
	static_assert(std::is_nothrow_move_constructible_v<sealed_segment> && std::is_nothrow_move_assignable_v<sealed_segment>);
	const std::size_t n = j.out.size();  // a segment per id, in id order
	const auto slot = [&](std::uint64_t id) {
		return std::size_t(std::lower_bound(j.out.begin(), j.out.end(), id, [](const auto& s, std::uint64_t x) { return s->ref.id < x; }) - j.out.begin());
	};
	// Each segment's deletes as the install leaves them: its own bits, shared until a delete clones them.
	struct landed {
		deleted_bits bits;
		std::uint64_t dead;
		bool dirty;
	};
	std::vector<landed> st;
	st.reserve(n);
	for (const auto& s : j.out) { st.push_back({s->deleted.share(), s->dead, s->deletes_dirty}); }
	// The deletes deferred to it, in the freeze order of the buffers that made them (rule 1). A
	// seal at or after its freeze takes its segments as they stand after the deletes tagged at or
	// below the seal's number (the seal table).
	const auto first_seal = std::find_if(seals_.begin(), seals_.end(), [&](const auto& s) { return s->freeze_number >= j.freeze_number; });
	auto seal_at = first_seal;
	std::vector<std::vector<sealed_segment>> taken;  // per seal from first_seal
	const auto take = [&](std::uint64_t below) {
		for (; seal_at != seals_.end() && (*seal_at)->freeze_number < below; ++seal_at) {
			auto& t = taken.emplace_back();
			t.reserve(n);
			for (std::size_t k = 0; k < n; ++k) { t.push_back({j.out[k], st[k].bits.share(), st[k].dead, st[k].dirty}); }
		}
	};
	std::vector<deleted_entry> since;
	since.reserve(j.deferred.size());
	for (const auto& [tag, r] : j.deferred) {
		take(tag);
		const auto at = landing(*fb, r);
		if (!at) { continue; }  // the plan left the document out
		landed& s = st[slot(at->first)];
		if (!s.bits.test(at->second)) {
			since.push_back({at->first, at->second, tag});
			s.bits.set(at->second);
			++s.dead;
		}
		s.dirty = true;
	}
	take(~std::uint64_t(0));
	// The active buffer's pending deletes naming it now name its segments.
	std::vector<std::pair<std::size_t, std::pair<std::uint64_t, ordinal_t>>> renames;  // pending's index, its new name
	pending_set keys;
	if (wb_ && !wb_->pending.empty() && !j.ids.empty()) {
		for (std::size_t i = 0; i < wb_->pending.size(); ++i) {
			const auto [id, ord] = wb_->pending[i];
			if (id != (j.ids.front() | frozen_copy)) { continue; }
			const auto at = landing(*fb, wbuf::ref_t(ord));
			if (!at) { fence("strata: install: a pending delete names a document the build left out"); }
			renames.push_back({i, *at});
			st[slot(at->first)].dirty = true;
		}
		if (!renames.empty()) {
			keys.reserve(wb_->pending.size());
			std::size_t r = 0;
			for (std::size_t i = 0; i < wb_->pending.size(); ++i) {
				const auto [id, ord] = r < renames.size() && renames[r].first == i ? renames[r++].second : wb_->pending[i];
				if (!(id & frozen_copy)) { keys.insert(pending_key(id, ord)); }
			}
		}
	}
	// Its files replace its reservation in the storage count (N4).
	index_detail::file_ledger::sizes fresh;
	for (const auto& [name, size] : j.files) { fresh[name] = size; }
	segs_.reserve(segs_.size() + n);
	deleted_since_.reserve(deleted_since_.size() + since.size());
	for (auto s = first_seal; s != seal_at; ++s) { (*s)->segs.reserve((*s)->segs.size() + n); }
	// From here on nothing throws.
	frozen_bytes_ -= j.bytes;
	ledger_.adopt(std::move(fresh));
	reserved_ -= j.reserved;
	frozen_reserved_ -= j.reserved;
	for (std::size_t k = 0; k < n; ++k) {
		open_segment& g = *j.out[k];
		g.build_owned = false;  // owner state from here on
		g.deleted = std::move(st[k].bits);
		g.dead = st[k].dead;
		g.deletes_dirty = st[k].dirty;
		// In id order, which the manifest requires: a merge scheduled after the freeze holds a larger id.
		const auto at = std::lower_bound(segs_.begin(), segs_.end(), g.ref.id, [](const auto& s, std::uint64_t x) { return s->ref.id < x; });
		segs_.insert(at, std::move(j.out[k]));
		if (k < j.charges.size()) { j.charges[k].settle(); }
	}
	if (n) { index_ranges(); }
	for (std::size_t i = 0; i < taken.size(); ++i) {
		auto& segs = first_seal[std::ptrdiff_t(i)]->segs;
		for (sealed_segment& e : taken[i]) {
			const auto at = std::lower_bound(segs.begin(), segs.end(), e.seg->ref.id, [](const auto& x, std::uint64_t v) { return x.seg->ref.id < v; });
			segs.insert(at, std::move(e));
		}
	}
	deleted_since_.insert(deleted_since_.end(), since.begin(), since.end());
	for (const auto& [i, to] : renames) { wb_->pending[i] = to; }
	if (!renames.empty()) { wb_->pending_keys.swap(keys); }
	fb->job.reset();
	frozen_.erase(frozen_.begin());
	settle_storage();
	changed();
}

template <class Layout>
auto basic_index<Layout>::landing(const buffer& b, wbuf::ref_t r) const -> std::optional<std::pair<std::uint64_t, ordinal_t>> {
	build_job& j = *b.job;
	if (j.ids.empty()) { return std::nullopt; }
	if (j.landings.empty()) {
		// Built once per install that needs it: each segment document's record,
		// built aside: a throw leaves the cache empty, never partial.
		std::unordered_map<const record*, std::pair<std::uint64_t, ordinal_t>> landings;
		const std::size_t n = inverting() ? (j.order.empty() ? j.newest.size() : j.order.size()) : j.docs.size();
		landings.reserve(n);
		if (inverting()) {
			std::unordered_map<ordinal_t, ordinal_t> at;
			for (std::size_t k = 0; k < j.order.size(); ++k) { at.emplace(j.order[k], ordinal_t(k)); }
			for (const wbuf::ref_t q : j.newest) {
				const record& x = b.lane.at(q);
				if (j.order.empty()) {
					landings.emplace(&x, std::pair{j.ids.front(), x.ordinal()});  // as is: its own ordinal
				} else if (const auto it = at.find(x.ordinal()); it != at.end()) {
					landings.emplace(&x, std::pair{j.ids.front(), it->second});
				}
			}
		} else {
			const std::size_t runs = j.ids.size();
			for (std::size_t k = 0; k < runs; ++k) {
				const std::size_t begin = n * k / runs, end = n * (k + 1) / runs;
				for (std::size_t i = begin; i < end; ++i) { landings.emplace(j.docs[i], std::pair{j.ids[k], ordinal_t(i - begin)}); }
			}
		}
		j.landings = std::move(landings);
	}
	const auto it = j.landings.find(&b.lane.at(r));
	if (it == j.landings.end()) { return std::nullopt; }
	return it->second;
}

template <class Layout>
void basic_index<Layout>::flush_active(const buffer& b, build_job& j, const build_env& env) {
	if (j.ids.empty()) { return; }  // no newest record: the freeze took no id
	auto& a = *b.inv;
	flush_charge run(env.budget);  // the flush's sort, scratch, and output, until published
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
	// keeps the buffer; the writer makes the removal durable, as write_unsynced does.
	const std::string name = index_detail::segment_name(id);
	auto file = env.io->create_exclusive(name);
	index_detail::file_sink sink(*file);
	try {
		index_detail::io_spill positions(*env.io, index_detail::spill_name(id), &run);
		a.buf.flush(header, order, builder_settings{&run, nullptr, env.structures, segment_policy<Layout>::stored_block, segment_policy<Layout>::stored_codec}, sink, positions);
		sink.finish();
	} catch (const std::system_error& e) {
		if (e.code().value() != ENOSPC) { throw; }
		file.reset();
		env.io->remove(name);
		throw space_error(e.code(), e.what());
	}
	files::segment_ref ref;
	ref.id = id;
	ref.identity = header;
	ref.size = sink.size();
	ref.doc_count = as_is ? a.buf.doc_count() : order.size();
	j.files.emplace_back(name, sink.size());
	j.out.push_back(streamed_segment(std::move(file), ref, env.load));
	j.charges.push_back(std::move(run));
	j.order = std::move(order);
}

template <class Layout>
void basic_index<Layout>::flush_documents(const buffer& b, build_job& j, const build_env& env) {
	if (j.ids.empty()) { return; }  // no newest record: the freeze took no id
	// The owner's lease from before `docs` points into the buffer to the end of the flush.
	const auto owner = b.lane.pin();
	flush_charge sorting(env.budget);
	std::vector<const record*> docs;
	docs.reserve(j.newest.size());
	for (const wbuf::ref_t r : j.newest) { docs.push_back(&b.lane.at(r)); }
	sorting.grow(docs.capacity() * sizeof(docs[0]));
	if (env.structures & format::bit::index_sort) {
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
		const build_mark mark{env.owner};  // a run's thread is inside the build too
		try {
			const std::size_t begin = docs.size() * k / runs, end = docs.size() * (k + 1) / runs;
			flush_charge charge(env.budget);  // on the run's own thread
			{
				// The writer's views into the buffer (stored records, keys) live as long as it does,
				// and the lease, declared before it, outlives it: the buffer cannot change under them.
				auto lease = b.lane.pin();
				basic_segment_writer<Layout> w;
				if (env.budget) { w.memory = &charge; }
				w.structures = env.structures;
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
				index_detail::io_spill positions(*env.io, index_detail::spill_name(ids[k]), &charge);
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
			files[k] = env.io->create_exclusive(names[k]);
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
		for (std::size_t k = 0; k < runs; ++k) {
			if (!files[k]) { continue; }
			files[k].reset();
			try { env.io->remove(names[k]); } catch (...) {}  // best effort: the failure is the news; the writer syncs
		}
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
		j.out.push_back(streamed_segment(std::move(files[k]), ref, env.load, &charges[k]));
	}
	j.charges = std::move(charges);
	j.docs = std::move(docs);
}

}  // namespace strata

namespace strata {

// strata::group's members of the index (parallel-ingest "Host API"): not for hosts.
template <class Layout>
struct group_access {
	using index = basic_index<Layout>;
	using rotation = typename index::rotation;
	// A flush_owed answer's flush point; and, before a checkpoint's capture, every frozen buffer's
	// build run or awaited and installed.
	static rotation rotate(index& ix) { return ix.rotate(); }
	static rotation drain_builds(index& ix) { return ix.drain_builds(); }
	// A checkpoint's two items (parallel-ingest "The group's driver"): item 1 seals at the applied
	// position; item 2, queued once the seal's builds ended, installs them, then writes its edit and
	// finishes. Entries apply between them. Its claim is a guard: the builds it finds have ended.
	static std::uint64_t seal(index& ix) { return ix.seal(); }
	static rotation settle_seal(index& ix, std::uint64_t e) {
		if (ix.frozen_.empty() || ix.frozen_.front()->job->freeze_number > e) { return rotation::ready; }
		return ix.settle_builds(false, e);
	}
	static void commit_sealed(index& ix, std::uint64_t e) { ix.commit_sealed(e); }
	// An image install ended the seal (D209): no seal pending at e, so item 2 commits and
	// publishes nothing.
	static bool seal_void(const index& ix, std::uint64_t e) {
		return std::none_of(ix.seals_.begin(), ix.seals_.end(), [&](const auto& s) { return s->freeze_number == e; });
	}
	// The seals pending: one at most outside a checkpoint's two items.
	static std::size_t seals_pending(const index& ix) noexcept { return ix.seals_.size(); }
	// The seal's builds, taken on the writer after seal(): a checkpoint waits off the writer until
	// every one ended (built or failed), reading only their states (parallel-ingest "Waits").
	using build_handle = std::shared_ptr<const typename index::build_job>;
	// None without an executor: nothing else runs a queued build, so item 2 runs them (serial).
	static std::vector<build_handle> seal_builds(const index& ix, std::uint64_t e) {
		std::vector<build_handle> out;
		if (!ix.build_group_) { return out; }
		for (const auto& b : ix.frozen_) {
			if (b->job->freeze_number <= e) { out.push_back(b->job); }
		}
		return out;
	}
	static bool ended(const std::vector<build_handle>& builds) noexcept {
		return std::all_of(builds.begin(), builds.end(), [](const auto& j) {
			const auto s = j->state.load(std::memory_order_acquire);
			return s == index::build_job::built || s == index::build_job::failed;
		});
	}
	// Builds ended. Read before rotate() or drain_builds(): a wait parks until it moves.
	static std::uint64_t builds_finished(const index& ix) noexcept { return ix.built_->finished.load(std::memory_order_acquire); }
	// Called on a builder's thread after each build ends, set before the first apply. The handle
	// outlives the index, so the notifier's target clears it whenever it goes (clear()).
	using notifier = std::shared_ptr<typename index::build_signal>;
	static notifier on_built(index& ix, std::function<void()> f) {
		const std::lock_guard l(ix.built_->mu);
		ix.built_->notify = std::move(f);
		return ix.built_;
	}
	// No call reaches the notifier's target once this returns.
	static void clear(const notifier& n) noexcept {
		if (!n) { return; }
		const std::lock_guard l(n->mu);
		n->notify = nullptr;
	}
};

}  // namespace strata
