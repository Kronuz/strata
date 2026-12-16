# strata plan

Work proceeds in phases. The architect reviewer approves each gate before that phase's
work lands on `main`; it does not wait for approval to start (owner, 2026-10-17):

- **Build ahead.** Each phase, track, or design is implemented as soon as it is written,
  on its own branch in its own worktree (`phase4/*`, ...), with CI on every push. Branches
  are rebased onto `main` daily.
- **Reviews run alongside, in layers.** A design goes to a preliminary review as soon as it
  is written, and implementation starts at once, folding the preliminary findings in as
  they arrive. When the implementation is done, a full review covers the design and the
  code together; its findings become conditions on landing, checked at the gate. A
  rejection means rework on the branch, not a stop, unless a finding changes what the
  branch builds on. Reviews are pipelined: the reviewer takes the next design while the
  previous one is still being built.
- **Formats stay open until the first release (owner, 2026-10-20).** No user data exists in any
  strata format before the first release, so no format freezes before it. The current format
  carries a pre-freeze version; any byte change bumps it and re-pins the fixtures, and
  development indexes are rebuilt. A format change lands on proof like any change: fixtures,
  digest identity, decoder fuzzing, reference parity, a revert check, and a run-level benchmark
  with no row lost; only the decoder's safety (it reads untrusted bytes) gets a review. One
  freeze-readiness review happens once, before the first release that real data lives in. After
  release, formats are per segment (each segment records its version): a new format is a new
  writer, and every format keeps one window for the whole major: a build reads every version
  from release 1's to its own, writes in two steps (read first, write a release later), and
  refuses a version past its window by name with the bytes unchanged
  ([compatibility](mechanisms/compatibility.md); Xapiand's `docs/design/compatibility.md` D1, D2).
  Merges still rewrite old segments forward, with no flag day. Wire protocols follow the same rule.
- **Quick freezes before release (owner, 2026-10-20)** are checkpoints, not commitments: the
  pre-freeze version becomes the format's number (13, then 14, ...), the fixtures are re-pinned,
  the commit is tagged `format-N`, CI is green, and the ledger records it. No review and no
  promise that later formats read it before the first release; the next byte change starts N+1's
  pre-freeze series. Format 13's checkpoint follows the reproducible-seed change.
- **What waits.** Gate rows are measured on `main` commits
  only, so a branch makes functional claims, never performance claims, until it lands.
  Branch A/Bs under a hold the lead grants are evidence for a choice (an encoding, a step
  kept or reverted), never a gate row (owner, 2026-10-17, SYS-6).

## Owner decisions from the system review (2026-10-17)

From `docs/reviews/system-2026-10-17.md`:

- **SYS-2, peer identity.** Peers authenticate by public-key (SPKI) pins, in one peer
  transport design: Track C's D16, extended. Every design that names peer identity (Track C,
  the simulator's network, Xapiand's deferred transport D2 to D8, PKI) defers to it.
  consensus gains the SPKI form beside its certificate pins (additive); the decision and its
  reasons are shared with Detent in `Detent/docs/SHARED_LIBRARY_DECISIONS.md`.
- **SYS-3, wire versions.** A node talks to nodes one wire version back (N and N-1), so a
  cluster upgrades one node at a time. Track C accepts a version range; the simulator models
  the skew; Detent is asked not to freeze the wire format before Track C finishes it.
- **SYS-4, format 13 and points.** Format 13 may freeze with a reserved section kind for points
  (`bkd`) and its stated rule for adding one, so points arrive without a format 14. The
  bare-metal host is named when one exists (the M1 is retired).
- **SYS-6, measuring on branches.** As in "What waits" above.
- **Format 13's references (F13-R6, F13-R12).** The keys row is measured against keyed Lucene
  `-bp`, as Phase 3's disk rows are. Format 13 reserves section kinds for Track P's P8 (phrase
  prefilters), P14 (stored-field dictionaries), P18 (holes), and P20 (frozen indexes), each with
  the same adding rule as points, so none needs a format 14.
- **SYS-13, key-file modes (Xapiand).** A TLS key file at mode 0640 is accepted only when its
  group is the one the process runs as (for a root start, the group it drops to; otherwise
  its effective group); any wider mode is refused. This is
  stricter than Detent, which accepts group read for any group.
- **SYS-14, failover (Xapiand).** Promote the best live copy, even an empty one; restore the
  database-UUID check; the vote path gets a security review before landing.
- **Key scans (automata C5).** The `keys` reader scans from a lower bound, so a pattern with an
  empty literal prefix seeks instead of walking every key; layers' prefix-scan text follows it.
- **One automaton interface (automata O6).** strata's D5 interface is the one; fst's unused
  byte-level automaton interface is retired once automata lands.
- **Format 13's Q5 and Q6.** Bit 13 is reserved for chunked stored records (`stored_spans`, R19)
  under F23's adding rule. Bytes per point dimension stay up to 16, Lucene's maximum, as
  `limits.md` states: a limit is at least the largest of Lucene's, Tantivy's, and Xapian's, so
  the points format needs a mechanism for 128-bit values (IPv6), not a 64-bit cap.
- **SYS-8, journal backends.** Track C's T6 (fsyncs per second at 1,000 groups) runs before
  either backend is removed or built on further; the result is decided with Detent's
  maintainer.

## Names (owner, 2026-10-20; strata kept for the core)

