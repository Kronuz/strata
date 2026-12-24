// Reclamation under power loss (design D4), on the document layout: seeded workloads with pins, releases, merges,
// and the default retention (no predecessor) run with 256-byte reclaim steps, so obsolete files are
// truncated over several commits, and power is lost after mutations across each. After
// every crash:
//   1. Every manifest on disk names only files that exist with its entry's size and
//      checksum, so recover --to any of them opens.
//   2. The reopened head's pinned manifests are on disk and intact.
//   3. The open succeeds; after reclaim() and a commit, every strata file on disk is named
//      by a manifest on disk, and a storage budget's permit covers the bytes on disk.
// STRATA_CRASH_POINTS sets how many crash points to cover per workload (default 400).
// With the argument `bg` the index has a host executor, so the deletes are posted to it and run
// between steps: power fails mid-delete, and the same three checks hold.
#include "kv_test.hh"

#include "strata/core/executor.hh"

#include <deque>
#include <random>
#include <set>

static const auto uuid_a = uuid_of("core-reclaim");

struct step {
	enum kind { apply, refresh, commit, checkpoint, release, merge } type = apply;
	transaction t;
	std::size_t merge_to = 0;
};

static document make_doc(std::mt19937_64& r, std::string_view key, view_storage& bytes) {
	document d;
	d.key = bytes.copy(key);
	d.stored = bytes.copy("doc " + std::to_string(r() % 1000) + std::string(200 + r() % 400, 'x'));  // larger than one reclaim step
	return d;
}

static std::vector<step> workload(std::uint64_t seed, std::size_t steps) {
	std::mt19937_64 r(seed);
	std::vector<step> out;
	auto key = [&] { return "Q" + std::to_string(r() % 25); };
	for (std::size_t i = 0; i < steps; ++i) {
		step s;
		const auto pick = r() % 100;
		if (pick < 6) {
			s.type = step::merge;
			s.merge_to = r() % 3;
		} else if (pick < 10) {
			s.type = step::refresh;
		} else if (pick < 22) {
			s.type = step::commit;
		} else if (pick < 26) {
			s.type = step::checkpoint;
		} else if (pick < 30) {
			s.type = step::release;
		} else {
			const std::size_t ops = 1 + r() % 3;
			for (std::size_t k = 0; k < ops; ++k) {
				operation o;
				view_storage& bytes = s.t.storage;
				switch (r() % 6) {
				case 0: o.type = operation::add; o.doc = make_doc(r, key(), bytes); break;
				case 1:
				case 2: o.type = operation::replace_key; o.key = bytes.copy(key()); o.doc = make_doc(r, o.key, bytes); break;
				case 3: o.type = operation::delete_key; o.key = bytes.copy(key()); break;
				case 4: o.type = operation::set_meta; o.meta_key = bytes.copy("m" + std::to_string(r() % 4)); o.meta_value = bytes.copy(std::string(300, 'v') + std::to_string(r())); break;
				default: o.type = operation::delete_docid; o.docid = 1 + r() % 40; break;
				}
				s.t.ops.push_back(std::move(o));
			}
		}
		out.push_back(std::move(s));
	}
	return out;
}

// What recover --to g checks, read-only: every segment generation g names, against its entry,
// read from the log holding it (manifest-log D8).
static std::string intact(fl::io& io, fl::filesystem& fs, std::optional<std::uint64_t> g) {
	try {
		const auto m = index_detail::read_state(io, g);
		for (const auto& [id, r] : m.segments) {
			const auto name = index_detail::segment_name(id);
			const std::string_view b = fs.view(name);
			if (b.size() != r.size) { return name + " size"; }
			if (format::decode_footer(b).toc_crc != r.footer_crc) { return name + " footer"; }
		}
	} catch (const std::exception& e) {
		return std::string("unreadable: ") + e.what();
	}
	return {};
}

