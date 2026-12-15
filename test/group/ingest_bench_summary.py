#!/usr/bin/env python3
"""ingest_bench.sh run output -> docs/perf/parallel-ingest.md's A5 table: per worker count, A and B medians,
the A/A spread, B/A per round. Usage: test/group/ingest_bench_summary.py ROWS_FILE"""
import re, statistics as st, sys
rows = []
for ln in open(sys.argv[1]):
    if ln.startswith("row "):
        d = dict(kv.split("=", 1) for kv in ln.split()[1:])
        rows.append(d)
by = {}
for d in rows:
    side, r = d["label"].split("-r")
    by.setdefault((int(d["threads"]), int(d["per_group"]), int(d["commit_every"])), []).append((side, int(r), d))
print("| threads | per_group | every | A docs/s median [min, max] | B docs/s median [min, max] | B/A median [min, max] | A/A spread median [max] | A main busy | B main busy | B workers busy | B idle passes | A cp p50/p99 ms | B cp p50/p99 ms | A log_full | B log_full | B writer seg files / all |")
print("|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|")
for key in sorted(by):
    xs = by[key]
    A = [float(d["docs_per_s"]) for s, r, d in xs if s == "a"]
    B = [float(d["docs_per_s"]) for s, r, d in xs if s == "b"]
    rounds = sorted({r for s, r, d in xs})
    ratios, aa = [], []
    for r in rounds:
        a = [float(d["docs_per_s"]) for s, rr, d in xs if s == "a" and rr == r]
        b = [float(d["docs_per_s"]) for s, rr, d in xs if s == "b" and rr == r]
        ratios += [bi / ai for ai, bi in zip(a, b)]
        if len(a) == 2: aa.append(abs(a[1] - a[0]) / min(a))
    opt = lambda v, k: (f"{st.median(float(d[k]) for s, r, d in xs if s == v and k in d):.1f}" if any(k in d for s, r, d in xs if s == v) else "-")
    med = lambda v, k: st.median(float(d[k]) for s, r, d in xs if s == v)
    print(f"| {key[0]} | {key[1]} | {key[2]} | {st.median(A):,.0f} [{min(A):,.0f}, {max(A):,.0f}] | {st.median(B):,.0f} [{min(B):,.0f}, {max(B):,.0f}] | "
          f"{st.median(ratios):.2f} [{min(ratios):.2f}, {max(ratios):.2f}] | {100*st.median(aa):.1f}% [{100*max(aa):.1f}%] | "
          f"{med('a','main_busy'):.2f} | {med('b','main_busy'):.2f} | {med('b','workers_busy'):.2f} | {med('b','idle_passes'):.0f} | "
          f"{opt('a','cp_p50_ms')}/{opt('a','cp_p99_ms')} | {opt('b','cp_p50_ms')}/{opt('b','cp_p99_ms')} | {med('a','log_full'):.0f} | {med('b','log_full'):.0f} | "
          f"{opt('b','writer_seg_files')} / {opt('b','seg_files')} |")