- **strata**: the core library, an LSM-style segment store (this repository keeps it).
- **prospect**: the search library, Pruned Ranking Over Scored Postings with Early-terminating
  Cursor Traversal, at [Kronuz/prospect](https://github.com/Kronuz/prospect) since 2026-10-20,
  with its history (`docs/status/repo-split.md`). The search code, tests, fuzz targets, tools,
  harnesses, and records this plan names by path (`include/strata/search/`, `strata_engine`, now `prospect_engine`,
  `bench/phase2/`, `docs/gates/phase-2.md`, ...) are prospect's now; this plan and the shared
  documents stay here.
- **Elysian**: the product, Xapiand's successor: search, key-value and blob indexes in one server
  with one replication mechanism, chosen per index.
- A formal trademark search for Elysian is owed before any public release.

## Goals

1. **Beat every baseline by a considerable margin, and stay correct.** strata beats
   Lucene, Tantivy, Xapian, Elasticsearch, and Quickwit on query speed, indexing
   speed, memory, and disk space, by the margins of the ratchets below: by Phase 6,
   queries at ≤ 0.7× the faster engine's time, indexing at ≥ 1.3× its throughput,
   memory at ≤ 0.7× and disk at ≤ 0.8× the smaller engine's footprint. Each baseline
   runs in its fastest supported configuration (for Lucene, that includes document
   reordering). None of this costs correctness: pruned results equal exhaustive ones,
   scores match the oracle, and every gate re-proves both.
2. **Literature and novel design.** Every known technique that applies is evaluated:
   from published work, from the baselines, and from Xapian. strata also designs its
   own techniques where its format allows something the baselines cannot do. Each idea
   lands only with a before/after measurement, and stays only if it wins. Goal 2 is
   checked against Track P's list, which grows by review; each item ends in a
   `docs/perf/` entry with its four-axis table, kept or removed.
3. **Distributed-first.** The engine is designed for clusters of hundreds of
   thousands of nodes from the start, not retrofitted. It is fully featured like
   Elasticsearch and Quickwit: replicated, rebalanced, and queried across nodes. Every
   design decision states its behavior at that scale. [DISTRIBUTION.md](DISTRIBUTION.md)
   holds the design, and Xapiand's own design is adopted only where it holds up at that
   scale. Its UDP discovery and Raft give way to the consensus stack built for Detent.
4. **Test parity and coverage.** strata's tests cover everything the Lucene, Tantivy,
   and Xapian test suites cover, with measured coverage targets.
   [TESTING.md](TESTING.md) holds the inventory and the rules.
5. **Memory, tracked and minimized, with no garbage collector.** Memory is a
   must-win row at every gate, measured against every baseline (ARCHITECTURE.md,
   "Memory"). Nothing in strata, or in a library it uses, reclaims memory with a
   tracing collector, a collector thread, or deferred reclamation of unbounded work.
   Every object has an owner and is freed deterministically. Work that deletes
   obsolete files after merges, checkpoints, and log truncation is called
   reclamation: it runs in bounded slices, and its cost is measured like any other
   work.

## Ratchets

Each gate's targets on the four axes, measured as BENCHMARKS.md, "Ratchet rows",
defines them.

- **Baselines.** Each gate fixes its baseline set with pinned versions: Lucene,
  Lucene with document reordering (from Phase 3), Tantivy, and PISA (owner, 2026-10-17:
  strata must beat all three by a fair margin). Every engine runs the same corpus,
  analysis, positions, stored fields, norms, and keys (BENCHMARKS.md, "Equal content");
  PISA, which has no stored fields or keys and indexes offline, is the reference for
  query classes and postings bytes only. It has no indexing row: its offline batch build
  is not comparable with a live writer (owner, 2026-10-18). Phase 4's carried query rows
  close against Lucene, Lucene with reordering, and Tantivy, with PISA reported beside every
  row; PISA binds from Phase 6's ratchet (QG-R28, F13-R45), and format 13 keeps a place for
  every format-dependent part of PISA's lead.
- **Reference.** Per axis, the best figure in the set: the fastest engine per query
  class, the highest indexing throughput, the smallest memory and disk. strata meets
  every axis in one configuration.
- **Targeted runs.** Work iterates on small samples: indexing at about 100,000 documents,
  queries on a small sampled set, each run a few minutes. A 20,000-document dry run must
  give every engine a non-empty, non-failed result first; one that does not is a harness
  bug, fixed before anything is measured. A single-threaded run takes a light hold, not a
  strict one; only multi-threaded timing stops the host, and only for minutes.
- **Calibrate once, then only the fastest.** One calibration run measures every engine on
  the sample and names the fastest per row. Later runs time strata against that engine
  only, interleaved: beating the fastest beats the rest. It is also the drift anchor; if
  its time drifts past its calibrated spread, recalibrate. A new engine version or corpus
  means a new calibration.
- **Scale up once, when confident.** When the small sample passes, one larger confirmation
  (strata against the fastest only, sized for minutes, not hours) checks the result holds
  at scale; that is the gate row. Full-corpus runs never gate a phase. A row that fails is
  fixed and iterated small again.
- **Background work is measured under load.** Merges, renumbering, checkpoints and every
  other background task are judged at sustained ingest, never only alone: merges keep up
  with the indexing rate (segment count stays bounded), and their cost to foreground
  indexing throughput and query p99 is a row of its own. Work that cannot keep up is
  skipped or deferred by policy, never left to pile up as debt (owner, 2026-10-18: slow
  merges slow everything at the worst possible time, as garbage collectors do).
- **Every run times itself.** Each run records its phase times per engine (start, index
  open, warm-up, timed part, teardown) and its total, beside its results. A run's length is
  read from the last one, never estimated, and overhead that dwarfs the timed part is cut.
- **Passing.** Ratios are strata over the reference. Timed rows take the median of at
  least five interleaved trials (from Phase 3; the Phase 2 indexing row ran three)
  with the 95% bootstrap interval, and the interval's bound on the target's side meets
  the target: the upper bound for ≤ targets, the lower bound for ≥ targets. Queries are
  floor-subtracted. Disk rows are single exact measurements. A row that misses its
  target blocks its gate, unless it is carried.
- **Carried rows.** German may carry a row that misses its target, timed or disk, into
  Track P or the next format instead of blocking the gate, so that work orthogonal to the
  row proceeds. The gate records the row's measured ratio and gap, and names the work
  expected to close it. Every later gate measures it again with the current code, and the
  next phase's gate does not pass while a carried row still misses its original target.
  Carried at Phase 3 (2026-10-15): the query rows, while Phase 4 proceeds. Carried at
  Phase 3 (2026-10-16, German's call delegated: disk rows may carry): the term dictionary
  (1.36× keyed Lucene; the key section, D12) and the postings section if reordering (P1)
  leaves it above keyed `-bp`. Both close in **format 13**, which bundles every pending
  format change into one version: the key dictionary as its own section (D12), the
  query gap's skip entries (a fixed-width, impact-free level 0 for the count and
  advance paths, `docs/perf/query-gap-merged.md`), any postings encoding change P1
  leaves owed, and Phase 4's doc values, points, and optional sections. One design,
  one review, one set of fixtures and fuzz bases.
- **Margins.** "By the same margin" at Phase 7 means Phase 6's ratios against
  Elasticsearch and Quickwit: queries ≤ 0.7×, indexing ≥ 1.3×, memory ≤ 0.7×, disk
  ≤ 0.8×.

Every technique reports its effect on all four axes. One that wins an axis may not
push another past its ratchet, and a trade between axes is stated with both sides'
numbers.

### Query speed

| Gate | Every query class, every command |
|---|---|
| Phase 2 | ≤ 1.5× (≤ 2× blocks) |
| Phase 3 | ≤ 1.0× |
| Phase 4, Phase 5 | ≤ 1.0× on the classes they add |
| Phase 6 | ≤ 0.7× on every class |
| Phase 7 | The claimed system rows beat Elasticsearch and Quickwit by the same margin |

**Stretch (owner, 2026-10-16), not a gate:** the geometric mean over all classes and
commands at ≤ 0.5× the faster of Lucene and Tantivy, exact results only (`verify` and
oracle parity hold). PISA, on the gate VM, is the measured reference for what pruning,
quantized impacts, and reordering reach together; the candidates are in Track P (P1, P3,
P4, P5, P20, and P21's threshold seeding). Explored with the quick tier (BENCHMARKS.md,
"Tiers"); a candidate that reaches a gate is measured there in full.

### Indexing speed

| Gate | Single-thread throughput per index |
|---|---|
| Phase 2 | ≥ 1.0× Lucene, ≥ 0.8× Tantivy |
| Phase 3 | ≥ 1.0× the faster of Lucene and Tantivy |
| Phase 6 | ≥ 1.3× |

**Design target (owner, 2026-10-17):** indexing at ≥ 4.5× the faster baseline's throughput,
per index on one thread, now rather than by Phase 6. The rows above are floors a gate
must clear; every indexing design and experiment is judged against 4.5×, and one that
cannot reach it says what bounds it (memory bandwidth, I/O, the corpus's parse cost) with
numbers. Rewriting the indexing pipeline from scratch is allowed when that is what reaches
the target; the on-disk format still changes only through its design review (format 13).

**The workload is many indexes (owner, 2026-10-17):** thousands to millions of indexes per
host and tens of thousands open per instance, so a host's cores go to different indexes, not
to one. Indexing is measured per index on one thread, as throughput and CPU per document;
the many-index rows (`small-indexes.md`: memory, descriptors, mappings, and open time per
open index, and aggregate throughput with many indexes writing at once against the
baselines given the same cores) carry the weight. Parallelism adapts instead of being configured
(owner, 2026-10-18): an index's flush and merge work runs as tasks on the shared pool, so one
index alone on an idle host (a developer's laptop) uses every core, and many busy indexes
each get about one. The single-index row (one index, every core, against the baselines'
multi-threaded builders) stays, measured that way, with no thread setting.

### Memory

| Gate | Rows |
|---|---|
| Phase 2 | Recorded: indexing peak RSS, serving RSS with the index open, and heap bytes and allocations per query by class |
| Phase 3 | Indexing memory within the node budget plus 10%, and ≤ 1.0×; serving memory ≤ 1.0×; allocations per query do not grow with the number of matches (a property row, without a baseline) |
| Phase 6 | Indexing and serving memory ≤ 0.7×; zero heap allocations per query in steady state on the term, conjunction, disjunction, and phrase paths (per-core arenas and pools) |
| Phase 7 | Per-node memory for cluster state stated as a function of cluster size and measured at the scale contract; serving memory beats Elasticsearch and Quickwit by the same margin |

### Disk

Whole index after a full merge, and each section against its counterpart in each
engine, as BENCHMARKS.md's counterpart table places them. Natural bytes (no force merge,
each engine's own merging) are reported beside them.

| Gate | Rows |
|---|---|
| Phase 2 | Whole index recorded; postings ≤ 1.02× `.doc` |
| Phase 3 | Whole index ≤ 1.0×, and every section ≤ 1.0× its counterpart (the term dictionary's 1.5× target in the Phase 2 gate report is superseded) |
| Phase 6 | Whole index ≤ 0.8×, and every section ≤ 0.9× |
| Phase 7 | Bytes per document on disk, the journal included, beat Elasticsearch and Quickwit by the same margin |

## Every gate

- Tests passing under ASan and UBSan, and TSan where threads are involved.
- One CPU-hour of fuzzing, at the gate's commit, for each decoder and parser added or
  changed in the phase, with zero findings and a hang timeout; every other decoder's
  checked-in corpus replayed as a test.
- Readers that reject unknown format versions, and a fixture for every format change.
- Line and branch coverage of the phase's code (every file and function added or
  changed in the phase) at or above TESTING.md's targets, and that phase's rows of the
  test-parity inventory ported and passing.
- A statement, for each component the phase adds, of its behavior at the target
  cluster scale (DISTRIBUTION.md, "Scale contract").

Track items (C, P, and D) meet these for the code they add. Numbers follow the rules
in [BENCHMARKS.md](BENCHMARKS.md).

## Phase 0: baselines and evidence

- strata's Linux (8 vCPUs, 16 GB) and FreeBSD QEMU virtual machines, and `benchkit`'s
  interleaved-trial ratio runner.
- Benchmark harnesses for Xapian 2.x (direct, and driven Xapiand's way), Lucene, and
  Tantivy on Wikipedia and the Xapiand-shaped corpus; the Xapiand and Elasticsearch
  system-level harness with concurrent clients.
- A flame-graph profile of Xapiand's RESTORE and query paths, attributing time to
  Xapian calls versus host code.
- The offload hop cost on the current build: the same query inline versus offloaded.
- Light-query p99 under heavy load on current Xapiand (the Phase 6 baseline).
- The VM configuration and a measured in-VM fsync latency, recorded with every
  baseline.
- A dump of Lucene's FOR and PFOR postings on Wikipedia for the `bitpack` size target.
- A GPL-side oracle harness, outside the strata repository, recording Xapian vectors:
  `TermGenerator` output, `QueryParser` descriptions, stemmer vocabularies, BM25
  weights, `_percent`, and estimates.

Gate: reproducible baseline JSON for every system; the profile's attribution of the
ingestion gap; the measured hop cost.

## Phase 0.5: the Xapiand engine seam

- Every Xapian call in Xapiand goes through an engine interface, with Xapian as its
  first implementation. The interface is the authoritative inventory.

Gate: zero E2E assertion regressions against the pre-seam build (passing assertions
out of 303 requests); harness throughput within the noise band.

## Phase 1: foundation libraries

APIs frozen at the gate:

- `bitpack`: FOR encode and decode of a 128-integer block at a given bit width, delta
  decode with a base, PFOR with exceptions, VByte tails, the block header, and the
  no-wdf and all-ones flags.
- `fst`: sorted-input `Builder::insert(key, output)` and `finish()`; `get`, `floor`,
  range streams, `intersect(automaton)`.
- `docset`: the iterator concept (`doc`, `next`, `advance`, `cost`); dense and sparse
  sets; in-place AND, OR, ANDNOT; cardinality.
- `task`: `task<T>`, the scheduler and I/O concepts, yield with a budget, `when_all`,
  cancellation, and an Asio adapter in a separate target.
- The scorer iterator concept and the residency interface with a synchronous backend.
- CRC32C in its own library, `crc32c`, hardware-accelerated (SSE4.2, ARMv8), moved from
  `journal/codec.h`.

Tests:

- Round-trips for every bit width from 0 to 32 at every block position.
- Automaton intersection against brute force on 100,000 random patterns.
- `task`: executor affinity, cancellation at yield, exception propagation,
  10^6-deep symmetric transfer in constant stack, and 10^8 tasks with random
  cancellation under ASan, UBSan, and TSan.

Benchmark targets, each relative to a reference measured in the same run:

| Library | Target |
|---|---|
| Tails | `varint` tail size and decode speed against LEB128 and StreamVByte on the Wikipedia postings tails; a smaller encoding lands in `varint` |
| `bitpack` | Decode with delta at ≥ 90% of a reference SIMD-BP128/D1 (benchmark-only, never linked) and ≥ 3× scalar; encoded size within 2% of Lucene's on the same postings |
| `fst` | Lookup p50 within 2× an open-addressing hash map on the Wikipedia vocabulary at ≤ 25% of its bytes; build rate and bytes per term reported against a front-coded sorted array |
| `docset` | Within 1.2× of CRoaring (benchmark-only) on AND, OR, ANDNOT, and iteration for densities 10^-6 to 0.5 |
| `task` | Create, await, and destroy of a no-op task ≤ 30 ns with zero `malloc`; yield-and-resume through the Asio binding ≤ 1 µs p99 on an idle loop |

## Phase 2: single-segment engine

- In-memory segment writer and flush; the segment file with term blocks, postings,
  positions, and lengths.
- Segment reader on the residency interface; term, boolean, phrase, and near queries;
  BM25 with Xapian's formula and a Lucene-compatible BM25 for equal-scoring
  comparisons; block-max MaxScore and WAND; top-k collection; exact counting.
- `termdict`: the block-tree term dictionary over `fst`.
- The Xapian-compatible analyzer for text fields, checked against the oracle vectors.
- Scorer contract additions: the minimum competitive score passed into nested scorers;
  64 KiB region checksums reaching `residency`.

Gate (the harness's query classes; the per-class reference is the faster of Lucene
and Tantivy; ratios are reported both raw and with the pipe floor subtracted, as
BENCHMARKS.md defines it):

- Xapian is a floor: must win on every class and on single-thread indexing.
- `TOP_10`, `TOP_100`, `TOP_1000` (Lucene-compatible BM25): within 1.5× of the
  reference per class, or the gap explained before Phase 3; a class beyond 2× blocks the
  gate.
- `COUNT` and `TOP_100_COUNT`: within 1.5× of the reference per class.
- The term class gains 200 single-term queries drawn from the vocabulary, stratified
  by document frequency (rare, medium, frequent).
- Single-thread indexing: ≥ 1.0× Lucene and ≥ 0.8× Tantivy with equal settings
  (positions on, matching stored fields), measured from Phase 0 single-thread runs of
  both; Phase 3 ratchets to ≥ 1.0× Tantivy.
- Postings size: the whole postings section ≤ 1.02× Lucene's `.doc` on Wikipedia.
- `termdict` exact lookup (present and absent keys): ≤ 1.0× Lucene's `seekExact`.
- Relevance parity on text fields: identical boolean match sets against the oracle;
  identical BM25 top-10 without deletes with relative score error ≤ 1e-9.

## Phase 3: index lifecycle

- Multiple segments, snapshots, refresh, commit manifests, tiered merges.
- Primary keys, docids, updates, deletes, versions, the live version map, metadata,
  atomic batches with cancel, the node-wide memory budget.
- Deterministic `apply`, `checkpoint`, and `install`; a logical-content digest.
- `faultfs`.
- **Format 12**, one version for all of Phase 3's format work, frozen before merge
  code, with its fixture and a test that format 11 is rejected: `pk_filter`,
  `versions`, and the docids section; a docids kind for reordered segments (a
  per-segment flag, a permutation, and a sorted docid-to-ordinal index; the
  equal-bound tie skip applies only to docid-ordered segments), so merges can reorder
  (P1) while flushes keep docid order; the stored section's largest frame; the term
  dictionary's redesign (P12); the postings change the disk row needs; and the
  verified-region size (P15), recorded in the table of contents.
- **Track P items committed to Phase 3**, each against the gap it closes (the gap
  table in `docs/reviews/plan-amendments.md`, A29, re-measured with Lucene with
  reordering before the first lands):
  - Intersection and negated classes: P2, P7, P9.
  - Phrases: P8, and P5 with its disk cost stated.
  - `intersection_union`: block-max WAND for nested disjunctions (review C7).
  - Frequent terms: the frontier cost (review C15) and P3.
  - Every class: P6, since per-segment term lookups and scorer setup multiply with
    segments.
  - Disk and serving memory: P1, P12, P13, P15.
  - Indexing: a profile of the Phase 2 writer and the design's D18 measurement, before
    buffer code.
- **Tools at Phase 3's start:** Lucene with reordering in the harness, an
  allocation-counting build, the cgroup memory tool, and a runner that scores all four
  axes (`benchkit`).
- **Conditions from the Phase 2 gate** (`docs/reviews/phase-2-gate.md`): C1–C3, C5,
  C7, C9, and C13–C16 by their stated points; C14's `verify` (ordinals, both scoring
  schemes) lands before any query-path change.

Gate:

- Power-loss injection at every barrier of a randomized workload, across at least
  10,000 crash points, with zero acknowledged-write loss and zero inconsistent opens.
- The digest is equal across two replays.
- Write amplification reported against Lucene's tiered policy at equal segment
  budgets; many-index indexing must-win rows (one thread per index).
- Disk full: fail-closed writes, no corruption, recovery once space returns.
- The Phase 3 rows of every ratchet (query speed, indexing speed, memory, disk),
  queries on multi-segment indexes both after merging and before it; `verify` and
  `parity` on multi-segment indexes.
- Coverage targets and the test-parity inventory's Phase 2 and Phase 3 rows.

## Track C: consensus gaps (parallel with Phases 1–3)

Track C changes `cluster/consensus`, `cluster/journal`, and `cluster/completion`,
which Detent depends on and which `~/code/Detent/docs/LIBRARY_BOUNDARIES.md` plans to
split into `completion`, `journal`, and `consensus` repositories, with Detent's TLS
peer transport moving into `consensus`. Track C starts after coordination with the
Detent work, and lands in whichever repositories exist at that point. C4 reuses the
Detent peer transport instead of writing a new one.

Ordering against the Detent split plan's steps:

- Design work and Linux NVMe measurements start now.
- Track C code starts after split steps 1–2 (`metrics`; the `completion`,
  `journal`, and `consensus` repositories and the `kronuz::consensus` rename).
- C4 starts after step 3 (the peer transport in `consensus`).
- Phase 3's memory budget takes `ledger`'s shape and switches to it when step 5 lands;
  strata does not extract `ledger`, since that changes code Detent owns.
- strata uses `consensus` for every authority: the root, the placement groups, and the
  shard groups. Step 10 decides only whether `cluster` keeps `cluster::Raft` for its
  other consumers, by LIBRARY_BOUNDARIES' measurements.
- From `ledger`, strata takes only the capacity and permit core. Detent's retirement
  runtime destroys owners on a cleanup thread, which Goal 5 forbids; strata asks the
  Detent work for it as a target of its own that neither `completion` nor strata links,
  before step 5's API is fixed. Goal 5's audit of `completion`, `journal`, and
  `consensus` lands before Phase 3R adopts them.

- C1: membership changes and voter roles (learners, optional witness).
- C2: multi-group design and prototype: one journal per core, group commit across
  groups, coalesced heartbeats, quiescent groups, forced checkpoints for laggards.
  Measure fsyncs per second per node at 1,000 groups.
- C3: repair at or below the commit cursor.
- C4: stream transport with flow control (TLS before production).
- C5: a deterministic simulation harness with a linearizability checker.

Gate per item: tests and measurements in the `consensus` and `journal` repositories,
reviewed by the architect. The design is `docs/design/track-c.md`.

- **Before Phase 3R:** a bare-metal machine (BENCHMARKS rule 4), still to be named: the M1 Pro
  first chosen is retired (SYS-4). Under macOS, `F_FULLFSYNC` is the durable barrier for every
  engine; where frequency is not pinnable, more interleaved trials instead. It also makes
  arm64 a first-class target: strata and its libraries build and pass there, and the
  SIMD paths (bitpack, hashes, fusefilter) get NEON or portable fallbacks measured
  against x86. Linux-only rows stay in the gate VM.

## Track P: performance research (parallel, every phase)

Each item states the query class or footprint it targets, lands behind a measurement
on the gate VM of all four axes (query speed, indexing speed, memory, and disk; before
and after, interleaved, at least five trials, on a small targeted sample, against the
fastest baseline),
and must keep `verify`
(pruned equals exhaustive on every gate query) and oracle parity green. An item that
does not win is recorded with its numbers and removed.

From the literature and the baselines:

- P1: document reordering by recursive graph bisection at merge time (Dhulipala et
  al., 2016), measured against Lucene's own `-bp` configuration.
- P2: SIMD intersection of decoded blocks and galloping across blocks (Lemire et al.,
  2016); SIMD rank and select in bitset blocks.
- P3: variable-size blocks for block-max pruning (Mallia et al., 2017), and
  impact-ordered evaluation for top-k on long lists (anytime ranking, Mackenzie et
  al., 2022), on document-ordered postings.
- P4: partitioned Elias-Fano and Roaring containers as alternative block encodings,
  chosen per block by size and decode cost.
- P5: next-word (common-grams) positional entries for frequent word pairs (Williams
  et al., 2004), with their index-size cost stated.
- P6: prefetching and cache-line layout of skip data, huge pages for pinned
  dictionaries, and the per-query fixed cost (term open, dictionary lookup, region
  verification) measured and cut.

strata's own:

- P7: membership probes on dense terms: a candidate tests a bitset block, or a full
  bitmap for the highest-df terms, in O(1) instead of advancing and decoding.
- P8: phrase prefilters: per-block summaries of which frequent pairs occur adjacent,
  checked before any position decodes.
- P9: a cost-based planner choosing leapfrog, windows, probes, or bitmap AND per
  clause from measured unit costs (the conjunction model in `prefer_windows`
  generalized).
- P10: distributed threshold sharing: shards exchange the running k-th score during a
  query, so every shard prunes against the global threshold, not its local one.
- P11: count and aggregation answers from per-segment statistics and sketches where
  exact, extended to cross-shard plans.
- P21: threshold seeding: each term's k-th best score for k = 10, 100, and 1,000,
  stored at merge, so a top-k query starts pruning at its first posting (the threshold
  estimation literature; measured against PISA, which does the same).

Footprint (disk and memory):

- P12: the term dictionary: offsets relative to the block's first term, an inline
  form for single-posting terms, statistics elided when implied (cf equal to df),
  and shared-prefix and suffix compression measured against `.tim` plus `.tip`.
- P13: positions: per-block choice among FOR, PFOR, and Elias-Fano, and position
  deltas within a document coded against the document's length.
- P14: stored fields: dictionary-trained zstd per segment and block sizes tuned for
  fetch latency against size.
- P15: serving memory: what stays pinned (dictionary indexes, skip data) against
  what stays mapped, chosen per segment by access rate, and per-query arenas
  sized from the planner's estimate.

Reclamation (`docs/perf/reclamation.md`):

- P16: deletion affinity: merges of adjacent age and similar size, so documents
  deleted in age order leave whole segments to drop without a rewrite.
- P17: rebase copy: merges copy postings blocks with no deleted document verbatim,
  rewriting only the block base.
- P18: holes for deleted stored records (`fallocate(PUNCH_HOLE)`, `F_PUNCHHOLE`,
  `fspacectl`) instead of rewrites, with verified regions inside a hole marked.
- P19: off-core reclamation: stepped removal and `munmap` on the background I/O
  thread, rate-limited, measured by foreground p99 on every platform.

Every Track P measurement covers Linux, FreeBSD, and macOS, on x86_64 and arm64, and an
item stays only if it wins, or at least does not lose, on all of them.

Gate per item: its before/after table in `docs/perf/` and the architect's review.

- P20: frozen indexes (`docs/design/frozen-index.md`): a freeze that rebuilds an index as
  one reordered segment with quantized impacts, exact block bounds, and a static key hash,
  and an unfreeze that makes it writable again; measured against the same index unfrozen
  and against PISA. Single-node half after Phase 3's gate; cluster half (read replicas,
  object storage) after Phase 3R and Track D6.

## Track D: distribution (parallel, from Phase 3)

[DISTRIBUTION.md](DISTRIBUTION.md) is the design. Track D builds it in a
deterministic cluster simulator first and on real nodes second.

- D1: the scale contract and a deterministic simulator of at least 100,000 nodes and
  10^7 shards (time, network, disks, and failures simulated), shared with Track C's
  harness.
- D2: membership and failure detection by SWIM-style gossip over Detent's peer
  transport. Xapiand's UDP multicast discovery and its UDP Raft are not carried
  forward.
- D3: a partitioned placement authority: a small strict-consensus root and placement
  groups that each own a range of indexes; rebalancing, draining, and rack- and
  zone-aware replica placement; per-index placement strategies (count, fraction, all,
  constraints, follow, affinity groups) and adaptive locality copies
  (`docs/design/placement-strategies.md`).
- D4: index namespaces: Xapiand's index per path, mapped to shards and groups, with
  aliases and resharding by split.
- D5: the query path at scale: fan-out trees with aggregator tiers, mergeable partial
  results, global statistics, P10's threshold sharing, partial results under
  timeouts, and hedged requests.
- D6: storage tiers: local segments, and immutable segments on object storage with
  stateless searchers (Quickwit's model) for cold indexes.
- D7: the blob store: whether Xapiand's Haystack-style volumes stay inside the node
  or become a separate service (DISTRIBUTION.md, "Open decisions").
- D8: rolling upgrades with mixed versions, and wire and format compatibility rules.

Order and dependencies: D1 is designed with Track C's C5 under one owner; D2 follows
the membership-transport decision (DISTRIBUTION.md, "Open decisions"); D3 follows C1
and C2; D5 and D6 follow Phase 3's manifests and snapshots; D7 lands before Phase 7. A
test cluster of at least 30 nodes exists before Track D's first gate.

D1's fidelity tiers: membership and placement at full scale; shard groups as abstract
state machines at full scale; full Raft groups and journals at a stated smaller scale;
the hardware each tier runs on is stated with its results.

Gate per item: the simulator's runs at the scale contract (no acknowledged loss, no
split placement, bounded convergence and fan-out latency), measurements on a real
cluster of at least 30 nodes, and the architect's review.

## Phase 3R: replication groups

Starts after C1–C4 pass, which places it after split steps 1–3, and once Phase 3's
lifecycle rows pass (power loss, digest, disk full, fuzzing, sanitizers, coverage).
Phase 3's ratchet rows run in parallel and gate Phase 4.

- `strata::group`: journal checkpoints reference strata manifests; consistency modes;
  document-mode replication; repair; scrubber.

Gate:

- At least 10^7 simulated steps over at least 1,000 seeds each for 3 and 5 voters,
  with crashes, power loss at every barrier (journal, segment, manifest), partitions,
  clock skew, membership changes, and corruption of every file class.
- The linearizability checker passes over write and get-by-id histories.
- Zero `quorum`-acknowledged loss; zero served corruption; replica rebuild after disk
  loss.
- Quorum-ack ingest against Elasticsearch 8.x with one replica, with one sequential
  client and with 16 concurrent clients; p99 acknowledgement latency on the bare-metal
  machine's NVMe (`F_FULLFSYNC`);
  fsyncs per second per node at 1,000 groups within budget.

## Phase 4: structured data

- Ordered numeric keys (a fixed-width map in strata's format code, not a library),
  the slot table, doc values by slot, `bkd` (1-D, 2-D interval, and what geo keeps), a
  geo index chosen by measurement, scored filters, computed sort keys, collapse,
  exhaustive mode, estimate triples, `_percent`, delete by query
  (`docs/design/phase-4.md`).
- Aggregation collectors (Xapiand's metrics and buckets, nested, and term-list based
  `_terms`), exact across shards.
- From `docs/design/workload-profiles.md`, items 1–3, which Xapiand needs regardless:
  the key dictionary as its own section, optional sections per segment, and real-time
  get, in format 13 with doc values and points.

Gate: Phase 3's ratchet rows (they gate Phase 4, since Phase 3R does not wait for
them); filtered, sort, range, geo, and aggregation classes must win against Xapian
and reach ≤ 1.0× of the faster of Lucene and Tantivy; operator parity against oracle
vectors; aggregations equal across one shard and many (DISTRIBUTION.md, "Query").

## The `document` profile gate (after Phase 4)

strata's lifecycle core as a key-value engine, against RocksDB
(`docs/design/rocksdb-survey.md`, owner decisions). It needs standalone durability
through the turn log, format 13's ordered `keys` section, and snapshot publication.

Gate: the key-value ratchet family on db_bench's workloads and YCSB A–F, at data that
fits, 2×, and 10× an equal memory limit, under each durability tier, on all four axes
(throughput and latency percentiles, memory, disk and write amplification, CPU per
operation), on Linux and FreeBSD, and arm64 before Phase 3R's next gate; RocksDB pinned,
on its fastest configuration per value-size class. Targets follow the Ratchets' shape:
≤ 1.0× its time and ≥ 1.0× its throughput at this gate, the Phase 6 margins after.

## Phase 5: analysis and query language long tail

- All Snowball languages, CJK n-grams, ICU plugin, UAX #29 analyzer.
- `automata`: wildcard, prefix, fuzzy.
- `queryparser`.
- Relevance-feedback expansion.

Gate: prefix, wildcard, fuzzy, and expansion classes must win against Xapian and
reach ≤ 1.0× of the faster of Lucene and Tantivy; per-language stemmer vocabularies
equal to Xapian's; `queryparser` vectors pass.

## Phase 6: async backends and tuning

- io_uring and POSIX AIO residency backends; the verified block cache; scheduling
  tuning.

Gate: reactor p99 stall ≤ 1 ms under the mixed heavy and light load; light-query p99
under heavy load ≤ 2× its unloaded p99 plus 1 ms (against the light-query
p99 under offload that Phase 0 measures); major reactor faults per 1,000 queries ≤ 1
with the index at twice RAM; the Phase 6 rows of every ratchet: queries ≤ 0.7×,
indexing ≥ 1.3×, memory ≤ 0.7×, and disk ≤ 0.8×.

## Phase 7: Xapiand integration

- **7a.** Strata behind the seam at `rf = 1`, with Xapiand's WAL.
- **7b.** Shards become groups: the journal replaces the WAL, the group replaces the
  replication protocol and `ELECT_PRIMARY`, placement moves to the consensus
  authority, the shard RPC replaces the remote protocol, and the HTTP API exposes
  `ack`, `read`, and `refresh`.
- **7c.** Xapiand's blocking primitives become asynchronous (pool checkout, storage
  reads, fsyncs, schema locks, Lua), and the offload pools are removed.
- **Throughout (owner, 2026-10-19):** every Xapiand change looks for generic pieces to extract
  into the foundations libraries (catalog first; cpp-libraries `docs/REFACTORING-DIRECTIVES.md`), and each
  piece removed gets a row in Xapiand's `docs/dev/extraction-ledger.md`: lines deleted against glue
  added, how it was reduced, what stays and why, and the proof nothing was lost.

The gate splits in two (owner, 2026-10-29), so a single-node, Xapian-free release ships
before distribution:

- **Single-node gate (7a and 7c), then Phase 8.** Zero E2E regressions on strata;
  `harness/wal_recovery_check.sh` passes; no offload pool left; 7c's own rows (its design). Phase 8
  and the release follow it at `rf = 1`.
- **Distribution gate (7b).** `harness/cluster_check.sh` and a power-loss replacement for
  `harness/wal_recovery_check.sh` pass; the harness beats current Xapiand on every row, and
  Elasticsearch and Quickwit on the claimed rows (ingest, search, and aggregation at 3, 30, and
  at least 300 nodes); Track D's scale gates pass.

## Phase 8: removal

- Remove `src/xapian/` and every Xapian reference.
- Replace GPL files outside it: `sortable_serialise` (with the 8-byte map of
  `docs/design/phase-4.md`, D3a, in Xapiand's own MIT code),
  `remote_protocol_views` (with the shard RPC), `xapian.h`, and the `pack.h`
  include in `remote_protocol_service.h`.
- Rename the project. "Xapiand" means a Xapian daemon, so the name stops making sense
  once Xapian is gone. The rename covers the repository, binary, CMake project,
  Homebrew formula, documentation site, and the `XAPIAND_*` identifiers; the old name
  stays as a redirect, and the HTTP API keeps its routes.

Gate: clean build without Xapian; all suites green; a license audit of every
dependency.

Before removal, one closing benchmark runs once on every axis (indexing, queries, disk,
memory), in two pairs (owner, 2026-10-18):

- The engines alone: strata against Xapian 2.1.0.
- End to end: Xapiand on Xapian against Xapiand on strata, through the HTTP API, the
  number Xapiand's users will see.

Xapian is otherwise left out of iteration runs.

## Recovery tooling (after the engine is complete)

German, 2026-10-18: a search engine without tooling to heal or recover corrupted data is
bad. Today's engine detects damage (checksums, `check()`, `heal()` reporting a segment)
and replication repairs from other voters; there is no operator tool. This track builds
one `strata` command-line tool:

- **Inspect:** a manifest's segments and sections, and every checksum, with the exact
  byte range that failed.
- **Verify:** a whole index, offline or against a live one, read-only.
- **Salvage:** read every intact document out of a damaged segment (stored records,
  keys, versions) and report the ones that are lost, by docid and key.
- **Rebuild:** re-index salvaged documents into a new, clean index; rebuild derived
  structures (postings, term dictionary, norms) from stored records; drop only what
  can't be recovered.
- **Restore from elsewhere:** a replica, the journal, or a checkpoint, when one exists.

Gate: corruption of every file class at every offset in a fuzzed sweep; the tool never
crashes, never writes into the damaged index, and recovers every document whose stored
record is intact.
