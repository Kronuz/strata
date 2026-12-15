// basic_index's commit: the manifest log's edit, its roll-over and the durable writes behind it
#pragma once

#include "strata/core/index.hh"

namespace strata {

template <class Layout>
bool basic_index<Layout>::merge_output_unsynced() const noexcept {
	return applied_since_commit_ == 0 && std::any_of(segs_.begin(), segs_.end(), [](const auto& s) { return bool(s->unsynced); });
}

template <class Layout>
void basic_index<Layout>::commit() {
	const writer_scope leased{*this};
	live();
	await_log();
	guarded([&] { flush(); });
	publish_merges(false, false);  // none while a seal is pending (rule 6)
	if (opts_.auto_merge) { maybe_merge(); }
	// A seal and its complete back to back: it covers any pending seal (rule 5).
	seal_state s = seal_state_at(freezes_ + 1);
	prepare_commit(s);  // the input maps, outside guarded(): a failure leaves the index as refresh() does
	guarded([&] { commit_files(s); });
	finish_commit(nullptr);
}

template <class Layout>
void basic_index<Layout>::finish_commit(const seal_state* cut) {
	// The log moved: a failure from here fences, so a throw never hides a durable commit (SR4).
	durable([&] {
		if (!cut) {
			publish_point();
		} else if (pub_ && !fenced_) {
			// Rule 7: the seal's cut, never one older than the view published.
			if (!pub_->current || !(cut->scalars.applied < pub_->current->position_)) {
				const std::uint64_t changes = pub_->changes;
				publish_view(live_reads() ? build_view() : build_cut_view(*cut));  // live views hold the buffers: the live state is a cut
				pub_->published = std::min(changes, cut->changes);  // what the cut lacks publishes later
			}
		}
		free_views();
		retain();
		reclaim_files(opts_.reclaim_slice);
	});
	stage_checkpoint();
	if (cut) { guarded([&] { publish_merges(false, false); }); }  // finished meanwhile (rule 6)
}

template <class Layout>
auto basic_index<Layout>::seal_state_at(std::uint64_t e) const -> seal_state {
	seal_state s;
	s.freeze_number = e;
	s.edits = edits_;
	s.changes = pub_ ? pub_->changes : 0;
	s.scalars = cur_;
	s.applied_since = applied_since_commit_;
	s.segs.reserve(segs_.size());
	for (const auto& g : segs_) { s.segs.push_back({g, g->deleted.share(), g->dead, g->deletes_dirty}); }
	if (!meta_since_.empty()) { s.meta = std::make_shared<const std::map<std::string, std::string>>(meta_); }
	s.fields = fields_.size();
	s.attributes_owed = attributes_owed_;
	s.pending_pin = pending_pin_;
	s.pending_unpin = pending_unpin_;
	s.drop_pins = drop_pins_;
	return s;
}

template <class Layout>
std::uint64_t basic_index<Layout>::seal() {
	require_outside_builds();
	const writer_scope leased{*this};
	live();
	guarded([&] {
		await_log();
		if (!m_.generation && buffer_size()) { commit_empty(); }  // the first manifest before any data file
	});
	const std::size_t before = frozen_.size();
	const std::uint64_t last = freezes_;
	freeze();
	if (frozen_.size() != before) { start_build(); }
	if (freezes_ == last) { ++freezes_; }  // a number of its own: changes after the seal tag above it
	seals_.push_back(std::make_unique<seal_state>(seal_state_at(freezes_)));
	return freezes_;
}

template <class Layout>
auto basic_index<Layout>::sealed(std::uint64_t e) -> seal_state& {
	for (auto& s : seals_) {
		if (s->freeze_number == e) { return *s; }
	}
	throw std::logic_error("strata: no pending seal at that freeze number");
}

template <class Layout>
void basic_index<Layout>::commit_sealed(std::uint64_t e) {
	require_outside_builds();
	const writer_scope leased{*this};
	live();
	await_log();
	const auto at = std::find_if(seals_.begin(), seals_.end(), [&](const auto& s) { return s->freeze_number == e; });
	if (at == seals_.end()) { throw std::logic_error("strata: no pending seal at that freeze number"); }
	if (!(*at)->voided && !frozen_.empty() && frozen_.front()->job->freeze_number <= e) { throw std::logic_error("strata: a seal completes before its buffers install"); }
	std::unique_ptr<seal_state> s = std::move(*at);
	seals_.erase(at);
	if (s->voided || s->edits != edits_) {
		// A later edit covers it (rule 5), or an install voided it (D209): nothing to write, and
		// its cut is older than that edit's.
		guarded([&] { publish_merges(false, false); });
		return;
	}
	try {
		prepare_commit(*s);
		guarded([&] { commit_files(*s); });
	} catch (...) {
		seals_.insert(seals_.begin(), std::move(s));  // the next attempt completes it
		throw;
	}
	if (opts_.auto_merge) { maybe_merge(); }
	finish_commit(s.get());
}

template <class Layout>
void basic_index<Layout>::prepare_commit(const seal_state& sealed) {
	for (const auto& x : sealed.segs) {
		open_segment& s = *x.seg;
		if (x.dead == s.ref.doc_count) { continue; }  // commit_files drops it
		if (!s.facts_known) {
			s.learn_facts();
		} else if (x.deletes_dirty || s.failed()) {
			(void)s.seg();
		}
	}
}

template <class Layout>
auto basic_index<Layout>::figures_now(const seal_state& sealed) -> std::vector<live_figures> {
	std::sort(deleted_since_.begin(), deleted_since_.end());
	std::vector<live_figures> out(sealed.segs.size());
	std::size_t j = 0;
	for (std::size_t i = 0; i < sealed.segs.size(); ++i) {
		const sealed_segment& x = sealed.segs[i];
		const open_segment& s = *x.seg;
		const std::uint64_t id = s.ref.id;
		while (j < deleted_since_.size() && deleted_since_[j].id < id) { ++j; }
		live_figures& f = out[i];
		const auto head = m_.segments.find(id);
		if (head == m_.segments.end()) {
			// An installed record keeps its deletes and live length and has no body (D9).
			f.count = s.ref.doc_count - x.dead;
			f.length = !x.dead ? s.total_length : x.deletes_dirty ? live_length(s, x.bits) : s.ref.live_length;
			continue;
		}
		f.count = head->second.live_count;
		f.length = head->second.live_length;
		for (; j < deleted_since_.size() && deleted_since_[j].id == id; ++j) {
			if (deleted_since_[j].tag <= sealed.freeze_number) { f.fresh.push_back(deleted_since_[j].ord); }
		}
		if (!f.fresh.empty()) {
			const segment& sg = s.mapped();  // prepare_commit mapped it (D9)
			for (std::uint64_t o : f.fresh) { f.length -= std::min<std::uint64_t>(f.length, sg.length(o)); }
			f.count -= std::min<std::uint64_t>(f.count, f.fresh.size());
		}
		if (f.count != s.ref.doc_count - x.dead) { fence("strata: commit: a segment's deletes are not in the change list"); }
	}
	return out;
}

template <class Layout>
files::log_detail::scalar_values basic_index<Layout>::target_scalars(const seal_state& sealed, const std::vector<live_figures>& fig) const {
	namespace sc = files::log_scalar;
	const live_scalars& c = sealed.scalars;
	files::log_detail::scalar_values v{};
	v[sc::revision] = m_.revision + (sealed.applied_since ? 1 : 0);
	v[sc::last_docid] = c.last_docid;
	v[sc::next_segment] = c.next_segment;
	v[sc::applied_index] = c.applied.index;
	v[sc::applied_count] = c.applied.applied;
	v[sc::applied_term] = c.applied_term;
	v[sc::schema_version] = c.schema_version;
	v[sc::configured] = c.configured;
	v[sc::mask] = c.configured;
	for (std::size_t i = 0; i < sealed.segs.size(); ++i) {
		const open_segment& s = *sealed.segs[i].seg;
		v[sc::mask] |= s.structures;
		v[sc::min_version] = v[sc::min_version] ? std::min<std::uint64_t>(v[sc::min_version], s.version) : s.version;
		v[sc::max_version] = std::max<std::uint64_t>(v[sc::max_version], s.version);
		v[sc::doc_count] += s.ref.doc_count;
		v[sc::total_length] += s.total_length;
		v[sc::live_count] += fig[i].count;
		v[sc::live_length] += fig[i].length;
	}
	return v;
}

template <class Layout>
std::vector<std::uint64_t> basic_index<Layout>::target_pins(const seal_state& s) const {
	std::vector<std::uint64_t> pins = s.drop_pins ? std::vector<std::uint64_t>{} : m_.pins;
	if (s.pending_pin && !std::binary_search(pins.begin(), pins.end(), *s.pending_pin)) { pins.insert(std::upper_bound(pins.begin(), pins.end(), *s.pending_pin), *s.pending_pin); }
	if (s.pending_unpin) { std::erase(pins, *s.pending_unpin); }
	return pins;
}

template <class Layout>
files::log_segment basic_index<Layout>::entry_of(const sealed_segment& x, const live_figures& f) {
	const open_segment& s = *x.seg;
	files::log_segment e;
	e.id = s.ref.id;
	e.identity = s.ref.identity;
	e.size = s.ref.size;
	e.footer_crc = s.ref.footer_crc;
	e.doc_count = s.ref.doc_count;
	e.live_count = f.count;
	e.live_length = f.length;
	e.deleted = files::log_deleted::of_words(x.bits.data(), x.bits.size(), s.ref.doc_count);
	e.values_generation = s.ref.values_generation;
	e.attributes = s.ref.attributes;
	return e;
}

template <class Layout>
files::log_edit basic_index<Layout>::edit_now(const seal_state& s, const files::log_detail::scalar_values& target, const std::vector<std::uint64_t>& pins, const std::vector<live_figures>& fig) const {
	files::log_edit e;
	e.generation = m_.generation + 1;
	if (s.attributes_owed && *s.attributes_owed != m_.attributes) { e.attributes = *s.attributes_owed; }
	const auto head = files::log_detail::scalars_of(m_);
	for (unsigned i = 0; i < files::log_scalar::count; ++i) {
		if (target[i] != head[i]) {
			e.scalars |= 1u << i;
			e.values[i] = target[i];
		}
	}
	std::set_difference(pins.begin(), pins.end(), m_.pins.begin(), m_.pins.end(), std::back_inserter(e.pins_added));
	std::set_difference(m_.pins.begin(), m_.pins.end(), pins.begin(), pins.end(), std::back_inserter(e.pins_removed));
	const auto& segs = s.segs;
	for (const auto& [id, seg] : m_.segments) {
		const auto it = std::lower_bound(segs.begin(), segs.end(), id, [](const auto& x, std::uint64_t v) { return x.seg->ref.id < v; });
		if (it == segs.end() || it->seg->ref.id != id) { e.segments_removed.push_back(id); }
	}
	for (std::size_t i = 0; i < segs.size(); ++i) {
		const std::uint64_t id = segs[i].seg->ref.id;
		if (!m_.segments.count(id)) {
			e.segments_added.push_back(entry_of(segs[i], fig[i]));
		} else if (!fig[i].fresh.empty()) {
			e.deletes.push_back({id, fig[i].fresh, fig[i].count, fig[i].length});
		}
	}
	const std::map<std::string, std::string>& meta = s.meta ? *s.meta : m_.metadata;
	// Every key changed since the head, its sealed value against the head's: a key changed only
	// after the seal holds the head's value in the seal, and one changed before and after the seal's.
	for (const auto& [k, tag] : meta_since_) {
		const auto c = meta.find(k);
		const auto d = m_.metadata.find(k);
		if (c != meta.end()) {
			if (d == m_.metadata.end() || d->second != c->second) { e.metadata_set.emplace_back(k, c->second); }
		} else if (d != m_.metadata.end()) {
			e.metadata_removed.push_back(k);
		}
	}
	if (s.fields > m_.fields.size()) {
		e.fields_from = m_.fields.size();
		for (std::size_t i = m_.fields.size(); i < s.fields; ++i) { e.fields.push_back(fields_[i]); }  // the prefix never changes
	}
	return e;
}

template <class Layout>
files::log_state basic_index<Layout>::state_now(const seal_state& s, std::uint64_t g, const files::log_detail::scalar_values& target, std::vector<std::uint64_t> pins, const std::vector<live_figures>& fig) const {
	files::log_state c;
	c.uuid = s.scalars.uuid;
	c.generation = g;
	for (unsigned i = 0; i < files::log_scalar::count; ++i) { c.*files::log_scalars[i] = target[i]; }
	c.pins = std::move(pins);
	for (std::size_t i = 0; i < s.segs.size(); ++i) { c.segments.emplace_hint(c.segments.end(), s.segs[i].seg->ref.id, entry_of(s.segs[i], fig[i])); }
	c.metadata = s.meta ? *s.meta : m_.metadata;
	c.fields = fields_;
	c.fields.truncate(s.fields);
	c.attributes = s.attributes_owed ? *s.attributes_owed : m_.attributes;
	files::recount(c);
	return c;
}

template <class Layout>
void basic_index<Layout>::commit_files(seal_state& sealed) {
	// A segment whose documents were all deleted at the seal leaves without a merge; retention
	// frees its files. The live list drops it too: its live bits hold the sealed ones.
	std::vector<const open_segment*> gone;
	std::erase_if(sealed.segs, [&](const sealed_segment& x) {
		if (x.dead != x.seg->ref.doc_count) { return false; }
		gone.push_back(x.seg.get());
		return true;
	});
	if (!gone.empty() && std::erase_if(segs_, [&](const auto& s) { return std::find(gone.begin(), gone.end(), s.get()) != gone.end(); })) { changed(); }
	const auto& segs = sealed.segs;
	for (const auto& x : segs) {
		if (!x.seg->facts_known) { fence("strata: commit: a segment's facts are unknown"); }
	}
	// The log lists segments by increasing id, and its reader refuses any other order: a
	// regression fences before anything is written, whichever caller commits.
	for (std::size_t i = 1; i < segs.size(); ++i) {
		if (segs[i].seg->ref.id <= segs[i - 1].seg->ref.id) { fence("strata: commit: segments out of id order"); }
	}
	std::vector<kronuz::journal::File*> files;
	for (const auto& x : segs) {
		if (x.seg->unsynced) { files.push_back(x.seg->unsynced.get()); }
	}
	const std::vector<live_figures> fig = figures_now(sealed);
	const auto target = target_scalars(sealed, fig);
	std::vector<std::uint64_t> pins = target_pins(sealed);
	reopen_log();
	const bool forced = rollover_owed_ || !appender_;
	std::optional<files::log_edit> edit;
	std::string record;
	bool roll = forced;
	files::log_checked checked;
	if (!forced) {
		edit = edit_now(sealed, target, pins, fig);
		try {
			checked = files::check_edit(m_, *edit);  // the writer's edit is held to the reader's checks
		} catch (const corrupt_index& e) {
			fence(std::string("strata: commit: an edit the log refuses: ") + e.what());
		}
		record = files::encode_edit(*edit);
		roll = !files::log_within(checked.after, appender_->end_after(record.size()), log_edits_ + 1);
	}
	if (!roll || !roll_over(files, state_now(sealed, std::max(next_generation_, m_.generation + 1), target, pins, fig), forced)) {
		// The writer holds the reader's bound: past it, ENOSPC is the caller's, not an edit.
		if (roll && !files::log_within(checked.after, appender_->end_after(record.size()), log_edits_ + 1, 2)) {
			throw space_error(std::make_error_code(std::errc::no_space_on_device), "strata: commit: no space for the manifest log's rollover");
		}
		append_edit(files, *edit, record);
	}
	// Durable: the index's state follows the head, or the writer fences (SR4).
	// Only what the seal took goes: changes after it stay for the next edit (the seal table).
	durable([&] {
		const std::uint64_t e = sealed.freeze_number;
		for (std::size_t i = 0; i < segs.size(); ++i) {
			open_segment& s = *segs[i].seg;
			s.unsynced.reset();
			s.ref.live_count = fig[i].count;  // only the fields a commit changes: a merge reads the others
			s.ref.live_length = fig[i].length;
			if (s.dead == segs[i].dead) { s.deletes_dirty = false; }
		}
		std::erase_if(deleted_since_, [&](const deleted_entry& d) { return d.tag <= e; });
		std::erase_if(meta_since_, [&](const auto& k) { return k.second <= e; });
		applied_since_commit_ -= sealed.applied_since;
		if (pending_pin_ == sealed.pending_pin) { pending_pin_.reset(); }
		if (pending_unpin_ == sealed.pending_unpin) { pending_unpin_.reset(); }
		if (drop_pins_ == sealed.drop_pins) { drop_pins_ = false; }
		if (attributes_owed_ == sealed.attributes_owed) { attributes_owed_.reset(); }
		kept_files_[m_.generation] = names_of(m_, log_g_);
		++edits_;
	});
}

template <class Layout>
template <class F>
void basic_index<Layout>::durable(F&& f) {
	try {
		f();
	} catch (const index_fenced&) {
		throw;
	} catch (const std::exception& e) {
		fenced_ = true;  // first: the message's allocation may fail too
		fence(std::string("strata: durability failure: ") + e.what());
	}
}

template <class Layout>
bool basic_index<Layout>::roll_over(std::vector<kronuz::journal::File*> files, files::log_state c, bool forced) {
	const std::uint64_t g = c.generation;
	next_generation_ = g + 1;  // a failed attempt's name is never reused
	const std::string name = index_detail::manifest_name(g), tmp = name + ".tmp";
	const std::string bytes = files::frame_snapshot(c);
	std::unique_ptr<kronuz::journal::File> log;
	try {
		log = write_unsynced(tmp, bytes);
	} catch (const space_error&) {
		if (forced) { throw; }
		rollover_owed_ = true;  // the allowance holds S from now on (D8)
		return false;
	}
	files.push_back(log.get());
	durable([&] {
		io_->order_files_and_directory(files);
		reclaim_ordered_ = head_ordered_ = true;  // the heads so far, the queue's included
		io_->replace(tmp, name);
		ledger_.rename(tmp, name);
		sync_dir();
	});
	head_ordered_ = false;  // a new head: no point yet orders it
	// Durable: the new log is the head's.
	appender_.reset();
	log_ = std::move(log);
	appender_.emplace(*log_, c.uuid, g, bytes.size());
	m_ = std::move(c);
	log_g_ = g;
	log_end_ = bytes.size();
	log_edits_ = 0;
	rollover_owed_ = false;
	return true;
}

template <class Layout>
void basic_index<Layout>::commit_empty() {
	files::log_state c = m_;
	c.generation = std::max(next_generation_, m_.generation + 1);
	c.next_segment = cur_.next_segment;
	c.configured = c.mask = cur_.configured;
	files::recount(c);
	roll_over({}, std::move(c), true);
	kept_files_[m_.generation] = names_of(m_, log_g_);
}

template <class Layout>
void basic_index<Layout>::append_edit(std::vector<kronuz::journal::File*>& files, const files::log_edit& e, const std::string& record) {
	// The inherited tail and names go ahead of the edit: one record in flight (D3).
	if (inherited_owed_) { files.push_back(log_.get()); }
	if (!files.empty()) {
		io_->order_files_and_directory(files);
		reclaim_ordered_ = head_ordered_ = true;  // the heads so far, the queue's included
	}
	try {
		appender_->write(record);
	} catch (const std::system_error& x) {
		if (x.code().value() == ENOSPC && !appender_->broken()) { throw space_error(x.code(), x.what()); }
		throw;
	} catch (const std::exception& x) {
		if (appender_->broken()) {
			fenced_ = true;  // first: the message's allocation may fail too
			fence(std::string("strata: durability failure: ") + x.what());
		}
		throw;  // truncated back: the index is as it was
	}
	durable([&] { appender_->sync(); });
	inherited_owed_ = false;  // ordered ahead of the edit, durable with it
	head_ordered_ = false;  // a new head: no point yet orders it
	try {
		log_end_ = appender_->end();
		ledger_.track(index_detail::manifest_name(log_g_), log_end_);
		files::apply(m_, e);
	} catch (...) {
		fenced_ = true;
		fence("strata: commit: the head cannot follow its durable edit");
	}
	++log_edits_;
}

template <class Layout>
void basic_index<Layout>::reopen_log() {
	if (appender_ || !log_g_ || rollover_owed_) { return; }
	log_ = io_->open_existing(index_detail::manifest_name(log_g_));
	appender_.emplace(*log_, m_.uuid, log_g_, log_end_);
}

template <class Layout>
std::uint64_t basic_index<Layout>::live_length(const open_segment& s, const deleted_bits& bits) const {
	std::uint64_t n = 0;
	const segment& sg = s.mapped();  // prepare_commit mapped it (D9)
	for (ordinal_t o = 0; o < s.ref.doc_count; ++o) {
		if (!bits.test(o)) { n += sg.length(o); }
	}
	return n;
}

}  // namespace strata
