# The group simulator's release-gate run

The cluster release gate's simulator row (Xapiand `docs/design/cluster-release.md`, item 7): at least
10^7 steps over at least 1,000 seeds for 3 and 5 voters, every invariant the simulator checks holding.
Quest `cluster-gate-sim`.

## Command

```sh
cmake -G Ninja -S . -B build -DFETCHCONTENT_BASE_DIR="$PWD/.deps" -DCMAKE_BUILD_TYPE=Release
cmake --build build --target group_sim_test
build/group_sim_test faults VOTERS 1 1000 10000      # VOTERS = 3, then 5
```

`group_sim_test ROW [VOTERS [FIRST LAST [EVENTS]]]` (`test/group/sim_test.cc`): FIRST..LAST is the seed range
of `faults` (default 1..8), `device` (1..16) and `corruption` (1..3); EVENTS is the steps one run takes under
`faults` (2000) and `corruption` (1500). A step is one simulator event (`totals.events`), so the row is
1,000 seeds x 10,000 steps = 10^7 steps per voter count, plus the drain and settle steps after each run. An
unknown row or a malformed argument exits 2. `ctest` runs the argument handling (`simulation_group_args`),
a two-seed run (`simulation_group_range`) and an empty range (`simulation_group_range_empty`).

Speed on the dev host (Release, one core, nothing else running): about 130,000 steps a second, so one voter
count over 1,000 seeds takes about two minutes. The jobs below are one per voter count; no split by seed range
was needed to stay under 30 minutes.

## Commit

strata `quest/xapiand/cluster-gate-sim` at `4fef28729d06`. The final run is at the strata commit Xapiand pins at
the release candidate; the jobs' `--inputs` (`test/group/sim_test.cc`, `sim/CMakeLists.txt`, `CMakeLists.txt`)
make their result hold at any commit where those bytes are unchanged.

## Result

Jobs (campaign `xapiand`): 3 voters `261230-212620-181a35`, 5 voters `261230-212623-2427c9`, the argument
tests `261230-212626-6e3e6a`.

The run does not pass. A scan of the same command on the dev host (before the jobs) found invariant failures,
each reproducing alone and deterministically with `build/group_sim_test faults VOTERS SEED SEED [EVENTS]`:

| voters | seed | at 2000 steps (today's budget) | at 10000 | failure |
|---|---|---|---|---|
| 3 | 374 | fails | fails | the cluster does not settle once the clients are answered; node 2 applied 116, node 1 118; node 2's digest differs from the replay |
| 3 | 523 | passes | fails | the cluster does not settle (node 3 applied 126, the others 128) |
| 5 | 73 | fails | fails | the cluster does not settle (node 5 applied 94, the others 99) |
| 5 | 322 | passes | fails | the cluster does not settle |
| 5 | 617 | fails | fails | the cluster does not settle |

Seeds 1..8 at 2000 steps, the range CI runs, pass. Three of the five fail at today's budget, so they are
defects the old range did not reach, not an effect of the larger budget. Seed 374's digest divergence is the
serious one; the others stop at the settle step after the faults heal. These are a defect quest in strata,
not fixed here. When they are fixed the same command is the gate's run.
