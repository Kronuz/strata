# Parallel ingest: what a group's journal-commit thread spends

> Status: CURRENT (2026-12-15). The baseline the design (`docs/design/parallel-ingest.md`) chose
> its mechanism on, and A5's measurement of the built mechanism against strata main.

## Baseline: JC's busy samples by stage

The source is Xapiand's indexing profile (Xapiand `docs/perf/indexing-profile.md` at
Xapiand:dd7f6662e): the `sample` call graphs of its 4x1000 runs, C-logs 200k and C-wiki 50k, on
an Intel i9-9980HK under macOS 15.8.1, with the outputs in the home checkout's
`.scratch/xapiand/speed-floor/indexing-profile/{logs,wiki}/sample.txt`. Only the group's busy
journal-commit thread is split here (`JC00` on both corpora; `JC01` was idle). Every busy sample
(a stack not ending in a wait) is charged to the innermost frame on its stack that matches one of
these stages, first match in this order:

| Stage | Frame pattern |
|---|---|
| Segment build | `tuple_buffer::flush`, then `basic_index::flush()` |
| Commit's edit | `basic_index::commit_files` |
| strata inversion | `tuple_buffer::(add\|push_to\|set_for)`, `inverting_buffer::add` |
| strata stage 1 and records | `basic_index::apply(` |
| Xapiand's transaction build | `append_write`, `unserialize\|StrataDocument\|Cursor`, `ShardApplication::transaction`, then `apply_entry` |
| Xapiand's file effects | `ShardApplication::effects`, `place_blobs`, `decode_entry` |

| Stage | C-logs samples | C-logs share | C-wiki samples | C-wiki share |
|---|---|---|---|---|
| Segment build at commit | 927 | 35.1% | 1,061 | 52.2% |
| Commit's edit (`commit_files`) | 62 | 2.3% | 25 | 1.2% |
| strata inversion into the tuple buffer | 86 | 3.3% | 68 | 3.3% |
| strata stage 1 and the record push | 231 | 8.7% | 131 | 6.5% |
| Xapiand's transaction build: `append_write` | 446 | 16.9% | 106 | 5.2% |
| Xapiand's transaction build: `Document::unserialize` | 274 | 10.4% | 298 | 14.7% |
| Xapiand's transaction build: the operations' allocation and free, `find_key`, inlined | 565 | 21.4% | 272 | 13.4% |
| Xapiand's file effects | 40 | 1.5% | 67 | 3.3% |
| Other | 10 | 0.4% | 3 | 0.1% |
| **Busy samples (of the thread's 6,538 / 3,918)** | **2,641** | **40.4%** | **2,031** | **51.8%** |

The thread's busy share matches the profile's 41% and 54%. Inlining hides `invert_pending` and
`evaluate` inside `apply`, so strata's inversion is at least 3.3% and at most all of strata's apply,
12.0% on C-logs and 9.8% on C-wiki.

In CPU-s per 1,000 documents, with JC's totals from the profile's stage table (indexing-restructure
design review Q4: C-logs 0.011 apply + 0.007 commit, C-wiki 0.023 + 0.029):

| | C-logs | C-wiki |
|---|---|---|
| JC today | 0.018 | 0.052 |
| Segment build (leaves JC) | 0.0063 | 0.0271 |
| Commit's edit (stays on JC's chore) | 0.0004 | 0.0006 |
| Xapiand's transaction build | 0.0088 | 0.0173 |
| strata's apply (stage 1, records, inversion) | 0.0022 | 0.0051 |
| JC's cap today (documents a second if JC ran all the time) | 55k | 19k |
| JC's cap with the segment build off it | 85k | 40k |
| The build lane's cap, one build at a time per index | 159k | 37k |
| The group's cap: JC, and the build lane with JC's claims | 85k | 38k (2 / 0.052) |
| Measured end to end (4x1000) | 22.4k | 9.2k |

