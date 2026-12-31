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

## Host policy and regression rows

The simulator's host checkpoints each data member once it has applied 32 entries past its latest bundle,
one checkpoint per member at a time, and `finish` waits until every log is truncated before each settle, so no
replica's retained log reaches consensus's `log_entries` limit (cause and proof: `docs/mechanisms/group-sim-seeds.md`).
Without it five seeds fail the 10,000-step run, each a replica whose log filled: `ctest` rows
`simulation_group_seed_3_374`, `_3_523`, `_5_73`, `_5_322` and `_5_617` run them alone (`faults VOTERS SEED SEED 10000`).
A one-seed range replays a run and skips the row's coverage counts, which are a property of a range.

## Commit

strata `quest/xapiand/cluster-gate-sim`; the commit is the head the jobs below name. The final run is at the
strata commit Xapiand pins at the release candidate.

## Result

The run passes: zero invariant failures over 1,000 seeds at 10,000 steps, at strata `4edce98613ae` (Release, dev host).

| voters | job | runs | steps | checkpoints | installs | writes | prefix reads | time |
|---|---|---|---|---|---|---|---|---|
| 3 | `261230-225621-073b4b` | 1000 | 10,562,104 | 55,755 | 3,290 | 49,160 | 1,248,176 | 106 s |
| 5 | `261230-225624-8eb005` | 1000 | 10,808,672 | 51,255 | 3,186 | 36,019 | 1,249,296 | 137 s |

Both exceed 10^7 steps. Each ends `: ok` with every coverage count above zero. The 3-voter totals equal the
first run's (`261230-222223-afc374`, at `15db11ba2c81`) to the digit; the 5-voter totals differ in a few
counts (crashes 6954 against 6959, installs 3186 against 3185, writes 36019 against 36036) with the same
steps and checkpoints, so a 5-voter run is not bit-reproducible across runs of the same binary (a
timing-dependent input; both runs passed).

Other jobs, at the same commit: argument tests `261230-225616-44b2a3` (pass); the five regression rows
`261230-225618-ae589a` (pass); the same rows at the mutant ref `mutant/cluster-gate-sim/a5` (the policy
reverted, `493189420dcf`), `261230-222232-7f2beb`: all five FAIL, so each row fails without the policy.