int main(int argc, char** argv) {
	const bool bg = argc > 1 && std::string_view(argv[1]) == "bg";
	const std::uint64_t workloads = 12;
	const char* env = std::getenv("STRATA_CRASH_POINTS");
	const std::uint64_t max_points = env ? std::strtoull(env, nullptr, 10) : 400;
	std::size_t points = 0, bad_manifests = 0, bad_pins = 0, open_failures = 0, leftovers = 0, uncovered = 0, truncations = 0, manifests_checked = 0;
	for (std::uint64_t seed = 0; seed < workloads; ++seed) {
		const auto w = workload(seed + 31337, 160);
		const bool budgeted = seed % 2;
		auto options = [&](byte_budget* storage, executor* ex) {
			kv_index::options o;
			o.keyed = true;
			o.reclaim_step = 256;
			o.reclaim_slice = 1024;
			o.storage = budgeted ? storage : nullptr;
			o.background = ex;
			return o;
		};
		auto run = [&](kv_index& ix, inline_executor& ex) {
			std::deque<std::uint64_t> pins;
			std::uint64_t log = 0;
			std::size_t n = 0;
			for (const auto& s : w) {
				if (bg && n++ % 3 == 2) { ex.run(); }  // the posted deletes run between steps
				switch (s.type) {
				case step::apply: ix.apply(s.t, {++log, 1}); break;
				case step::refresh: ix.refresh(); break;
				case step::merge:
					if (s.merge_to) {
						ix.force_merge(s.merge_to);
					} else {
						ix.maybe_merge();
					}
					break;
				case step::commit: ix.commit(); break;
				case step::checkpoint: pins.push_back(ix.checkpoint()); break;
				case step::release:
					if (!pins.empty()) {
						ix.release(pins.front());
						pins.pop_front();
					}
					break;
				}
			}
		};
		std::uint64_t total;
		{
			inline_executor ex;
			fl::filesystem fs;
			fl::io io(fs);
			byte_budget storage(1ull << 40);
			auto ix = kv_index::create(io, options(&storage, bg ? &ex : nullptr), uuid_a);
			const auto base = fs.mutations();
			run(ix, ex);
			total = fs.mutations() - base;
			ix.close();
		}
		const std::uint64_t stride = total / max_points + 1;
		for (std::uint64_t at = 0; at <= total; at += stride, ++points) {
			inline_executor ex;
			fl::filesystem fs;
			fl::io io(fs);
			byte_budget storage(1ull << 40);
			{
				auto ix = kv_index::create(io, options(&storage, bg ? &ex : nullptr), uuid_a);
				fs.power_off_after(at);
				try {
					run(ix, ex);
				} catch (const std::exception&) {
				}
				ix.close();
			}
			fs.crash(seed * 7777 + at);
			// The newest log's head is intact: an obsolete log may name reclaimed files (D8).
			if (index_detail::log_holding(io)) {
				++manifests_checked;
				if (const auto why = intact(io, fs, std::nullopt); !why.empty()) {
					if (bad_manifests++ < 5) { std::printf("  workload %llu point %llu: the head names %s\n", (unsigned long long)seed, (unsigned long long)at, why.c_str()); }
				}
			}
			for (const auto& n : fs.list()) {
				if (auto p = index_detail::parse_name(n); p && p->type == index_detail::parsed_name::segment) {
					// A segment shorter than its footer claims was truncated by reclaim().
					try {
						(void)format::decode_footer(fs.view(n));
					} catch (const std::exception&) {
						++truncations;
					}
				}
			}
			try {
				byte_budget storage2(1ull << 40);
				auto ix = kv_index::open(io, options(&storage2, bg ? &ex : nullptr));
				for (std::uint64_t g : ix.manifest().pins) {
					if (const auto why = intact(io, fs, g); !why.empty()) {
						if (bad_pins++ < 5) { std::printf("  workload %llu point %llu: pinned %llu: %s\n", (unsigned long long)seed, (unsigned long long)at, (unsigned long long)g, why.c_str()); }
					}
				}
				ix.reclaim();
				ix.commit();
				ix.reclaim();
				for (int i = 0; bg && i < 3; ++i) {  // the posted deletes run and report
					ex.run();
					ix.reclaim();
				}
				std::set<std::string> named;
				std::uint64_t bytes = 0;
				// What the kept generations name: the head and the pins, each with its log (D8).
				auto keep = [&](std::uint64_t g) {
					named.insert(index_detail::manifest_name(*index_detail::log_holding(io, g)));
					for (const auto& [id, r] : index_detail::read_state(io, g).segments) { named.insert(index_detail::segment_name(id)); }
				};
				keep(ix.manifest().generation);
				for (std::uint64_t g : ix.manifest().pins) { keep(g); }
				for (const auto& f : fs.list()) {
					if (index_detail::parse_name(f)) { bytes += fs.view(f).size(); }
					if (!named.count(f)) {
						if (leftovers++ < 5) { std::printf("  workload %llu point %llu: %s left unnamed\n", (unsigned long long)seed, (unsigned long long)at, f.c_str()); }
					}
				}
				if (budgeted && storage2.used() < bytes) {
					if (uncovered++ < 5) { std::printf("  workload %llu point %llu: permit %llu < bytes on disk %llu\n", (unsigned long long)seed, (unsigned long long)at, (unsigned long long)storage2.used(), (unsigned long long)bytes); }
				}
				ix.close();
			} catch (const std::exception& e) {
				if (open_failures++ < 5) { std::printf("  workload %llu point %llu: open fails: %s\n", (unsigned long long)seed, (unsigned long long)at, e.what()); }
			}
		}
	}
	std::printf("  %zu crash points, %zu manifests checked, %zu truncated orphans seen\n", points, manifests_checked, truncations);
	const bool ok = truncations && !bad_manifests && !bad_pins && !open_failures && !leftovers && !uncovered;
	if (!ok) {
		std::printf("  damaged manifests %zu, missing or damaged pins %zu, failed opens %zu, unnamed files %zu, permit below disk %zu\n", bad_manifests, bad_pins,
			open_failures, leftovers, uncovered);
	}
	std::printf("reclaim%s: %s\n", bg ? " (background deletes)" : "", ok ? "ok" : "FAILED");
	return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