The profile's per-thread figure for C-wiki's JC is 54% of 5.44 s over 50k documents, 0.059 CPU-s
per 1,000 documents, against the stage table's 0.052 (design review N1). With the same shares
applied to it, C-wiki's caps are 17k today, 35k for JC with the build off it, 32k for the build
lane and 34k for the group. The design (`docs/design/parallel-ingest.md`, "Build jobs and
waits") states both; A5's measurement settles which one holds.

What is left on JC once the build leaves is mostly Xapiand's transaction build: 75% of it on
C-logs and 70% on C-wiki.

## A5: a group's ingest, strata main (A) against this branch (B)

`test/group/ingest_bench.cc` drives a lone-voter `strata::group` on prospect's search layout: 16
proposals of 100 documents in flight, a checkpoint every 1,000 acknowledged documents, the loop and
the chore inline on the main thread (JC), builds and merges on a WorkPool of 1, 2, 4 or 8 workers,
in-memory faultfs. `test/group/ingest_bench.sh` builds it against A (strata:4fdfaa23) and B with one
prospect (e512c5d) and one dependency set, and runs A B A B per worker count, five rounds. Rows
are medians; B/A is per adjacent pair; the A/A spread is between the two A runs of a round. macOS:
Intel i9-9980HK, macOS 15 x86_64, exclusive holds.

| Corpus | Workers | A docs/s | B docs/s | B/A median [min, max] | A/A spread median [max] | B workers busy |
|---|---|---|---|---|---|---|
| C-logs 200k | 1 | 241,318 | 242,634 | 1.02 [0.91, 1.13] | 3.3% [10.6%] | 4% |
| C-logs 200k | 2 | 247,494 | 237,978 | 0.99 [0.87, 1.14] | 4.0% [10.4%] | 3% |
| C-logs 200k | 4 | 237,352 | 246,994 | 1.01 [0.93, 1.17] | 3.8% [15.3%] | 2% |
| C-logs 200k | 8 | 244,296 | 255,018 | 1.05 [0.90, 1.13] | 6.5% [16.5%] | 2% |
| C-wiki 50k | 1 | 29,006 | 28,606 | 0.99 [0.85, 1.08] | 4.2% [7.2%] | 9% |
| C-wiki 50k | 2 | 29,276 | 29,354 | 1.03 [0.84, 1.06] | 3.8% [17.3%] | 5% |
| C-wiki 50k | 4 | 29,435 | 28,309 | 0.96 [0.91, 1.02] | 3.4% [9.5%] | 5% |
| C-wiki 50k | 8 | 28,786 | 28,540 | 1.00 [0.92, 1.06] | 3.1% [8.5%] | 2% |
| C-wiki, 2 builds per index | 4 | 27,082 | 27,348 | 1.02 [0.90, 1.13] | 7.6% [11.5%] | 0% |
| C-wiki, 2 builds per index | 8 | 28,032 | 28,711 | 1.00 [0.90, 1.17] | 9.6% [14.1%] | 3% |
| C-logs, checkpoint every 10k | 1 / 4 / 8 | 264,664 / 254,102 / 259,310 | 264,650 / 252,458 / 274,380 | 1.01 / 1.03 / 0.99 | 2.9% / 4.8% / 2.4% | 1-2% |
| C-wiki, checkpoint every 10k | 1 / 4 / 8 | 29,216 / 29,738 / 29,624 | 29,380 / 29,979 / 29,506 | 1.00 / 1.02 / 1.00 | 4.9% / 4.4% / 1.8% | 0% |

B is A within the A/A spread at every worker count: the branch delivers no speedup here, and its
workers are idle. The `sample` profile of B at 4 workers on C-wiki shows why: 970 of the main
thread's 1,650 samples (59%) are `run_build` under `complete_work` -> `settle_builds`, and W00-W03
wait the whole run. Each checkpoint seals the active buffer (item 1) and posts its build; item 2
follows at once, because the entries in flight were already applied, and its "claim, then wait"
claims the posted build before a worker does and runs it on JC. Rotations at the buffer limit,
the only builds item 2 does not claim, are rare at these buffer sizes, so the segment build stays
on JC's critical path as on main, at a checkpoint every 1,000 documents and every 10,000 alike.

Under light holds on a busy host (not exclusive, indicative only) workers did take builds (C-wiki
50k, 4 workers: 1.05 worker CPU-s, JC 1.67 CPU-s against A's 2.35), and every one of JC's idle
passes then fell inside a checkpoint's item 2, which parks at the chore's front until the seal's
build ends: there too only the entries already queued overlap the build.

The next limit is the checkpoint's item 2: it must not run the seal's build on JC, nor hold later
applies while a worker builds it. Its commit has to wait for the build without blocking the
applies behind it (or claim the build only under rule 4's memory bound). Until then JC stays the
cap: 29k documents a second on C-wiki and 240-265k on C-logs in this bench, which carries none of
Xapiand's transaction build (75% and 70% of JC once the build leaves, above).

Jobs (strata:08cfb269): C-logs 261215-070150-c29b04, C-wiki 261215-070200-458828, 2 builds per
index 261215-070201-b662e5, 10k checkpoints 261215-070203-92c845, profile 261215-070205-e9a8d7.
Linux (document-gate VM, 10 vCPUs, pinned): 261215-070216-f2ebcd (build), 261215-070217-d471f7
(C-logs), 261215-070220-dc8341 (C-wiki), pending at this writing.
