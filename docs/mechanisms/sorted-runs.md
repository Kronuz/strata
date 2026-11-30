# Sorted runs

How the merge policy keeps a segment that overlaps no other segment out of the tiers, so a
sequential load is written once by its flush and never rewritten by size (rocksdb-parity D9), and
how a lookup finds the one run that can hold a key. The code is `merge_policy::settled`,
`cap_runs` and `find_merges` in `include/strata/core/merge_policy.hh`, `basic_index::run_merges`
in `include/strata/core/index_merge.hh`, and `key_ranges` in `include/strata/core/key_ranges.hh`.

## The rule

A segment is a run when its key range overlaps no other segment's, whatever its size. A run is no
candidate for a size merge; it still joins a merge that reclaims deletes past the allowed
fraction. RocksDB's trivial move does the same for an SST that overlaps nothing in the next level;
strata's keys section and filter are per segment, so a run needs no rewrite.

Past `max_runs` runs, the smallest key-adjacent runs merge: a window of up to the merge
factor of runs with no other segment between them in key order, the one writing the fewest bytes
per segment it removes, repeated down to the cap. The output spans only its runs' keys, so it is a
run again. `max_runs = 0` keeps no runs: the tiers alone, as before D9.

The cap is the layout's, by its read shape: `segment_policy<Layout>::max_runs` is the default of
its index's `merge_policy::max_runs`, `merge_policy::run_cap` (64) for `document_layout`, whose
gets probe one run, and 0 for a layout on the default segment policy, the search layout's, whose
queries visit every segment. An explicit `max_runs` in the options overrides it.

### Why 64

The cap bounds what every segment costs whatever its size. Per run:

1. Search fan-out, the binding cost. A postings query visits every segment: a dictionary walk per
   term, a scorer tree, the per-segment setup of query-gap H20. Keys order the runs, not the words,
   so on text every run holds postings for every common term and no term bound skips one. Measured
   (`docs/perf/search-runs.md`, exclusive job 261130-082027-ed2478): a sequentially keyed text index
   at 58 runs against the tiers' 3 segments costs a `TOP_10` term query 6.1x per query and 2.2x at
   p99 (3.2 µs a run), an AND 4.5x, a phrase 2.8x; at 16 runs still 1.7x to 2.2x.
2. Maps and vnodes. An open index holds two descriptors whatever its segments (the directory and
   its manifest, `docs/perf/fd-budget.md`), but each mapped segment holds one map and one vnode
   that `resource_budget` counts (`docs/design/limits.md`, cold-tier rows). With many indexes a
   host, 64 runs an index is 4 to 16 times the maps of the tiers' 4 to 16 segments: fewer hot
   indexes under the same budget.
3. Gets and the range index: none that matters. `key_ranges` finds the run in log2(64) = 6
   comparisons and rebuilds by sorting at most 64 ranges after a segment list change; a merge
   decision maps and sorts the same candidates.

64 is twice what the tiers hold at their largest (8 a tier over four tiers up to the 2.5 GiB
half-maximum). For a keys-and-stored layout (`document_layout`, the KV store) only items 2 and 3
apply, so 64 costs nothing a get sees and saves every rewrite of a sequential load. For a layout
with postings, item 1 makes any run count above the tiers' a search cost on every query, so its
cap is 0. A run-aware query path is the follow-up that could lift that: one that treats the runs
as one sorted level (a term dictionary and postings cursor that step from run to run, as a
RocksDB level iterator steps from file to file) instead of a segment each.

RocksDB caps no non-overlapping files: each level from L1 is one sorted run of any number of SSTs
(103 after `tenx1` fillseq), a get binary-searches a level's files and an iterator opens them as
it reaches them; only L0's overlapping files are counted (compaction at 4, writes slowed at 20,
stopped at 36). It never fans a lookup out over a level's files, which is why it needs no cap.
Lucene's `TieredMergePolicy` caps no segment count either (8 a tier by size) and searches every
segment, but has no key ranges, so a sequential load merges by size there: the runs' fan-out is
the cost of taking RocksDB's layout into a Lucene-style query path.

## Where the ranges come from

Each merge decision (`run_merges`) maps every candidate, a map point handled as `schedule()`
handles it: a segment that fails its checks is marked damaged, and a host error drops the round.
A candidate passes its keys' `min_key()` and `max_key()`. A segment outside the candidates, one
already merging or damaged, still occupies its key space: a candidate meeting its range is marked
`overlapped` and does not settle, and a damaged segment whose range is unknown overlaps every
candidate. A candidate with no range (a layout without keys, a segment without keys) overlaps
every other, so nothing settles.

The policy recomputes the runs at every decision: a segment that a later flush overlaps stops
being a run and merges by size with what overlaps it.

## Lookups

