# Parallel ingest: what a group's journal-commit thread spends

> Status: CURRENT (2026-12-09). The baseline the design (`docs/design/parallel-ingest.md`) chooses
> its mechanism on. The A5 table (throughput per group at 1, 2, 4 and 8 cores) lands here once the
> mechanism is built.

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
