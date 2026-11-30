# Search latency over sorted runs (rocksdb-parity msg-1)

Question: sorted runs (`docs/mechanisms/sorted-runs.md`) keep a sequential load's flushes as up to
`max_runs` (64) segments that never merge, where the tiers kept a few. A search query visits every
segment. What does that cost term, phrase and AND queries, at p50 and p99?

## Method

Probe `bench/kv/probes/rocksdb-parity/search-runs.sh` (corpus and report in `search_runs.py`):

- prospect's `prospect_engine` (prospect `c99e6be`) built against this strata checkout, with
  task at strata's own pin and one added line: `STRATA_MAX_RUNS` sets `merge_policy::max_runs` for
  its `index` command. Release, Ninja.
- Corpus: 550,000 documents of 20 to 60 Zipfian words over 30,000 (prospect's quick-tier synthetic
  shape), ids zero-padded so the load is in key order (the key is `Q` + id). `index` with a 4 MiB
  buffer, auto merge on, one commit at the end.
- Indexes at the same commit: A and A2 at `max_runs = 0` (the tiers alone, built apart: the A/A),
  B at 64 (the default), C at 16 (a lower cap).
- Queries, 200 each: terms at log-uniform frequency rank, two-word phrases sampled from documents,
  and `+a +b` over two log-uniform terms. `TOP_10` (BM25 top ten) and `COUNT` (every match; its
  count is the identity check against A).
- `prospect_engine bench` over the index snapshot, best of 3 runs per query, the side order
  rotating each round. A query's latency is its median over rounds; p50 and p99 are over queries;
  "per query /A" is the geometric mean of per-query ratios to A with a 95% bootstrap interval.

## Light probe (shared host, not evidence)

`quiet light`, load 30 to 60, 2 rounds, 500,000 documents; A2 was the same index as A (timing noise
only). Segments: A 4, B 62 (every flush a run).

| Command | Set | A p50/p99 µs | B p50/p99 µs | p50 B/A | p99 B/A | per query B/A [95%] | A/A per query |
|---|---|---|---|---:|---:|---|---|
| TOP_10 | term | 59/317 | 440/802 | 7.46 | 2.53 | 6.27 [5.79, 6.73] | 0.85 |
| TOP_10 | phrase | 424/35,907 | 1,555/42,079 | 3.67 | 1.17 | 3.41 [3.04, 3.83] | 1.02 |
| TOP_10 | AND | 175/3,931 | 1,120/5,923 | 6.41 | 1.51 | 5.26 [4.82, 5.75] | 0.93 |
| COUNT | term | 7.1/10.2 | 102/132 | 14.4 | 12.9 | 14.0 [13.6, 14.5] | 1.07 |
| COUNT | phrase | 459/85,166 | 1,328/79,781 | 2.90 | 0.94 | 2.70 [2.43, 3.02] | 0.98 |
| COUNT | AND | 258/758 | 1,030/1,580 | 3.99 | 2.08 | 4.63 [4.25, 5.03] | 0.98 |

Counts agree on every query (0 mismatches). Indexing the same corpus took 20.7 s at 64 runs and
43.8 s at the tiers (`/usr/bin/time`, light): the merges the runs skip.

## Exclusive A/B

Job 261130-082027-ed2478 (`quiet exclusive`, development Mac, strata `5f3ec344`, prospect
`c99e6be`), 8 rounds, best of 3 per query per round; smoke 261125-064615-6fb846. Segments: A and A2
3 (the tiers), B 58 (every flush a run, under the cap), C 16 (the cap of 16 merging adjacent runs).
Counts agree on every query on every side (0 mismatches).

| Command | Set | A p50/p99 µs | B (64) p50/p99 µs | C (16) p50/p99 µs | p99 B/A | p99 C/A | per query B/A [95%] | per query C/A | A2/A (A/A) |
|---|---|---|---|---|---:|---:|---|---:|---|
| TOP_10 | term | 27.9/163 | 204/355 | 66.5/190 | 2.18 | 1.17 | 6.13 [5.63, 6.66] | 2.20 | 1.002 [0.995, 1.009] |
| TOP_10 | phrase | 351/18,867 | 721/19,832 | 433/18,571 | 1.05 | 0.98 | 2.83 [2.52, 3.20] | 1.67 | 1.023 [1.012, 1.034] |
| TOP_10 | AND | 70.4/3,385 | 381/3,381 | 150/3,016 | 1.00 | 0.89 | 4.50 [4.02, 4.98] | 2.06 | 1.027 [1.019, 1.035] |
| COUNT | term | 3.0/4.0 | 45.8/55.8 | 12.6/17.1 | 13.95 | 4.26 | 15.59 [15.17, 16.05] | 4.23 | 1.022 [1.019, 1.024] |
| COUNT | phrase | 364/37,707 | 721/41,868 | 432/36,693 | 1.11 | 0.97 | 2.64 [2.34, 2.99] | 1.57 | 1.000 [0.989, 1.012] |
| COUNT | AND | 83.4/372 | 410/677 | 168/436 | 1.82 | 1.17 | 4.73 [4.30, 5.18] | 1.99 | 1.050 [1.042, 1.058] |

The A/A holds within 5% on every row, so every B and C row is past noise. Per run, from the p50s:
a `TOP_10` term query pays 3.2 µs ((204.4 − 27.9) / 55 more segments; 3.0 µs from C), an AND
5.7 µs, a phrase 6.7 µs, a term `COUNT` 0.78 µs. The p99 of the phrase and AND rows sits on
queries of 3 to 40 ms whose postings work hides the runs; the term rows' p99 does not (2.2x at 64,
1.17x at 16). Even 16 runs costs every set 1.6x to 2.2x per query: no cap above the tiers' count is
free for postings.

## Reading

The per-run cost is a fixed setup per segment and per query: 3.2 µs a run for a `TOP_10` term query
and 0.78 µs for a term `COUNT` on the exclusive rows (6.6 and 1.6 µs on the shared host). A
query whose own work is small (a rare term, a selective AND) pays it in full, so p50 moves most;
a query dominated by postings work (a common phrase or AND, 3 to 42 ms) hides it, so the p99 of
the phrase and AND `TOP_10` rows ties. Runs share no term range: keys order the runs, not the words, so every run holds postings
for every common term and no per-run term bound can skip one on text. Past 10% p99 on the term
rows and the AND `COUNT`, and 2.8x to 6.1x per query on every `TOP_10` set, so the cap follows the layout (lead's decision, 2026-11-25; strata `60e6cf55`):
`segment_policy<Layout>::max_runs` is 64 for `document_layout` and 0, the tiers alone, for a layout
with postings (`docs/mechanisms/sorted-runs.md`, "Why 64").