`key_ranges` holds the mapped segments' ranges: the runs sorted by first key, and the rest (ranges
that overlap, and unmapped segments, whose range is unknown) by position. A key inside a run's
range is in no other mapped segment's, so `lookup_key` (every upsert's read) and `get` probe that
run, found by binary search, and the rest, newest first, instead of every segment. The index
rebuilds it right after each change to its segment list (flush, merge publication, checkpoint
install, open, close, warm twins, heal) and after a merge decision maps segments; a list of another
length than the one it was built for, or a rebuild that threw, probes every segment. Snapshots and
shared readers' views walk their segments as before.

## Measured

Exclusive A/B on the development Mac (job 261124-231350-d66cf1), A = strata `7823c51a` (main's
code), B = `19ddcbd0`, `bench/kv/ab.py`'s `runs` set, 3 interleaved trials, medians:

| Row | write amp A/B | CPU µs/op A/B | peak RSS MiB A/B | ops/s B/A [95% CI] |
|---|---|---|---|---|
| `tenx1` fillseq | 2.08/1.31 | 2.84/2.10 | 134/89 | 1.07 [1.00, 1.24] |
| `tenx1` fillrandom | 2.10/2.09 | 3.69/3.78 | 149/144 | 0.97 [0.90, 1.00], tie |
| `twox1` fillseq | 1.62/1.62 | 2.05/1.88 | 36/36 | 1.08 [0.85, 1.39], tie |
| `twox1` fillrandom | 1.71/1.22 | 2.48/2.47 | 38/29 | 1.01 [0.91, 1.14], tie |
| `tenx1` readrandom | 2.11/2.09 | 2.49/2.59 | 185/176 | 0.96 [0.92, 1.19], tie |

The same job's A/A spreads 3.3-10.5% for A and 4.5-37.5% for B on throughput, so only the write
amplification, CPU and memory of `tenx1` fillseq move: 37% fewer bytes written, 1.35× less CPU per
operation, 34% less peak RSS. Random keys settle nothing; their differences are merge timing.
After a fillseq, readall returns the same get digest on A and B (eb2a3ad93b05aafe, 1,000,000 hits).

Step 2 (runs at any size, the cap, `key_ranges`), job 261125-020727-610311, A = strata `31fcb7b3`
(step 1), B = `54b4c043`, the same set and trials:

| Row | write amp A/B | CPU µs/op A/B | peak RSS MiB A/B | ops/s B/A [95% CI] |
|---|---|---|---|---|
| `tenx1` fillseq | 1.30/0.57 | 2.27/1.37 | 83/64 | 1.15 [1.06, 1.27] |
| `tenx1` fillrandom | 2.10/2.10 | 3.97/3.93 | 147/145 | 1.01 [0.88, 1.10], tie |
| `twox1` fillseq | 1.62/0.58 | 1.92/1.35 | 37/17 | 1.08 [1.04, 1.17] |
| `twox1` fillrandom | 1.70/1.71 | 2.42/2.58 | 36/39 | 0.93 [0.90, 0.99], within the A/A |
| `tenx1` readrandom | 2.08/2.11 | 2.51/2.57 | 171/175 | 0.97 [0.97, 1.04], tie |

The A/A spreads 2.6-17.5%. The same job at `5f3ec344` (the layout cap, 261125-064621-f029b4; A/A
0-6.4%) repeats the sequential rows (`tenx1` fillseq 1.17x [1.14, 1.47], write amp 1.29/0.57, CPU
2.13/1.25; `twox1` fillseq 1.17x) but reads `tenx1` fillrandom 0.90 [0.88, 1.00], CPU 3.52/4.01,
where the first job tied (3.97/3.93): B's CPU holds at 3.93-4.01 across both, A's moves 13%, and
write amp is equal (2.17/2.13). Unsettled; a five-trial rerun of that row decides. A fillseq of 1,000,000 records then readall, 3 trials each: write amp
1.30 to 0.575 (62 runs where step 1 left 8 or 9 segments), the fill at 610-655k to 790k ops/s and
2.21-2.35 to 1.26 µs/op, readall unchanged (467-475k against 438-481k ops/s, p99 3.2-4.2 µs), and
the same get digest on both. RocksDB wrote 0.64 of the logical bytes on `tenx1` fillseq in
document-gate's run, another session: A1's same-session rerun decides the row.

## Limits

- A scan still opens every segment whose range reaches past its start, runs included: a short scan
  over many runs seeks in each, where it needs only the run holding its start and the next ones.
- Snapshots and shared readers' views walk every segment for a get.
- A reopened index finds no run until a merge decision or a change to its segment list maps the
  segments; until then a lookup probes every segment, as before D9.
- A sequential load past 64 runs rewrites its bytes in key-adjacent merges (1.8x write
  amplification over 200 flushes in `merge_policy_test`'s simulation, against none at the cap's
  value), where RocksDB writes each SST once and keeps every one.
- The cap trades search cost for bytes written: an index of text documents keyed in order holds up
  to 64 segments where the tiers alone held 4 to 16, and every postings query pays each one (above:
  2.2x the p99 of a `TOP_10` term query at 58 runs against 3 segments), so layouts with postings
  keep no runs and write a sequential load as the tiers do. A per-run skip by term bounds would
  help only fields whose values follow the key; a run-aware query path is what could lift it.
